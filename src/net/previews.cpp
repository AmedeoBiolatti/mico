#include "net/previews.h"

#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "base/base64.h"
#include "base/parallel.h"
#include "math/math.h"
#include "math/picture.h"

namespace mico {
namespace {

// A picture this small goes as it is: there is little to save.
constexpr size_t kSmall = 64u << 10;
// What is kept of the pictures made, and how many.
constexpr size_t kKeepBytes = 16u << 20;
constexpr size_t kKeepCount = 512;
// What waits for a thread, in bytes: past that, original pictures go.
constexpr size_t kMaxWaiting = 64u << 20;

struct Job {
  size_t bytes = 0;
  std::function<void()> work;
};

// Fills in `out`. Left without data, the original is to go: it is small, an
// animation, unreadable here, or would be no smaller.
void make(std::string_view data, bool base64, int max_w, int max_h, api::Preview& out) {
  std::string decoded;
  if (base64) {
    if (!base64_decode(data, decoded)) return;
    data = decoded;
  }
  if (!math::shown_size(data, &out.w, &out.h)) return;
  // A GIF may move, which a copy of its first frame would not.
  if (data.size() <= kSmall || data.starts_with("GIF8")) return;
  std::string webp;
  if (!math::shrink_image(data, max_w, max_h, webp) || webp.size() > data.size() / 4 * 3) return;
  out.media = "image/webp";
  out.data.reserve(webp.size() * 4 / 3 + 4);
  base64_append(reinterpret_cast<const uint8_t*>(webp.data()), webp.size(), out.data);
}

void draw(const api::MathSource& src, float em, float scale, api::MathPicture& out) {
  math::Typeset t;
  if (!math::typeset(src.tex, src.display, em, scale, t)) return;
  out.w = t.w, out.h = t.h, out.depth = t.depth;
  const std::string png = math::mask_png(t);
  base64_append(reinterpret_cast<const uint8_t*>(png.data()), png.size(), out.data);
}

}  // namespace

struct Previews::Shared {
  std::mutex mu;
  std::condition_variable cv;
  std::deque<Job> todo;
  size_t waiting = 0;  // bytes held by `todo`
  bool stop = false;
  int fd = -1;

  ~Shared() {
    if (fd >= 0) close(fd);
  }

  void run() {
    for (;;) {
      Job j;
      {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return stop || !todo.empty(); });
        if (stop) return;
        // Last asked, first made: while scrolling, what is on screen now.
        j = std::move(todo.back());
        todo.pop_back();
        waiting -= j.bytes;
      }
      j.work();
      const uint64_t one = 1;
      if (fd >= 0 && write(fd, &one, sizeof one) < 0) {}  // full: readable already
    }
  }
};

Previews::~Previews() {
  if (!shared_) return;
  {
    std::lock_guard<std::mutex> lock(shared_->mu);
    shared_->stop = true;
  }
  shared_->cv.notify_all();
}

int Previews::fd() const { return shared_ ? shared_->fd : -1; }

void Previews::drain() {
  uint64_t n;
  if (shared_ && shared_->fd >= 0 && read(shared_->fd, &n, sizeof n) < 0) {}  // nothing there
}

void Previews::trim() {
  size_t bytes = 0;
  const auto size = [](const Kept& k) { return k.made->done.load(std::memory_order_acquire) ? k.made->data.size() : 0; };
  for (const Kept& k : kept_) bytes += size(k);
  for (size_t i = 0; i < kept_.size() && (bytes > kKeepBytes || kept_.size() > kKeepCount);) {
    if (!kept_[i].made->done.load(std::memory_order_acquire)) { i++; continue; }  // someone waits for it
    bytes -= size(kept_[i]);
    kept_.erase(kept_.begin() + long(i));
  }
}

bool Previews::start(size_t bytes, std::function<void()> work) {
  if (!shared_) {
    shared_ = std::make_shared<Shared>();
    shared_->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    // Never joined: one may be waiting on a picture's decoder.
    const unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 3u);
    for (unsigned i = 0; i < n; i++) {
      if (start_detached([s = shared_] { s->run(); })) continue;
      if (!i) { shared_.reset(); return false; }
      break;
    }
  }
  {
    std::lock_guard<std::mutex> lock(shared_->mu);
    if (shared_->waiting + bytes > kMaxWaiting) return false;
    shared_->todo.push_back(Job{bytes, std::move(work)});
    shared_->waiting += bytes;
  }
  shared_->cv.notify_one();
  return true;
}

std::shared_ptr<const api::MathSheet> Previews::ask_math(std::vector<api::MathSource> items, float em, float scale) {
  auto out = std::make_shared<api::MathSheet>();
  out->items.resize(items.size());
  size_t bytes = 1024;
  for (const auto& src : items) bytes += sizeof src + src.tex.size();
  const bool started = start(bytes, [out, em, scale, items = std::move(items)] {
    try {
      for (size_t i = 0; i < items.size(); i++) draw(items[i], em, scale, out->items[i]);
    } catch (const std::bad_alloc&) { out->items.clear(); }
    out->done.store(true, std::memory_order_release);
  });
  if (!started) out->done.store(true, std::memory_order_release);
  return out;
}

std::shared_ptr<const api::Preview> Previews::ask(std::string_view data, bool base64, int max_w, int max_h) {
  // Named by what it holds, so a file written again is another picture.
  const size_t hash = std::hash<std::string_view>{}(data);
  const auto it = std::find_if(kept_.begin(), kept_.end(), [&](const Kept& k) {
    return k.hash == hash && k.size == data.size() && k.max_w == max_w && k.max_h == max_h;
  });
  if (it != kept_.end()) {
    std::rotate(it, it + 1, kept_.end());
    return kept_.back().made;
  }
  auto out = std::make_shared<api::Preview>();
  // Little to do: its size is read here and now.
  if (data.size() <= (base64 ? kSmall / 3 * 4 : kSmall) || !math::can_shrink()) {
    if (data.size() <= kSmall * 2) make(data, base64, 0, 0, *out);
    out->done.store(true, std::memory_order_release);
    return out;
  }
  const bool started = start(data.size(), [out, data = std::string(data), base64, max_w, max_h] {
    try { make(data, base64, max_w, max_h, *out); }
    catch (const std::bad_alloc&) { out->data.clear(); }
    out->done.store(true, std::memory_order_release);
  });
  if (!started) {
    out->done.store(true, std::memory_order_release);
    return out;
  }
  kept_.push_back(Kept{hash, data.size(), max_w, max_h, out});
  trim();
  return out;
}

}  // namespace mico
