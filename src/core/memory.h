#pragma once
#include <array>
#include <future>
#include <map>
#include <string>
#include <vector>

#include "core/procmem.h"

namespace mico::memory {

constexpr int64_t MiB = 1LL << 20;
enum class Stage { Normal, Watch, Low, Critical, Emergency };
const char* name(Stage stage);

struct Pressure {
  Stage stage = Stage::Normal;
  // First reading below each active threshold, from Watch to Emergency.
  std::array<int64_t, 4> recovering{-1, -1, -1, -1};
  void sample(const proc::Memory& mem, int64_t now);
};

struct Video {
  int64_t total = 0, free = 0;
  bool tight() const { return total && free < 512 * MiB && free * 10 < total; }
  static Video parse(const std::string& csv);
};

struct Agent {
  uint64_t serial = 0;
  pid_t root = 0;
  std::string title, unit;
  proc::Usage usage;
  int64_t growth = 0;
  bool foreground = false, manual = false, limited = false, controllable = false;
  std::string key() const;
};

struct Record {
  pid_t root = 0;
  int64_t rss = 0, sampled = 0, ignored_until = 0, idle_since = 0, growing_until = 0;
  uint64_t work = 0;
  int64_t cpu_us = -1, idle_checked = 0;
  bool idle_for_half_hour(int64_t now, uint64_t generation, int64_t cpu);
  int logged = 0;
  bool manual = false;
  int64_t growth(int64_t bytes, int64_t now);
};

// Only soft limits on the daemon's own agent scopes. Zero releases a limit.
int64_t budget(Stage stage, int64_t total, bool foreground, bool busy, bool manual, bool growing = false);
bool stop_largest(const Agent& agent);

struct Monitor {
  Pressure pressure;
  proc::Memory ram;
  int64_t rss = 0;
  proc::GroupMemory daemon;
  std::string daemon_detail() const;
  Video video;
  bool enabled = true;
  int64_t sampled = 0, scanned = 0, logged = 0, warned = 0, gpu_checked = 0;
  std::map<uint64_t, Record> records;
  std::vector<Agent> agents;
  std::future<Video> probe;
  Stage stage() const { return enabled ? pressure.stage : Stage::Normal; }
  bool text_only() const { return enabled && (video.tight() || stage() == Stage::Emergency); }
  bool defer() const { return stage() >= Stage::Low; }
  void poll_video(int64_t now);
};

}  // namespace mico::memory
