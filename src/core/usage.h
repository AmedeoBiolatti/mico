#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "base/parallel.h"
#include "core/store.h"
#include "model/usage.h"

namespace mico {

// Per-token prices learned from claude's own cost-state records, never typed
// in: claude bills every model linearly in the four token kinds, so a handful
// of records per model solves for its four prices exactly. A model seen in
// too few records to solve outright keeps Anthropic's usual shape (output 5x
// input, cache read 0.1x, cache write 2x) scaled to what it was charged. A
// model no record mentions has no price.
class PriceBook {
 public:
  void clear() { models_.clear(); }
  void add(const PriceSample& s);
  // Solves every model's prices from the samples added so far.
  void fit();
  // Dollars for `s` at `model`'s prices; false when the model has none.
  bool cost(std::string_view model, const UsageStat& s, double* out) const;

 private:
  struct Model {
    std::string name;
    std::vector<PriceSample> samples;
    double price[4] = {};  // input, output, cache read, cache write; $/token
    bool known = false;
  };
  std::vector<Model> models_;
};

// Extracts one transcript's usage. Every agent's file is walked, since each
// records usage per message or per step; for claude and codex, `resume` (when
// given) skips what an earlier call already counted into `prev` and is
// advanced past what this one reads.
//
// claude's own cost-state record is no total to trust: it is written only
// now and then, and counts only the process that wrote it, so a resumed
// session or a turn since the last record goes missing. Its dollar figures
// still price the tokens, through a PriceBook.
UsageEntry usage_for_file(const std::string& path, const std::string& agent,
                          const std::string& cwd, const std::string& project,
                          int64_t mtime, UsageResume* resume = nullptr,
                          const UsageEntry* prev = nullptr);

// Fills in claude's dollars on `e` (and its models) from `book`.
void apply_prices(const PriceBook& book, UsageEntry& e);

// Checks the files themselves on worker threads. A Store's listing can be
// hours older than the active transcripts. Keep the last complete readings
// visible through a refresh, and read only new lines for growing log files.
class UsageIndex {
 public:
  void conserve(bool on, bool pause = false) { batch_.conserve(on, pause); }
  bool paused() const { return batch_.paused(); }
  struct Source {
    std::string path, agent, cwd, project, sub;
  };
  void start(const std::vector<Project>& projects, const std::vector<Source>& live = {});
  bool step(int budget_ms);
  bool complete() const { return !batch_.running(); }
  size_t done() const { return total() - batch_.pending(); }
  size_t total() const { return order_.size(); }
  int64_t last_complete() const { return last_complete_; }
  const std::vector<UsageEntry>& entries() const { return entries_; }

 private:
  void publish();

  struct Cache {
    int64_t mtime_ns = 0;
    uint64_t size = 0, inode = 0, device = 0;
    UsageEntry entry;
    UsageResume resume;
    bool listed = false;
  };
  struct Work {
    Source file;
    Cache* cache;
    bool changed = false;
  };
  std::map<std::string, Cache> cache_;
  std::vector<Cache*> order_;
  std::vector<UsageEntry> entries_;
  int64_t last_complete_ = 0;
  bool changed_ = false, first_pass_ = false;
  // Destroyed first: workers own distinct slots of cache_ until collected.
  Batch<Work> batch_;
};

}  // namespace mico
