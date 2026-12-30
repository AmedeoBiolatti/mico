#pragma once
#include <algorithm>
#include <string>
#include <vector>

#include "base/handoff.h"

namespace mico {

class OutputQueue;

// Owned by the daemon loop. A slow reader must not exhaust the memory
// available to other terminals or browsers.
struct OutputBudget {
  void limits(size_t per_client, size_t total);
  size_t pending() const { return pending_; }

 private:
  friend class OutputQueue;
  size_t per_client_ = 64u << 20, total_ = 128u << 20, pending_ = 0;
  std::vector<OutputQueue*> queues_;
  OutputQueue* largest() const;
  void trim();
};

class OutputQueue {
 public:
  OutputQueue(OutputBudget& budget, bool& dead) : budget_(budget), dead_(dead) {
    budget_.queues_.push_back(this);
  }
  OutputQueue(const OutputQueue&) = delete;
  OutputQueue& operator=(const OutputQueue&) = delete;
  ~OutputQueue() {
    budget_.pending_ -= held();
    std::erase(budget_.queues_, this);
  }

  size_t size() const { return bytes_.size(); }
  bool empty() const { return bytes_.empty(); }
  const char* data() const { return bytes_.data(); }

  // Charge API messages as they are produced. Waiting until the web
  // server frames them would leave an unbounded second queue per browser.
  bool stage(size_t n) {
    if (!room(n)) return false;
    staged_ += n;
    budget_.pending_ += n;
    return true;
  }
  void unstage(size_t n) {
    staged_ -= n;
    budget_.pending_ -= n;
  }

  // Check the whole frame before allocating. Never send a partial frame
  // or skip bytes and leave a client with a corrupt protocol stream.
  template<class F>
  void append(size_t n, F encode) {
    if (!room(n)) return;
    const size_t before = size();
    try {
      bytes_.reserve(before + n);
      encode(bytes_);
    } catch (const std::bad_alloc&) {
      bytes_.resize(before);
      drop();
      return;
    }
    budget_.pending_ += size() - before;
  }

  void consume(size_t n) {
    budget_.pending_ -= n;
    bytes_.erase(0, n);
    // Release large high-water marks even for a connection that is
    // continually writing a small amount and never drains completely.
    if (bytes_.capacity() > (128u << 10) && size() < bytes_.capacity() / 4) {
      try { std::string(bytes_).swap(bytes_); }
      catch (const std::bad_alloc&) { drop(); }
    }
  }

  void handoff(Handoff& h) {
    // Preserve the string wire format across live reloads.
    if (!h.reading()) return h.fields(bytes_);
    const auto saved = h.read_string();
    if (h.ok()) append(saved.size(), [&](auto& buf) { buf += saved; });
  }

 private:
  friend struct OutputBudget;
  size_t held() const { return size() + staged_; }
  bool room(size_t n) {
    if (dead_) return false;
    if (n > budget_.per_client_ - held() || n > budget_.total_) { drop(); return false; }
    // When stalled readers fill the shared budget, don't disconnect a
    // healthy client just because its small update happens to come next.
    while (n > budget_.total_ - budget_.pending_) {
      auto* biggest = budget_.largest();
      if (biggest->held() <= held() + n) { drop(); return false; }
      biggest->drop();
    }
    return true;
  }
  void drop() {
    dead_ = true;
    budget_.pending_ -= held();
    staged_ = 0;
    std::string().swap(bytes_);
  }
  OutputBudget& budget_;
  bool& dead_;
  std::string bytes_;
  size_t staged_ = 0;
};

inline void OutputBudget::limits(size_t per_client, size_t total) {
  if (per_client == per_client_ && total == total_) return;
  per_client_ = per_client;
  total_ = total;
  trim();
}

inline OutputQueue* OutputBudget::largest() const {
  return *std::max_element(queues_.begin(), queues_.end(),
                           [](auto* a, auto* b) { return a->held() < b->held(); });
}

inline void OutputBudget::trim() {
  for (auto* q : queues_) if (q->held() > per_client_) q->drop();
  while (pending_ > total_) largest()->drop();
}

}  // namespace mico
