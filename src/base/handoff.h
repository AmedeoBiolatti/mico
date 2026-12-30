#pragma once
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace mico {

// Private, versioned state passed through an anonymous fd at exec. Encode
// fields, never C++ object layouts or pointers: the receiving binary may be
// built with a different compiler. Change the version if the schema changes.
inline constexpr int kHandoffVersion = 3;
class Handoff {
 public:
  Handoff() = default;
  // Stream large daemon snapshots to the exec fd. Smaller, nested pane
  // snapshots still use the in-memory form above.
  explicit Handoff(int fd) : fd_(fd) {}
  explicit Handoff(std::string_view data) : reading_(true), input_(data) {}
  bool reading() const { return reading_; }
  bool ok() const { return ok_; }
  bool finished() const { return ok_ && at_ == input_.size(); }
  const std::string& data() const { return output_; }
  void fail() { ok_ = false; }
  bool flush() {
    if (fd_ < 0 || !ok_) return ok_;
    send_bytes(output_);
    output_.clear();
    return ok_;
  }

  template<class... T> void fields(T&... v) { (field(v), ...); }
  // Inspect a serialized string before allocating space to restore it.
  std::string_view read_string() {
    if (!reading_) { fail(); return {}; }
    uint64_t n = 0;
    field(n);
    if (!ok_ || n > input_.size() - at_) { fail(); return {}; }
    const auto bytes = input_.substr(at_, size_t(n));
    at_ += size_t(n);
    return bytes;
  }
  template<class C, class F> void items(C& c, F f) {
    uint64_t n = c.size();
    field(n);
    if (!ok_) return;
    if (n > (1u << 20)) { fail(); return; }
    if (reading_) c.resize(size_t(n));
    for (auto& v : c) { if (!ok_) break; f(v); }
  }

 private:
  static constexpr size_t kChunk = 65536;
  void send_bytes(std::string_view data) {
    while (!data.empty()) {
      const ssize_t n = write(fd_, data.data(), data.size());
      if (n > 0) data.remove_prefix(size_t(n));
      else if (n < 0 && errno == EINTR) continue;
      else { fail(); return; }
    }
  }

  template<class T> requires (std::is_integral_v<T> || std::is_enum_v<T>)
  void field(T& v) {
    uint64_t n = uint64_t(v);
    if (reading_) {
      if (!ok_ || input_.size() - at_ < 8) { fail(); return; }
      n = 0;
      for (int i = 0; i < 8; i++) n |= uint64_t(uint8_t(input_[at_++])) << (i * 8);
      v = T(n);
    } else {
      if (!ok_ || (fd_ >= 0 && output_.size() >= kChunk && !flush())) return;
      for (int i = 0; i < 8; i++) output_ += char(n >> (i * 8));
    }
  }
  void field(double& v) {
    uint64_t n = std::bit_cast<uint64_t>(v);
    field(n);
    if (reading_) v = std::bit_cast<double>(n);
  }
  void field(std::string& v) {
    if (reading_) {
      const auto bytes = read_string();
      if (ok_) v.assign(bytes);
      return;
    }
    uint64_t n = v.size();
    field(n);
    if (!ok_) return;
    if (fd_ >= 0 && n >= kChunk) {
      if (flush()) send_bytes(v);
    } else output_ += v;
  }
  template<class T> void field(std::vector<T>& v) { items(v, [&](T& x) { field(x); }); }
  template<class T> void field(std::deque<T>& v) { items(v, [&](T& x) { field(x); }); }
  template<class T> requires requires(T& v, Handoff& h) { v.handoff(h); }
  void field(T& v) { v.handoff(*this); }

  bool reading_ = false, ok_ = true;
  int fd_ = -1;
  size_t at_ = 0;
  std::string_view input_;
  std::string output_;
};

}  // namespace mico
