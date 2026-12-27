#pragma once
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>

namespace mico::proc {

// A helper can exit or be killed before consuming its input. Handle EPIPE
// even in a local UI where SIGPIPE has its default disposition. Only mask
// the calling thread, and never consume a signal the caller already blocked.
inline ssize_t write_pipe(int fd, const void* data, size_t size) {
  sigset_t mask, previous;
  sigemptyset(&mask);
  sigaddset(&mask, SIGPIPE);
  const int err = pthread_sigmask(SIG_BLOCK, &mask, &previous);
  if (err) { errno = err; return -1; }
  const ssize_t n = write(fd, data, size);
  const int saved = errno;
  if (n < 0 && saved == EPIPE && !sigismember(&previous, SIGPIPE)) {
    const timespec zero{};
    while (sigtimedwait(&mask, nullptr, &zero) < 0 && errno == EINTR) {}
  }
  pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  errno = saved;
  return n;
}

}  // namespace mico::proc
