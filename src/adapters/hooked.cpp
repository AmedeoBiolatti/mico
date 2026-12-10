#include "adapters/hooked.h"

#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <ctime>

#include "base/fs.h"
#include "base/path.h"

namespace mico {

std::string hook_session_file(std::string_view agent, long session_leader) {
  return state_dir() + "/" + std::string(agent) + "/sessions/" + std::to_string(session_leader);
}

void record_hooked_session(std::string_view agent, const std::string& path, const std::string& id) {
  if (id.empty()) return;
  const std::string file = hook_session_file(agent, long(getsid(0)));
  const std::string dir = file.substr(0, file.rfind('/'));
  fs::make_dirs(dir);
  write_file_atomic(file, path + "\n" + id + "\n");
  // Those of sessions long gone.
  const time_t old = time(nullptr) - 7 * 24 * 3600;
  fs::list_dir(dir, false, [&](const std::string& name) {
    struct stat st{};
    const std::string p = dir + "/" + name;
    if (stat(p.c_str(), &st) == 0 && st.st_mtime < old) unlink(p.c_str());
  });
}

bool hooked_session(std::string_view agent, long session_leader, int64_t since, std::string& path, std::string& id,
                    int64_t* at_ms) {
  const std::string file = hook_session_file(agent, session_leader);
  struct stat st{};
  // A file from before this agent started is another's, whose process
  // number this one has been given again.
  if (session_leader <= 0 || stat(file.c_str(), &st) != 0 || int64_t(st.st_mtime) + 5 < since) return false;
  if (at_ms) *at_ms = int64_t(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000;
  std::string buf;
  const std::string_view s = fs::read_prefix(file, 8192, buf);
  const size_t nl = s.find('\n');
  if (nl == std::string_view::npos) return false;
  path = std::string(s.substr(0, nl));
  id = std::string(s.substr(nl + 1));
  while (!id.empty() && id.back() == '\n') id.pop_back();
  return !id.empty();
}

bool agent_runs_in(const std::string& cwd, long leader, std::initializer_list<std::string_view> names) {
  char resolved[PATH_MAX];
  const std::string real = realpath(cwd.c_str(), resolved) ? std::string(resolved) : cwd;
  bool found = false;
  fs::list_dir("/proc", true, [&](const std::string& name) {
    if (found || name.empty() || name.find_first_not_of("0123456789") != std::string::npos) return;
    const pid_t pid = pid_t(std::strtol(name.c_str(), nullptr, 10));
    if (getsid(pid) == leader) return;
    char target[PATH_MAX];
    const ssize_t n = readlink(("/proc/" + name + "/cwd").c_str(), target, sizeof target - 1);
    if (n <= 0 || std::string_view(target, size_t(n)) != real) return;
    std::string buf;
    const std::string_view cmd = fs::read_prefix("/proc/" + name + "/cmdline", 4096, buf);
    for (size_t at = 0; at < cmd.size() && !found;) {
      size_t end = cmd.find('\0', at);
      if (end == std::string_view::npos) end = cmd.size();
      const std::string_view arg = cmd.substr(at, end - at);
      const std::string_view base = arg.substr(arg.rfind('/') + 1);
      for (std::string_view n : names) found = found || base == n;
      at = end + 1;
    }
  });
  return found;
}

bool keep_file(const std::string& path, std::string_view data) {
  std::string buf;
  if (fs::read_prefix(path, data.size() + 1, buf) == data) return true;
  fs::make_dirs(path.substr(0, path.rfind('/')));
  return write_file_atomic(path, data);
}

}  // namespace mico
