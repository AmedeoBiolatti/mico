#include "core/memory.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sstream>

#include "base/fs.h"
#include "base/log.h"
#include "base/process.h"
#include "base/text.h"
#include "core/scope.h"
#include "core/workspace.h"

namespace mico::memory {

const char* name(Stage stage) {
  switch (stage) {
    case Stage::Emergency: return "emergency";
    case Stage::Critical: return "critical";
    case Stage::Low: return "low";
    case Stage::Watch: return "watch";
    default: return "normal";
  }
}

void Pressure::sample(const proc::Memory& mem, int64_t now) {
  // Scale down on small machines. Stalls or almost exhausted swap can
  // advance one stage early, but a full swap alone is no reason to panic.
  const int64_t watch = std::min(4096 * MiB, mem.total / 4);
  const int psi = mem.worst_stall();
  Stage next = Stage::Normal;
  if (watch && mem.available < watch) {
    const bool stalls = psi >= 5;
    const bool scarce = stalls || mem.swap_free * 10 <= mem.swap_total;
    if (mem.available < watch / 8 || (mem.available < watch / 4 && psi >= 15))
      next = Stage::Emergency;
    else if (mem.available < watch / 4 || (stalls && mem.available < watch / 2))
      next = Stage::Critical;
    else if (mem.available < watch / 2 || (scarce && mem.available < watch * 3 / 4))
      next = Stage::Low;
    else next = Stage::Watch;
  }
  // MemAvailable can rebound well before reclaim stops. Full avg10 is
  // already time-averaged, so act on the first high reading.
  const Stage pressure = psi >= 35 ? Stage::Emergency : psi >= 20 ? Stage::Critical :
                         psi >= 10 ? Stage::Low : psi >= 5 ? Stage::Watch : Stage::Normal;
  next = std::max(next, pressure);

  // Time each threshold separately. 29s at Low followed by 1s at Normal
  // must not release a launch hold that started at Emergency.
  Stage held = next;
  for (size_t i = 0; i < recovering.size(); ++i) {
    const auto level = Stage(i + 1);
    auto& since = recovering[i];
    if (next >= level || stage < level) {
      since = -1;
    } else {
      if (since < 0) since = now;
      if (now - since < 30'000) held = level;
    }
  }
  stage = held;
}

int64_t budget(Stage stage, int64_t total, bool foreground, bool busy, bool manual, bool growing) {
  if (!manual) {
    if (foreground && !(growing && stage == Stage::Emergency)) return 0;
    if (growing && stage == Stage::Low) stage = Stage::Critical;
    else if (growing && stage == Stage::Watch) stage = Stage::Low;
    if (stage < Stage::Low) return 0;
  }
  // Absolute, page-aligned targets so promoting a chat can undo a limit
  // even across a live daemon reload.
  const int share = manual ? 4 : stage >= Stage::Critical ? (busy ? 8 : 3) : (busy ? 12 : 6);
  return std::max<int64_t>(256, (total / MiB) * share / 100) * MiB;
}

int64_t Record::growth(int64_t bytes, int64_t now) {
  const int64_t dt = now - sampled;
  if (sampled && dt < 500) return 0;
  const int64_t rate = sampled && dt <= 20000 ? (bytes - rss) * 1000 / dt : 0;
  // Keep the limit through brief pauses in allocation, including pauses
  // caused by the throttle itself.
  if (bytes >= 512 * MiB && rate >= 128 * MiB) growing_until = now + 15000;
  rss = bytes;
  sampled = now;
  return rate;
}

bool Record::idle_for_half_hour(int64_t now, uint64_t generation, int64_t cpu) {
  // A helper still using a core (including a busy REPL) is work too.
  // Allow a little housekeeping, up to 2% of one core between observations.
  if (!idle_since || work != generation || now - idle_checked > 15000 || cpu < 0 ||
      cpu < cpu_us || cpu - cpu_us > (now - idle_checked) * 20) idle_since = now;
  cpu_us = cpu;
  idle_checked = now;
  work = generation;
  return cpu >= 0 && now - idle_since >= 30 * 60000;
}

std::string Agent::key() const {
  return std::to_string(serial) + "/" + std::to_string(root) + "/" + std::to_string(usage.top_pid) +
         "/" + std::to_string(usage.top_start);
}

bool stop_largest(const Agent& agent) {
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
  // Pin the task before looking it up again. A stale picker, a restarted
  // agent or a reused PID must never redirect a signal to another job.
  if (agent.usage.top_pid <= 1 || !agent.usage.top_start) return false;
  const int fd = int(syscall(SYS_pidfd_open, agent.usage.top_pid, 0));
  if (fd < 0) return false;
  proc::Table current;
  current.read();
  const auto u = current.tree(agent.root);
  const bool sent = u.top_pid == agent.usage.top_pid && u.top_start == agent.usage.top_start &&
                    u.top_name == agent.usage.top_name && syscall(SYS_pidfd_send_signal, fd, SIGTERM, nullptr, 0) == 0;
  close(fd);
  return sent;
#else
  return false;
#endif
}

Video Video::parse(const std::string& csv) {
  Video chosen;
  std::istringstream input(csv);
  for (std::string line; std::getline(input, line);) {
    int total, free;
    if (sscanf(line.c_str(), "%d, %d", &total, &free) != 2 || total <= 0 || free < 0 || free > total) continue;
    const Video v{total * MiB, free * MiB};
    if (!chosen.total || (v.tight() && !chosen.tight()) ||
        (v.tight() == chosen.tight() && v.free < chosen.free)) chosen = v;
  }
  return chosen;
}

std::string Monitor::daemon_detail() const {
  if (daemon.current < 0) return "Scope counters unavailable";
  std::string detail = "Scope " + proc::bytes(daemon.current);
  if (daemon.file >= 0) detail += " · file " + proc::bytes(daemon.file);
  if (daemon.swap >= 0) detail += " · swap " + proc::bytes(daemon.swap);
  return detail;
}

void Monitor::poll_video(int64_t now) {
  if (probe.valid()) {
    if (probe.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
    try { video = probe.get(); }
    catch (const std::bad_alloc&) { return; }
  }
  if (gpu_checked && now - gpu_checked < (video.tight() ? 10000 : 30000)) return;
  gpu_checked = now;
  if (access("/dev/nvidiactl", R_OK) || stage() >= Stage::Critical) return;
  // On hybrid laptops, querying a sleeping discrete GPU can wake it up.
  std::string buf;
  bool asleep = false;
  fs::list_dir("/proc/driver/nvidia/gpus", true, [&](const std::string& id) {
    if (fs::read_prefix("/sys/bus/pci/devices/" + id + "/power/runtime_status", 32, buf)
            .starts_with("suspended")) asleep = true;
  });
  if (asleep) { video = {}; return; }
  try {
    probe = std::async(std::launch::async, [] {
      proc::Options opt;
      opt.timeout_ms = 1500;
      opt.stop_signal = SIGKILL;
      opt.cap = 4096;
      const auto r = proc::capture({"nvidia-smi", "--query-gpu=memory.total,memory.free",
                                    "--format=csv,noheader,nounits"}, opt);
      return r.ok() ? Video::parse(r.out) : Video{};
    });
  } catch (const std::system_error&) {
    // No thread available under pressure. The next sample can try again.
  } catch (const std::bad_alloc&) {}
}

namespace {
std::string group_dir(const Agent& agent) {
  if (!agent.unit.starts_with("mico-") || !agent.unit.ends_with(".scope")) return {};
  std::string buf;
  auto path = fs::read_prefix("/proc/" + std::to_string(agent.root) + "/cgroup", 4096, buf);
  if (!path.starts_with("0::/") || !path.ends_with("/" + agent.unit + "\n") ||
      path.find("/../") != path.npos) return {};
  return "/sys/fs/cgroup" + std::string(path.substr(3, path.size() - 4));
}

void adjust(Agent& agent, const std::string& dir, int64_t total, int64_t desired) {
  if (dir.empty() || !total) return;
  const std::string path = dir + "/memory.high";
  std::string buf;
  const auto current = fs::read_prefix(path, 64, buf);
  if (current.empty() || access(path.c_str(), W_OK)) return;
  if (current != "max\n") {
    // Leave custom limits imposed by the user or another manager alone.
    bool ours = false;
    for (Stage stage : {Stage::Low, Stage::Critical})
      for (bool busy : {false, true})
        for (bool manual : {false, true})
          if (current == std::to_string(budget(stage, total, false, busy, manual)) + "\n") ours = true;
    if (!ours) return;
    agent.limited = true;
  }
  agent.controllable = true;
  const std::string value = desired ? std::to_string(desired) : "max";
  if (current == value + "\n") return;
  // O_NONBLOCK leaves reclaim to subsequent allocations in the agent.
  const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NONBLOCK);
  const bool ok = fd >= 0 && write(fd, value.data(), value.size()) == ssize_t(value.size());
  if (fd >= 0) close(fd);
  if (!ok) { agent.controllable = false; return; }
  agent.limited = desired != 0;
  MLOG("memory: %s memory.high=%s", agent.unit.c_str(), value.c_str());
}

// Be conservative. Only the agent and its known, resident protocol helpers
// may remain, with no tool subprocess, detached job or nested cgroup.
bool quiet_group(const std::string& dir, const Agent& agent) {
  if (dir.empty()) return false;
  std::string buf;
  if (!fs::read_prefix(dir + "/cgroup.stat", 1024, buf).starts_with("nr_descendants 0\n")) return false;
  const auto procs = fs::read_prefix(dir + "/cgroup.procs", 4096, buf);
  if (procs.size() == 4096 || procs.empty()) return false;
  std::istringstream pids{std::string(procs)};
  bool root = false;
  int count = 0;
  for (pid_t pid; pids >> pid;) {
    ++count;
    if (pid == agent.root) { root = true; continue; }
    const auto args = fs::read_prefix("/proc/" + std::to_string(pid) + "/cmdline", 4096, buf);
    const auto exe = args.substr(0, args.find('\0'));
    if (exe.size() == args.size()) return false;
    const auto rest = args.substr(exe.size() + 1);
    using namespace std::string_view_literals;
    if (exe.ends_with("/mico") && rest == "--mcp\0"sv) continue;
    if (exe.ends_with("/codex-code-mode-host") && rest == "--listen\0grpc+stdio://\0"sv) continue;
    if (exe.ends_with("/cua_node/bin/node_repl") && rest.empty()) continue;
    if (exe.ends_with("/cua_node/bin/node") && rest.ends_with("/@oai/cua-repl/bin/cua-repl.mjs\0"sv)) continue;
    return false;
  }
  return pids.eof() && root && count == agent.usage.procs;
}

// memory.high only throttles future allocations. An idle process may never
// allocate again. Ask for a small amount back from one quiet scope at a time.
// The kernel can sleep on IO here, so the UI must not perform the write.
void reclaim_idle(const std::string& dir) {
  static std::future<void> pending;
  if (pending.valid() && pending.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
  const int fd = open((dir + "/memory.reclaim").c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) return;
  try {
    pending = std::async(std::launch::async, [fd] {
      constexpr char amount[] = "64M";
      (void)!write(fd, amount, sizeof(amount) - 1);
      close(fd);
    });
  } catch (const std::system_error&) {
    close(fd);
  } catch (const std::bad_alloc&) {
    close(fd);
  }
}

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
}  // namespace
}  // namespace mico::memory

namespace mico {

void Workspace::watch_memory(bool force) {
  using namespace memory;
  auto& m = memory_;
  const int64_t now = memory::now_ms();
  if (!force && m.sampled && now - m.sampled < 1000) return;
  const auto before = m.stage();
  const bool video_tight = m.video.tight();
  m.sampled = now;
  m.enabled = setting_on("ram-guard", true);
  m.ram = read_memory_();
  m.pressure.sample(m.ram, now);
  m.poll_video(now);
  if (!video_tight && m.video.tight() && m.enabled)
    memory_warning_ = "GPU memory low · text rendering until recovery · :memory";
  const auto stage = m.stage();
  const bool conserve = stage >= Stage::Watch;
  if (stage != before) {
    const bool pause = stage >= Stage::Critical;
    activity_.conserve(conserve, pause);
    usage_.conserve(conserve, pause);
    search_.conserve(conserve, pause);
    git_.pause(pause);
    commands_.hold_probes(m.defer());
    side_threads_.hold_launches(m.defer());
    MLOG("memory: %s, %s available, full stalls (host/user/agents) %d%%/%d%%/%d%%", name(stage),
         proc::bytes(m.ram.available).c_str(), m.ram.full_stall, m.ram.user_stall, m.ram.agent_stall);
    if (before >= Stage::Low && stage < Stage::Low) memory_warning_ = "RAM recovered · launches resumed";
  }
  if (!force && stage == before && m.scanned && now - m.scanned < (conserve ? 1000 : 5000)) return;
  m.scanned = now;
  // A fast manual refresh should still show the growth that triggered the warning.
  auto previous = std::move(m.agents);
  m.agents.clear();
  std::erase_if(m.records, [&](const auto& entry) {
    return std::none_of(live_.begin(), live_.end(), [&](const auto& s) {
      return s->serial() == entry.first && !s->exited() && s->pty().pid() == entry.second.root;
    });
  });
  m.rss = proc::self_rss();
  const auto group = scope::current_group();
  const auto leaf = std::string_view(group).substr(group.rfind('/') + 1);
  if (leaf.starts_with("mico-daemon-") && leaf.ends_with(".scope")) m.daemon = proc::group_memory(group);
  else m.daemon = {};
  const bool log = m.pressure.stage >= Stage::Low && (stage > before || now - m.logged >= 30000);
  if (log) {
    m.logged = now;
    MLOG("memory low: %s of %s available, %s of %s swap free; mico RSS %s · %s",
         proc::bytes(m.ram.available).c_str(), proc::bytes(m.ram.total).c_str(),
         proc::bytes(m.ram.swap_free).c_str(), proc::bytes(m.ram.swap_total).c_str(),
         proc::bytes(m.rss).c_str(), m.daemon_detail().c_str());
  }
  if (live_.empty()) return;
  proc::Table table;
  table.read();
  const bool auto_limit = scope::agent_ram() && scope::enabled();
  const bool hibernate = setting_on("hibernate", false);
  const bool reclaim = !force && log && stage >= Stage::Critical && auto_limit &&
                       m.ram.swap_free >= 512 * MiB && m.ram.worst_stall() < 15;
  std::string reclaim_dir;
  int64_t largest_idle = 128 * MiB;
  for (auto& s : live_) {
    if (!s->spawned() || s->exited() || s->pty().pid() <= 0) continue;
    Agent agent;
    agent.serial = s->serial();
    agent.root = s->pty().pid();
    agent.unit = s->pty().unit();
    agent.foreground = s->recently_viewed();
    agent.title = text::oneline(title_of(*s), 72);
    agent.usage = table.tree(agent.root);
    const auto& u = agent.usage;
    auto& record = m.records[agent.serial];
    record.root = agent.root;
    if (force && record.sampled && now - record.sampled < 1000) {
      for (const auto& last : previous)
        if (last.serial == agent.serial && last.root == agent.root) agent.growth = last.growth;
    } else agent.growth = record.growth(u.rss, now);
    agent.manual = record.manual;

    int level = 0;
    for (int64_t gb = 1024 * MiB; u.rss >= gb && level < 30; gb *= 2) ++level;
    if (level > record.logged || (log && u.rss >= 100 * MiB))
      MLOG("memory: %s holds %s in %d processes; largest %s (pid %d) %s",
           describe(*s).c_str(), proc::bytes(u.rss).c_str(), u.procs, u.top_name.c_str(),
           int(u.top_pid), proc::bytes(u.top_rss).c_str());
    record.logged = level;

    const std::string dir = group_dir(agent);
    const bool busy = s->busy() || !s->background().empty() || !s->queued().empty();
    adjust(agent, dir, m.ram.total, budget(auto_limit && s->adapter() ? stage : Stage::Normal,
                                          m.ram.total, agent.foreground, busy, record.manual,
                                          now < record.growing_until));
    if (conserve && !agent.foreground && s->adapter())
      s->vt().trim_history(stage >= Stage::Critical ? 128 * 1024 : m.defer() ? 512 * 1024 : 2 * MiB);

    if (!force && (hibernate || reclaim) && !side_threads_.running() && !busy && s->can_hibernate() &&
        std::none_of(side_questions_.begin(), side_questions_.end(), [&](const auto& q) {
          return q.parent == agent.serial || q.child == agent.serial;
        }) && quiet_group(dir, agent)) {
      std::string buf;
      const auto cpu = fs::read_prefix(dir + "/cpu.stat", 1024, buf);
      const int64_t used = cpu.starts_with("usage_usec ") ? std::atoll(buf.c_str() + 11) : -1;
      if (hibernate && record.idle_for_half_hour(now, s->work_generation(), used)) {
        MLOG("memory: hibernating %s", describe(*s).c_str());
        s->hibernate();
      } else if (reclaim && agent.controllable && u.rss > largest_idle) {
        reclaim_dir = dir;
        largest_idle = u.rss;
      }
    } else if (!force) record.idle_since = 0;
    m.agents.push_back(std::move(agent));
  }
  if (!reclaim_dir.empty()) reclaim_idle(reclaim_dir);
  std::sort(m.agents.begin(), m.agents.end(), [](const Agent& a, const Agent& b) {
    return a.usage.rss > b.usage.rss;
  });
  const Agent* growing = nullptr;
  for (const Agent& a : m.agents) {
    if (m.records[a.serial].ignored_until > now || a.usage.rss < 512 * MiB || a.growth < 128 * MiB) continue;
    if (!growing || growing->growth < a.growth) growing = &a;
  }
  const bool low = m.pressure.stage >= Stage::Low;
  if ((low || growing) && (stage > before || !m.warned || now - m.warned >= (growing ? 15000 : 60000))) {
    m.warned = now;
    const Agent* a = growing ? growing : m.agents.empty() ? nullptr : &m.agents.front();
    memory_warning_ = ":memory · " + proc::bytes(m.ram.available) + " available";
    if (m.ram.worst_stall() >= 5) memory_warning_ += " · " + std::to_string(m.ram.worst_stall()) + "% stalls";
    if (m.defer()) memory_warning_ += " · launches held";
    if (a && m.records[a->serial].ignored_until <= now) {
      memory_warning_ += " · " + a->usage.top_name;
      if (growing) memory_warning_ += " +" + proc::bytes(a->growth) + "/s";
      memory_warning_ += " · " + a->title;
    }
  }
#ifdef __GLIBC__
  if (stage > before) malloc_trim(0);
#endif
}

std::string Workspace::memory_action(const std::string& key, const std::string& action) {
  for (const auto& a : memory_.agents) {
    if (a.key() != key) continue;
    for (auto& s : live_) {
      if (s->serial() != a.serial || s->pty().pid() != a.root || s->exited()) continue;
      auto& record = memory_.records.at(a.serial);
      if (action == "ignore") {
        record.ignored_until = memory::now_ms() + 10 * 60000;
        return "Agent growth alerts muted for 10 minutes";
      }
      if (action == "stop") {
        s->pty().poll_exit();
        if (!s->exited() && memory::stop_largest(a)) return "Sent SIGTERM to " + a.usage.top_name;
        return "Process changed or unavailable · check :memory";
      }
      if (action == "throttle" || action == "release") {
        const bool manual = action == "throttle";
        auto copy = a;
        const auto stage = scope::agent_ram() && scope::enabled() && s->adapter() ?
                           memory_.stage() : memory::Stage::Normal;
        memory::adjust(copy, memory::group_dir(a), memory_.ram.total,
                       memory::budget(stage, memory_.ram.total, s->recently_viewed(), s->busy(), manual,
                                      memory::now_ms() < record.growing_until));
        if (!copy.controllable) return "Cannot change this scope's memory limit";
        record.manual = manual;
        return manual ? "Agent throttled · release in :memory" : "Agent returned to automatic control";
      }
    }
  }
  return "Workload changed · reopen :memory";
}

}  // namespace mico
