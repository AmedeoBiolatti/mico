#include "adapters/pi/pi.h"
#include "base/text.h"

#include <cstdlib>
#include <string>

#include "adapters/usage_scan.h"
#include "base/line_reader.h"

namespace mico {

using namespace usage;

namespace {

UsageStat read_stat(const js::Value& usage) {
  UsageStat s;
  js::Value cost{};
  js::scan_object(usage.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "input") s.input = u64(v);
    else if (k == "output") s.output = u64(v);
    else if (k == "cacheRead") s.cache_read = u64(v);
    else if (k == "cacheWrite") s.cache_write = u64(v);
    // pi writes "reasoning"; omp writes "reasoningTokens".
    else if (k == "reasoning" || k == "reasoningTokens") s.reasoning = u64(v);
    else if (k == "totalTokens") s.total = u64(v);
    else if (k == "cost") cost = v;
    return true;
  });
  if (s.total == 0) s.total = s.input + s.output + s.cache_read + s.cache_write;
  if (cost.is_object()) {
    js::scan_object(cost.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "total") { s.cost_usd = f64(v); s.has_cost = true; }
      return true;
    });
  }
  return s;
}

}  // namespace

// pi and omp: one usage object per assistant message, each already carrying a
// per-message cost. Summing is the only way to a session total; the records are
// interleaved with tool results and telemetry, so the usage substring is
// rejected before anything is parsed. omp also journals what its side requests
// cost (titles, memory, a turn it discarded) as model_usage records, with the
// usage and model on the record itself; its own totals count them, as do ours.
void PiFamilyAdapter::read_usage(LineReader& j, UsageEntry& e, UsageResume&) const {
  j.each(0, [&](std::string_view raw, uint64_t) {
    if (!text::contains(raw, "\"usage\"")) return;

    std::string_view type, model;
    js::Value message{}, usage{};
    js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
      if (k == "type") { type = v.body(); return type == "message" || type == "model_usage"; }
      if (type == "message") {
        if (k != "message") return true;
        message = v;
        return false;
      }
      if (k == "model") model = v.body();
      else if (k == "usage") usage = v;
      return true;
    });
    if (type == "message") {
      if (!message.is_object()) return;
      std::string_view role;
      js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
        if (k == "role") role = v.body();
        else if (k == "model") model = v.body();
        else if (k == "usage") usage = v;
        return true;
      });
      if (role != "assistant") return;
    } else if (type != "model_usage") {
      return;
    }
    if (!usage.is_object()) return;

    const UsageStat s = read_stat(usage);
    e.stat.add(s);
    add_model(e, model, s);
  });
}

}  // namespace mico
