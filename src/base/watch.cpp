#include "base/watch.h"

#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>

namespace mico {

FileWatch::FileWatch() { fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC); }

FileWatch::~FileWatch() {
  if (fd_ >= 0) close(fd_);
}

void FileWatch::watch(const std::vector<std::string>& paths) {
  if (fd_ < 0) return;
  for (auto it = wd_.begin(); it != wd_.end();) {
    if (std::find(paths.begin(), paths.end(), it->first) == paths.end()) {
      inotify_rm_watch(fd_, it->second);
      it = wd_.erase(it);
    } else {
      ++it;
    }
  }
  // A transcript the agent has not written yet: tried again a few times a
  // second, not on every pass of the loop.
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now < retry_ms_) return;
  bool missing = false;
  for (const std::string& p : paths) {
    if (p.empty() || wd_.count(p)) continue;
    // Appends, and a writer closing it; a file replaced or removed ends its
    // watch (IN_IGNORED), and it is added again the next time round.
    const int wd = inotify_add_watch(fd_, p.c_str(), IN_MODIFY | IN_CLOSE_WRITE);
    if (wd >= 0) wd_.emplace(p, wd);
    else missing = true;
  }
  retry_ms_ = missing ? now + 250 : 0;
}

bool FileWatch::drain() {
  if (fd_ < 0) return false;
  bool wrote = false;
  alignas(inotify_event) char buf[4096];
  for (;;) {
    const ssize_t n = read(fd_, buf, sizeof buf);
    if (n <= 0) break;
    for (ssize_t at = 0; at < n;) {
      const auto* e = reinterpret_cast<const inotify_event*>(buf + at);
      if (e->mask & (IN_MODIFY | IN_CLOSE_WRITE)) wrote = true;
      if (e->mask & IN_IGNORED)
        std::erase_if(wd_, [&](const auto& w) { return w.second == e->wd; });
      at += ssize_t(sizeof(inotify_event)) + ssize_t(e->len);
    }
  }
  return wrote;
}

}  // namespace mico
