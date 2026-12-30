#include "core/scope.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "base/fs.h"
#include "base/log.h"
#include "base/process.h"
#include "base/uuid.h"
#include "core/store.h"

namespace mico::scope {
namespace {

// systemd-run, once a trial scope has run: a user manager that is not there
// (a container, an ssh session without lingering) fails here, not under an
// agent.
const std::string& systemd_run() {
  static const std::string path = [] {
    std::string bin = proc::find_program("systemd-run");
    if (bin.empty()) {
      MLOG("scopes: no systemd-run; agents share the daemon's cgroup");
      return std::string();
    }
    const std::string unit = "--unit=mico-trial-" + std::to_string(getpid());
    const pid_t pid = fork();
    if (pid < 0) return std::string();
    if (pid == 0) {
      const int null = open("/dev/null", O_RDWR);
      if (null >= 0) {
        dup2(null, 0);
        dup2(null, 1);
        dup2(null, 2);
      }
      execl(bin.c_str(), bin.c_str(), "--user", "--scope", "--quiet", "--collect", unit.c_str(), "--", "true",
            static_cast<char*>(nullptr));
      _exit(127);
    }
    int st = 0;
    for (int i = 0; i < 300; i++) {  // three seconds, at most
      if (waitpid(pid, &st, WNOHANG) == pid) {
        if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
          MLOG("scopes: each agent runs in a systemd scope of its own (%s)", bin.c_str());
          return bin;
        }
        MLOG("scopes: a trial systemd-run --user --scope failed (status %d); agents share the daemon's cgroup", st);
        return std::string();
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    MLOG("scopes: systemd-run did not answer; agents share the daemon's cgroup");
    return std::string();
  }();
  return path;
}

constexpr auto kAvoid = "--property=ManagedOOMPreference=avoid";

// Probe the property independently. An older user manager rejecting it
// must not cost us the daemon's separate scope. Set it at scope creation:
// runtime set-property can report success without writing the oomd xattr.
bool can_avoid_oomd() {
  proc::Options opt;
  opt.timeout_ms = 2000;
  opt.stop_signal = SIGKILL;
  const bool supported = proc::capture({systemd_run(), "--user", "--scope", "--quiet",
                                        "--collect", kAvoid, "--", "true"}, opt).ok();
  if (!supported) MLOG("memory: ManagedOOMPreference unavailable, using a regular daemon scope");
  return supported;
}

bool set_property(const std::string& property) {
  const std::string slice = agent_slice();
  proc::Options opt;
  opt.timeout_ms = 2000;
  opt.stop_signal = SIGKILL;
  opt.capture_stderr = true;
  const auto result = proc::capture({"systemctl", "--user", "--runtime", "set-property", slice, property}, opt);
  if (!result.ok()) {
    MLOG("memory: could not set %s on %s: %s", property.c_str(), slice.c_str(), result.out.c_str());
    return false;
  }
  MLOG("memory: agent scopes share %s with %s", slice.c_str(), property.c_str());
  return true;
}

bool configure_slice(int percent) {
  return set_property("MemoryHigh=" + (percent ? std::to_string(percent) + "%" : "infinity"));
}

const char* setting(Ceiling kind) {
  return kind == Ceiling::Ram ? "agent-ram-max" : "agent-swap-max";
}

bool apply_ceiling(Ceiling kind, int value) {
  const bool ram = kind == Ceiling::Ram;
  const std::string limit = value ? std::to_string(value) + (ram ? "%" : "G") : "infinity";
  return set_property((ram ? "MemoryMax=" : "MemorySwapMax=") + limit);
}

bool use_slice() {
  static const bool supported = [] {
    // Test the extra option separately. A failure must still leave each
    // agent in its own regular scope, including on older user managers.
    proc::Options opt;
    opt.timeout_ms = 2000;
    opt.stop_signal = SIGKILL;
    if (access("/sys/fs/cgroup/cgroup.controllers", F_OK) != 0 ||
        !proc::capture({systemd_run(), "--user", "--scope", "--quiet", "--collect",
                        "--slice=" + agent_slice(), "--", "true"}, opt).ok()) {
      MLOG("memory: shared agent slice unavailable, using individual scopes");
      return false;
    }
    if (!configure_slice(agent_ram())) return false;
    // An unsupported hard limit must not disable the soft limit or the
    // individual scopes. Only request hard limits the user opted into.
    for (auto kind : {Ceiling::Ram, Ceiling::Swap})
      if (const int value = ceiling(kind)) apply_ceiling(kind, value);
    return true;
  }();
  return supported;
}

}  // namespace

// A slice per daemon (the pid survives :reset).
std::string agent_slice() { return "app-mico" + std::to_string(getpid()) + ".slice"; }

std::string current_group() {
  std::string buf;
  auto line = fs::read_prefix("/proc/self/cgroup", 4096, buf);
  if (!line.starts_with("0::/") || !line.ends_with('\n') || line.find("/../") != line.npos ||
      line.find('\n') != line.size() - 1) return {};
  return "/sys/fs/cgroup" + std::string(line.substr(3, line.size() - 4));
}

std::string helper_unit(const std::string& kind) {
  return unit_name(kind + "-" + std::to_string(getpid()) + "-" + make_uuid_v4());
}

int agent_ram() {
  const std::string setting = read_setting("agent-ram");
  if (setting == "off") return 0;
  if (setting == "45") return 45;
  if (setting == "75") return 75;
  return 60;
}

void set_agent_ram(int percent) {
  if (!write_setting("agent-ram", percent ? std::to_string(percent) : "off")) return;
  // Also works after a live reload, before the next agent starts.
  if (available()) configure_slice(agent_ram());
}

int ceiling(Ceiling kind) {
  const auto saved = read_setting(setting(kind));
  for (int n : ceiling_values(kind))
    if (saved == std::to_string(n)) return n;
  return 0;
}

std::string set_ceiling(Ceiling kind, int value) {
  const auto values = ceiling_values(kind);
  if (std::find(values.begin(), values.end(), value) == values.end()) return "Invalid agent limit";
  const int old = ceiling(kind);
  // Allow releasing a limit on existing scopes after Own scopes was turned off.
  if (!value) {
    if (!write_setting(setting(kind), "off")) return "Could not save agent limit";
    if (old && !apply_ceiling(kind, 0)) return "Saved off · could not release live limit · see :log";
    return {};
  }
  if (!available() || !use_slice()) return "Agent limits require Own scopes and systemd memory control";
  if (!apply_ceiling(kind, value)) return "Agent limit failed · see :log";
  if (!write_setting(setting(kind), std::to_string(value))) {
    apply_ceiling(kind, old);
    return "Could not save agent limit · see :log";
  }
  return {};
}

bool enabled() { return setting_on("scopes", true); }

void set_enabled(bool on) { set_setting_on("scopes", on); }

bool available() {
  if (const char* e = getenv("MICO_SCOPES"); e && std::string_view(e) == "0") return false;
  return enabled() && !systemd_run().empty();
}

std::string unit_name(const std::string& text) {
  std::string out = "mico-";
  for (const char c : text) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ':' ||
                    c == '_' || c == '.' || c == '-';
    out.push_back(ok ? c : '-');
  }
  if (out.size() > 200) out.resize(200);
  return out;
}

std::vector<std::string> wrap(const std::vector<std::string>& argv, const std::string& unit,
                              const std::string& description, Role role) {
  if (argv.empty() || unit.empty() || !available()) return argv;
  std::vector<std::string> out = {systemd_run(), "--user",          "--scope",
                                  "--quiet",     "--collect",       "--unit=" + unit,
                                  "--description=" + description};
  if (role == Role::Agent && use_slice()) out.push_back("--slice=" + agent_slice());
  if (role == Role::Daemon && can_avoid_oomd()) out.push_back(kAvoid);
  out.push_back("--");
  out.insert(out.end(), argv.begin(), argv.end());
  return out;
}

}  // namespace mico::scope
