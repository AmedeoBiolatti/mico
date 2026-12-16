#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Files whose growth should wake an event loop at once: an agent's transcript
// gets a reply's block when the screen has already gone quiet, and a loop that
// only wakes on output and its clock finds it up to a second late. inotify,
// one descriptor for all of them, polled with the rest.
namespace mico {

class FileWatch {
 public:
  FileWatch();
  ~FileWatch();
  FileWatch(const FileWatch&) = delete;
  FileWatch& operator=(const FileWatch&) = delete;

  // The descriptor to poll; -1 when the system gives none.
  int fd() const { return fd_; }
  // Watches exactly `paths`: those not watched yet are added (a file that does
  // not exist yet is tried again next time), the rest dropped.
  void watch(const std::vector<std::string>& paths);
  // True when a watched file was written to since the last call. Reads every
  // event waiting, so the descriptor is quiet again afterwards.
  bool drain();

 private:
  int fd_ = -1;
  std::unordered_map<std::string, int> wd_;  // by path, its watch
  int64_t retry_ms_ = 0;                     // when a missing file is tried again
};

}  // namespace mico
