#include <string>

#include "adapters/antigravity/antigravity.h"
#include "adapters/changes.h"
#include "adapters/tool_calls.h"
#include "adapters/usage_scan.h"
#include "base/line_reader.h"
#include "base/path.h"
#include "base/text.h"
#include "base/time.h"

// What an agy transcript says of tool runs, tokens and file changes. A call
// is in the model's step and its result in a step of its own, linked by the
// result's step number (agy_call_id). A rewound step is read as any other:
// these are totals of what was done, and a rewind does not undo a command.
namespace mico {
namespace {

std::string str(const js::Value& v) { return changes::str(v); }

js::Value member(const js::Value& obj, std::string_view key) {
  js::Value found{};
  if (obj.is_object())
    js::scan_object(obj.raw, [&](std::string_view k, const js::Value& v) {
      if (k != key) return true;
      found = v;
      return false;
    });
  return found;
}

// The id read_tools() and read_changes() name a call by: its result's step.
std::string call_key(int64_t step, int nth) { return "agy-step-" + std::to_string(step + 1 + nth); }

int64_t step_time(const AgyStep& s) { return parse_time(s.created_at); }

// What a call works on, for the activity list: its command, else its file.
std::string call_command(const AgyCall& c) {
  for (std::string_view k : {"CommandLine", "Path", "AbsolutePath", "query", "Url"})
    if (const js::Value v = member(c.args, k); v.is_string()) return str(v);
  return tools::subject(c.args);
}

}  // namespace

void AntigravityAdapter::read_tools(std::string_view raw, uint64_t offset, ToolSink& sink) const {
  if (!text::contains(raw, "\"type\":\"PLANNER_RESPONSE\"") && !text::contains(raw, "\"type\":\"GENERIC\"") &&
      !text::contains(raw, "finished with result:")) return;
  AgyStep s;
  if (!read_agy_step(raw, s)) return;
  const int64_t at = step_time(s);
  if (s.type == "SYSTEM_MESSAGE") {
    std::string sender;
    const std::string text = agy_message_body(s, sender);
    if (agy_finished_task(text, sender)) {
      bool ok;
      agy_task_line(text, &ok);
      sink.result(sender, at, !ok, -1, text);
    }
    return;
  }
  if (s.type == "PLANNER_RESPONSE") {
    int nth = 0;
    for_each_agy_call(s.tool_calls, [&](const AgyCall& c) {
      sink.call(call_key(s.index, nth++), at, offset, agy_tool_name(c), call_command(c));
    });
    return;
  }
  if (s.type != "GENERIC") return;
  const std::string id = call_key(s.index - 1, 0);
  std::string output;
  if (s.status == "RUNNING" || sink.wants_output(id, {})) output = agy_result_text(str(s.content));
  if (s.status == "RUNNING") {
    const auto task = agy_running_task(output);
    if (!task.empty()) {
      sink.background(id, task);
      return;
    }
  }
  // The step is made when the tool starts; it says when it finished.
  const int64_t done = agy_completed_at(s.content.body());
  sink.result(id, done > at ? done : at, s.status != "DONE" && s.status != "RUNNING", -1, output);
}

void AntigravityAdapter::read_usage(LineReader& j, UsageEntry& e, UsageResume&) const {
  // A rewound step was still paid for: every model step counts.
  j.each(0, [&](std::string_view raw, uint64_t) {
    if (!text::contains(raw, "\"input_tokens\":")) return;
    AgyStep s;
    if (!read_agy_step(raw, s) || s.type != "PLANNER_RESPONSE") return;
    UsageStat st;
    // agy's input counts the cached tokens among the prompt's.
    const uint64_t input = uint64_t(std::max<int64_t>(0, s.input_tokens));
    const uint64_t cached = uint64_t(std::max<int64_t>(0, s.cache_read_tokens));
    st.cache_read = cached;
    st.input = input > cached ? input - cached : 0;
    st.output = uint64_t(std::max<int64_t>(0, s.output_tokens));
    st.total = input + st.output;
    e.stat.add(st);
    std::string model;
    js::unescape_append(s.model, model);
    usage::add_model(e, model, st);
  });
}

bool AntigravityAdapter::may_have_changes(std::string_view raw) const {
  return text::contains(raw, "\"type\":\"PLANNER_RESPONSE\"") &&
         (text::contains(raw, "\"name\":\"edit_file\"") || text::contains(raw, "\"name\":\"write_file\""));
}

// An edit's call says what it replaces, and its result only that it did
// ("Made 1 replacement in …"): the call's changes, made once its result is in.
void AntigravityAdapter::read_changes(std::string_view raw, std::string_view cwd, bool text,
                                      std::vector<LineChanges>& out) const {
  AgyStep s;
  if (!read_agy_step(raw, s) || s.type != "PLANNER_RESPONSE") return;
  int nth = 0;
  for_each_agy_call(s.tool_calls, [&](const AgyCall& c) {
    const std::string id = call_key(s.index, nth++);
    if (c.name != "edit_file" && c.name != "write_file") return;
    const std::string path = str(member(c.args, "Path"));
    if (path.empty()) return;
    FileChange fc;
    fc.file = resolve_path(cwd, path);
    changes::Sink sk{fc, text};
    if (c.name == "write_file") {
      fc.op = EditOp::Write;
      sk.all(str(member(c.args, "Content")), '+');
    } else {
      fc.op = EditOp::Edit;
      const auto pair = [&](const js::Value& edit) {
        sk.gap();
        changes::each_line(str(member(edit, "Target")), [&](std::string_view l) { sk.line('-', l); });
        changes::each_line(str(member(edit, "Replacement")), [&](std::string_view l) { sk.line('+', l); });
      };
      if (const js::Value edits = member(c.args, "Edits"); edits.is_array())
        js::scan_array(edits.raw, [&](const js::Value& e) {
          if (e.is_object()) pair(e);
          return true;
        });
      else pair(c.args);
    }
    LineChanges lc;
    lc.call_id = id;
    lc.changes.push_back(std::move(fc));
    out.push_back(std::move(lc));
  });
}

}  // namespace mico
