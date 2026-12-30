#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace mico {

// Optional work must have a synchronous failure path when the process
// cannot allocate a thread stack or the thread limit has been reached.
template<class F>
bool start_detached(F work) {
  try {
    std::thread(std::move(work)).detach();
    return true;
  } catch (const std::system_error&) {
    return false;
  } catch (const std::bad_alloc&) {
    return false;
  }
}

// Runs independent jobs on worker threads while the calling thread goes on
// with its own work, handing back each result as it finishes. For index
// passes over every transcript: each file is read on its own, and the UI
// thread only merges what is done, between frames.
//
// A slot is a job's input and its output both: work(slot) runs on a worker
// and touches only that slot; collect() hands finished slots back on the
// calling thread. Nothing else is shared.
template <class Slot>
class Batch {
 public:
  Batch() = default;
  Batch(const Batch&) = delete;
  Batch& operator=(const Batch&) = delete;
  ~Batch() { stop(); }

  // Retire excess workers between files. The last worker can sleep until
  // recovery without abandoning the pass or blocking the UI on a join.
  void conserve(bool on, bool pause = false) {
    {
      std::lock_guard lock(mu_);
      conserve_ = on;
      paused_ = pause;
    }
    cv_.notify_all();
  }
  bool paused() const { return paused_; }

  // Starts work(slot) for every slot, on up to `threads` threads (at least
  // one). A batch still running is stopped first.
  void start(std::vector<Slot> slots, std::function<void(Slot&)> work, unsigned threads) {
    stop();
    slots_ = std::move(slots);
    work_ = std::move(work);
    done_.reset();
    left_ = slots_.size();
    finished_ = 0;
    next_ = 0;
    stopping_ = false;
    threads = std::max(1u, std::min<unsigned>(threads, unsigned(slots_.size())));
    if (conserve_) threads = 1;
    if (slots_.empty()) return;
    try {
      done_ = std::make_unique<std::atomic<State>[]>(slots_.size());
      for (unsigned t = 0; t < threads; t++)
        threads_.emplace_back([this, t] { run(t); });
    } catch (const std::system_error&) {
      // Fewer workers will finish the pass. With none, collect reports
      // failure for every slot so a caller never waits for a missing worker.
    } catch (const std::bad_alloc&) {}
    if (threads_.empty()) done_.reset();
  }

  // Failed slots must not publish partial results or advance cached offsets.
  template <class F>
  void collect(F&& take) {
    for (size_t i = 0; i < slots_.size() && left_ > 0; i++) {
      const State result = done_ ? done_[i].load(std::memory_order_acquire) : State::Failed;
      if (result == State::Waiting || result == State::Taken) continue;
      take(slots_[i], result == State::Ready);
      if (done_) done_[i] = State::Taken;
      left_--;
    }
    if (left_ == 0 && !threads_.empty()) join();
  }

  // Waits until a slot finishes that collect() has not seen, or `ms` passes.
  void wait(int ms) {
    std::unique_lock<std::mutex> lock(mu_);
    const size_t seen = slots_.size() - left_;
    cv_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return finished_ > seen; });
  }

  // Slots not yet handed back.
  size_t pending() const { return left_; }
  bool running() const { return left_ > 0; }

  // Abandons what has not started and waits for what has; results not yet
  // collected are dropped.
  void stop() {
    {
      std::lock_guard lock(mu_);
      stopping_ = true;
    }
    cv_.notify_all();
    join();
    slots_.clear();
    done_.reset();
    left_ = 0;
  }

  // Threads worth using for a batch: the machine's cores, less one for the UI,
  // capped where reading files from memory stops getting quicker.
  static unsigned default_threads() {
    const unsigned n = std::thread::hardware_concurrency();
    return std::clamp(n > 1 ? n - 1 : 1u, 1u, 8u);
  }

 private:
  enum class State { Waiting, Ready, Failed, Taken };
  void run(unsigned worker) {
    for (;;) {
      size_t i;
      {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [&] { return stopping_ || !paused_ || (worker && conserve_) || next_ >= slots_.size(); });
        if (stopping_ || (worker && conserve_) || next_ >= slots_.size()) return;
        i = next_++;
      }
      State state = State::Ready;
      try {
        work_(slots_[i]);
      } catch (const std::bad_alloc&) {
        state = State::Failed;
      }
      done_[i].store(state, std::memory_order_release);
      {
        std::lock_guard lock(mu_);
        ++finished_;
      }
      cv_.notify_all();
    }
  }

  void join() {
    for (auto& t : threads_) t.join();
    threads_.clear();
  }

  std::vector<Slot> slots_;
  std::function<void(Slot&)> work_;
  std::unique_ptr<std::atomic<State>[]> done_;
  size_t left_ = 0;
  size_t next_ = 0;
  bool stopping_ = false, conserve_ = false, paused_ = false;
  std::mutex mu_;
  std::condition_variable cv_;
  size_t finished_ = 0;  // under mu_
  std::vector<std::thread> threads_;
};

}  // namespace mico
