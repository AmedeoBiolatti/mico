#include <string>
#include <unordered_map>

#include "adapters/changes.h"
#include "adapters/gemini/gemini.h"
#include "adapters/tool_calls.h"
#include "adapters/usage_scan.h"
#include "base/line_reader.h"
#include "base/path.h"
#include "base/text.h"
#include "base/time.h"

// What a gemini transcript says of tool runs, tokens and file changes. Each is
// read a line at a time, without the newest-copy rule the chat follows
// (Adapter::rewrites_records), so each copes with a message written again:
// a call is opened by its scheduled copy and closed by its finished one, and
// a message's tokens count once.
namespace mico {
namespace {

std::string text_of(const js::Value& v) { return tools::text_of(v); }
// A string's body, as GeminiCall keeps it, unescaped.
std::string unescape(std::string_view body) {
  std::string s;
  js::unescape_append(body, s);
  return s;
}

// What the model was told a call printed.
std::string call_output(const GeminiCall& c) {
  std::string out = gemini_display_text(c.display);
  if (!out.empty()) return out;
  if (!c.result.is_array()) return out;
  js::scan_array(c.result.raw, [&](const js::Value& part) {
    js::scan_object(part.raw, [&](std::string_view k, const js::Value& v) {
      if (k != "functionResponse" || !v.is_object()) return true;
      js::scan_object(v.raw, [&](std::string_view fk, const js::Value& fv) {
        if (fk == "response" && fv.is_object())
          js::scan_object(fv.raw, [&](std::string_view rk, const js::Value& rv) {
            if (rk == "output" || rk == "error") out += text_of(rv);
            return true;
          });
        return true;
      });
      return true;
    });
    return true;
  });
  return out;
}

}  // namespace

void GeminiAdapter::read_tools(std::string_view raw, uint64_t offset, ToolSink& sink) const {
  if (!text::contains(raw, "\"toolCalls\"")) return;
  GeminiMessage m;
  if (!read_gemini_message(raw, m) || m.type != "gemini") return;
  for_each_gemini_call(m.tool_calls, [&](const GeminiCall& c) {
    const std::string id = unescape(c.id);
    const int64_t at = parse_time(c.timestamp);
    if (!c.done()) {
      sink.call(id, at, offset, unescape(c.name),
                tools::subject(c.args));
      return;
    }
    const bool failed = c.status != "success";
    sink.result(id, at, failed, -1, sink.wants_output(id, {}) ? call_output(c) : std::string());
  });
}

void GeminiAdapter::read_usage(LineReader& j, UsageEntry& e, UsageResume&) const {
  struct Counted {
    std::string model;
    UsageStat stat;
  };
  // By message: each copy of one carries the same tokens.
  std::unordered_map<std::string, Counted> by_id;
  j.each(0, [&](std::string_view raw, uint64_t) {
    if (!text::contains(raw, "\"tokens\":{")) return;
    GeminiMessage m;
    if (!read_gemini_message(raw, m) || m.type != "gemini" || !m.tokens.is_object()) return;
    uint64_t input = 0, output = 0, cached = 0, thoughts = 0, tool = 0, total = 0;
    js::scan_object(m.tokens.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "input") input = usage::u64(v);
      else if (k == "output") output = usage::u64(v);
      else if (k == "cached") cached = usage::u64(v);
      else if (k == "thoughts") thoughts = usage::u64(v);
      else if (k == "tool") tool = usage::u64(v);
      else if (k == "total") total = usage::u64(v);
      return true;
    });
    // gemini's input counts the cached tokens among the prompt's, and its
    // output leaves the thinking out.
    Counted& c = by_id[std::string(m.id)];
    c.model.clear();
    js::unescape_append(m.model, c.model);
    c.stat = UsageStat{};
    c.stat.cache_read = cached;
    c.stat.input = (input > cached ? input - cached : 0) + tool;
    c.stat.output = output + thoughts;
    c.stat.reasoning = thoughts;
    c.stat.total = total ? total : input + output + thoughts + tool;
  });
  for (const auto& [id, c] : by_id) {
    e.stat.add(c.stat);
    usage::add_model(e, c.model, c.stat);
  }
}

bool GeminiAdapter::may_have_changes(std::string_view raw) const {
  return text::contains(raw, "\"fileDiff\"") &&
         (text::contains(raw, "\"name\":\"write_file\"") || text::contains(raw, "\"name\":\"replace\""));
}

// A finished edit carries the diff it made in its resultDisplay, with the
// file's path and whether it was new.
void GeminiAdapter::read_changes(std::string_view raw, std::string_view cwd, bool text,
                                 std::vector<LineChanges>& out) const {
  GeminiMessage m;
  if (!read_gemini_message(raw, m) || m.type != "gemini") return;
  for_each_gemini_call(m.tool_calls, [&](const GeminiCall& c) {
    if ((c.name != "write_file" && c.name != "replace") || !c.done() || !c.display.is_object()) return;
    std::string diff, path;
    bool created = false;
    js::scan_object(c.display.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "fileDiff") diff = text_of(v);
      else if (k == "filePath") path = text_of(v);
      else if (k == "isNewFile") created = v.is_true();
      return true;
    });
    if (diff.empty()) return;
    if (path.empty() && c.args.is_object())
      js::scan_object(c.args.raw, [&](std::string_view k, const js::Value& v) {
        if (k == "file_path") path = text_of(v);
        return true;
      });
    LineChanges lc;
    lc.result_of = unescape(c.id);
    lc.failed = c.status != "success";
    FileChange fc;
    fc.op = created ? EditOp::Create : c.name == "write_file" ? EditOp::Write : EditOp::Edit;
    fc.file = resolve_path(cwd, path);
    // "Index: a.txt" and "====" lead the diff; the hunks are what changed.
    const size_t hunk = diff.starts_with("@@") ? 0 : diff.find("\n@@");
    if (hunk == std::string::npos) return;
    changes::Sink sk{fc, text};
    changes::parse_unified(std::string_view(diff).substr(hunk == 0 ? 0 : hunk + 1), sk);
    lc.changes.push_back(std::move(fc));
    out.push_back(std::move(lc));
  });
}

}  // namespace mico
