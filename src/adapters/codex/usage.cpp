#include "adapters/codex/codex.h"
#include "base/text.h"
#include "base/time.h"

#include <cstdlib>
#include <string>

#include "adapters/usage_scan.h"

namespace mico {

using namespace usage;

namespace {

// codex's token counts. Each token_count record carries the step's own usage
// and a running total, but the running total starts again from zero whenever
// the session is resumed, so the newest one can be a small fraction of the
// session. The steps are summed instead, each credited to the model of the
// turn it belongs to. codex repeats a record unchanged at times; a repeat has
// the same running total and is skipped.
UsageStat codex_usage(const js::Value& v) {
  uint64_t in = 0, cached = 0, cached_write = 0, out = 0, reasoning = 0, sum = 0;
  js::scan_object(v.raw, [&](std::string_view k, const js::Value& x) {
    if (k == "input_tokens") in = u64(x);
    else if (k == "cached_input_tokens") cached = u64(x);
    else if (k == "cache_write_input_tokens") cached_write = u64(x);
    else if (k == "output_tokens") out = u64(x);
    else if (k == "reasoning_output_tokens") reasoning = u64(x);
    else if (k == "total_tokens") sum = u64(x);
    return true;
  });
  UsageStat s;
  // codex's input_tokens already includes the cached read; split them so the
  // cache percentage means the same thing it does for the other agents.
  s.input = in > cached ? in - cached : 0;
  s.cache_read = cached;
  s.cache_write = cached_write;
  s.output = out;
  s.reasoning = reasoning;
  s.total = sum ? sum : in + out;
  return s;
}

std::string window_name(int64_t minutes) {
  if (minutes == 10080) return "week";
  if (minutes > 0 && minutes % 1440 == 0) return std::to_string(minutes / 1440) + " days";
  if (minutes > 0 && minutes % 60 == 0) return std::to_string(minutes / 60) + " hours";
  return minutes > 0 ? std::to_string(minutes) + " minutes" : "window";
}

void scan_codex_rate_limit(const js::Value& limits, int64_t at, UsageEntry& e) {
  js::scan_object(limits.raw, [&](std::string_view k, const js::Value& v) {
    if ((k != "primary" && k != "secondary") || !v.is_object()) return true;
    double used = -1;
    int64_t resets = 0, minutes = 0;
    js::scan_object(v.raw, [&](std::string_view key, const js::Value& x) {
      if (key == "used_percent" && x.type == js::Type::Number) used = f64(x);
      else if (key == "resets_at") resets = int64_t(u64(x));
      else if (key == "window_minutes") minutes = int64_t(u64(x));
      return true;
    });
    if (used >= 0 && resets > 0)
      update_limit(e.limits, {"codex", window_name(minutes), used, resets, at ? at : e.mtime * 1000});
    return true;
  });
}

void scan_codex_line(std::string_view raw, UsageEntry& e, UsageResume& r) {
  const bool turn = text::contains(raw, "\"turn_context\"");
  if (!turn && !text::contains(raw, "\"token_count\"")) return;
  js::Value payload{};
  int64_t at = 0;
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "timestamp") at = parse_time(v.body());
    else if (k == "payload") payload = v;
    return true;
  });
  if (!payload.is_object()) return;

  std::string_view ptype, model;
  js::Value info{}, limits{};
  js::scan_object(payload.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "type") ptype = v.body();
    else if (k == "model") model = v.body();
    else if (k == "info") info = v;
    else if (k == "rate_limits") limits = v;
    return true;
  });
  if (turn && !model.empty()) {
    r.model = std::string(model);
    return;
  }
  if (ptype != "token_count") return;
  if (limits.is_object()) scan_codex_rate_limit(limits, at, e);
  if (!info.is_object()) return;

  js::Value total{}, last{};
  js::scan_object(info.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "total_token_usage") total = v;
    else if (k == "last_token_usage") last = v;
    return true;
  });
  if (!total.is_object()) return;
  const UsageStat t = codex_usage(total);
  const bool repeat = r.has_total && t.total == r.total.total && t.output == r.total.output &&
                      t.cache_read == r.total.cache_read;
  const bool restarted = r.has_total && t.total < r.total.total;
  UsageStat step;
  if (repeat) return;
  if (last.is_object()) step = codex_usage(last);
  // No step recorded: what the running total gained is the step.
  else if (!r.has_total || restarted) step = t;
  else {
    step.input = t.input - std::min(t.input, r.total.input);
    step.cache_read = t.cache_read - std::min(t.cache_read, r.total.cache_read);
    step.cache_write = t.cache_write - std::min(t.cache_write, r.total.cache_write);
    step.output = t.output - std::min(t.output, r.total.output);
    step.reasoning = t.reasoning - std::min(t.reasoning, r.total.reasoning);
    step.total = t.total - r.total.total;
  }
  r.total = t;
  r.has_total = true;
  e.stat.add(step);
  add_model(e, r.model, step);
}

}  // namespace

void CodexAdapter::read_usage(LineReader& j, UsageEntry& e, UsageResume& r) const {
  scan_forward(j, r, [&](std::string_view raw) { scan_codex_line(raw, e, r); });
}

}  // namespace mico
