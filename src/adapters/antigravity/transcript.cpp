#include <cstdlib>

#include "adapters/antigravity/antigravity.h"
#include "base/time.h"
#include "adapters/tool_calls.h"
#include "adapters/translation.h"
#include "adapters/user_text.h"
#include "base/text.h"

// Reading an agy transcript: see antigravity.h.
namespace mico {

bool read_agy_step(std::string_view raw, AgyStep& s) {
  if (!raw.starts_with("{\"")) return false;
  const auto number = [](const js::Value& v) {
    return v.type == js::Type::Number ? std::strtoll(std::string(v.raw).c_str(), nullptr, 10) : 0;
  };
  bool has_index = false;
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "step_index") {
      has_index = v.type == js::Type::Number;
      s.index = number(v);
    } else if (k == "type") s.type = v.body();
    else if (k == "status") s.status = v.body();
    else if (k == "source") s.source = v.body();
    else if (k == "created_at") s.created_at = v.body();
    else if (k == "model") s.model = v.body();
    else if (k == "content") s.content = v;
    else if (k == "thinking") s.thinking = v;
    else if (k == "tool_calls") s.tool_calls = v;
    else if (k == "error") s.error = v;
    else if (k == "input_tokens") s.input_tokens = number(v);
    else if (k == "output_tokens") s.output_tokens = number(v);
    else if (k == "cache_read_tokens") s.cache_read_tokens = number(v);
    return true;
  });
  return has_index && !s.type.empty();
}

void for_each_agy_call(const js::Value& tool_calls, const std::function<void(const AgyCall&)>& fn) {
  if (!tool_calls.is_array()) return;
  js::scan_array(tool_calls.raw, [&](const js::Value& item) {
    if (!item.is_object()) return true;
    AgyCall c;
    js::scan_object(item.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "name" && v.is_string()) js::unescape_append(v.body(), c.name);
      else if (k == "args") c.args = v;
      return true;
    });
    if (!c.name.empty()) fn(c);
    return true;
  });
}

uint64_t agy_call_id(int64_t step, int nth) { return hash_id("agy-step-" + std::to_string(step + 1 + nth)); }

std::string agy_result_text(std::string_view content) {
  std::string s;
  for (size_t i = 0; i < content.size(); i++)
    if (!(content[i] == '\r' && i + 1 < content.size() && content[i + 1] == '\n')) s += content[i];
  // "Created At: <time>\nCompleted At: <time>\n" leads every result, and
  // "Duration: 12s" one that waited.
  for (std::string_view head : {"Created At: ", "Completed At: ", "Duration: "}) {
    if (!std::string_view(s).starts_with(head)) continue;
    const size_t nl = s.find('\n');
    s.erase(0, nl == std::string::npos ? s.size() : nl + 1);
  }
  while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
  return s;
}

bool agy_conversation_id(std::string_view s) {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < s.size(); i++) {
    const char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

std::string agy_task_line(std::string_view text, bool* ok) {
  *ok = true;
  std::string_view first = text.substr(0, text.find('\n'));
  // "Subagent <id> has gone idle. This was the subagent's most recent
  // response: …": what it said is in its chat.
  if (const size_t cut = first.find(" This was the subagent's most recent response"); cut != std::string_view::npos)
    first = first.substr(0, cut);
  // 'Task id "<conversation>/task-34" finished with result:', then
  // "Duration: 2m42s" and "Command exited with code 0.": said in one line.
  constexpr std::string_view kTask = "Task id \"";
  if (!first.starts_with(kTask)) return std::string(first);
  std::string_view task = first.substr(kTask.size());
  task = task.substr(0, task.find('"'));
  task = task.substr(task.rfind('/') + 1);
  std::string line = "Background task " + std::string(task) + " finished";
  for (size_t at = 0; at < text.size();) {
    size_t nl = text.find('\n', at);
    if (nl == std::string_view::npos) nl = text.size();
    const std::string_view l = text.substr(at, nl - at);
    at = nl + 1;
    if (l.starts_with("Duration: ")) {
      line += " \xC2\xB7 " + std::string(l.substr(10));
    } else if (l.starts_with("Command exited with code ")) {
      std::string_view code = l.substr(25);
      while (!code.empty() && (code.back() == '.' || code.back() == ' ')) code.remove_suffix(1);
      line += " \xC2\xB7 exit " + std::string(code);
      *ok = code == "0";
    } else if (l == "Command output:") {
      break;
    }
  }
  return line;
}

std::string agy_user_request(std::string_view content) {
  constexpr std::string_view kOpen = "<USER_REQUEST>", kClose = "</USER_REQUEST>";
  const size_t a = content.find(kOpen);
  if (a == std::string_view::npos) return {};
  const size_t from = a + kOpen.size();
  const size_t b = content.find(kClose, from);
  std::string_view inner = content.substr(from, b == std::string_view::npos ? std::string_view::npos : b - from);
  while (!inner.empty() && inner.front() == '\n') inner.remove_prefix(1);
  while (!inner.empty() && inner.back() == '\n') inner.remove_suffix(1);
  return std::string(inner);
}

namespace {

std::string unescape(const js::Value& v) {
  std::string s;
  if (v.is_string()) js::unescape_append(v.body(), s);
  return s;
}

bool blank(std::string_view s) { return s.find_first_not_of(" \t\r\n") == std::string_view::npos; }

// A tool's output, or a note to the model, as far as a chat shows it; a
// message is added whole.
Str add_capped(Arena& arena, std::string_view s) { return arena.add(s.substr(0, Arena::kMaxText)); }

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

}  // namespace

std::string agy_message_body(const AgyStep& s, std::string& sender) {
  // A note agy gives the model, wrapped: "<SYSTEM_MESSAGE>\n[Message] …
  // sender=… priority=… content=<text>\n</SYSTEM_MESSAGE>". Low priority
  // ones are housekeeping, as the one every resume brings ("your subagents
  // have been stopped"): agy shows none of them, nor does mico.
  std::string text = unescape(s.content);
  if (const size_t m = text.find("[Message] "); m != std::string::npos) {
    const size_t eol = text.find('\n', m);
    const std::string_view head = std::string_view(text).substr(m, eol == std::string::npos ? std::string::npos : eol - m);
    if (const size_t f = head.find(" sender="); f != std::string_view::npos) {
      const std::string_view v = head.substr(f + 8);
      sender = std::string(v.substr(0, v.find(' ')));
    }
    if (sender.find("/task-") == std::string::npos &&
        head.find(" priority=MESSAGE_PRIORITY_LOW ") != std::string_view::npos) return {};
    if (const size_t c = head.find(" content="); c != std::string_view::npos) {
      std::string body(head.substr(c + 9));
      if (eol != std::string::npos) {
        const size_t end = text.find("</SYSTEM_MESSAGE>", eol);
        body += text.substr(eol, end == std::string::npos ? std::string::npos : end - eol);
      }
      text = std::move(body);
    }
  }
  while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
  return text;
}

// The handoff is a result, not a request to treat arbitrary command output
// containing a task id as a new task.
std::string agy_running_task(std::string_view result) {
  constexpr std::string_view prefix = "Tool is running as a background task with task id: ";
  if (!result.starts_with(prefix)) return {};
  result.remove_prefix(prefix.size());
  const auto id = result.substr(0, result.find_first_of(" \r\n\t"));
  return id.find("/task-") != std::string_view::npos ? std::string(id) : std::string();
}

bool agy_finished_task(std::string_view text, const std::string& id) {
  return id.find("/task-") != std::string::npos && text.starts_with("Task id \"" + id + "\" finished with result:");
}

namespace {

// update_steps carries a complete snapshot, like Codex's update_plan.
TodoList steps_list(const js::Value& steps) {
  TodoList list;
  TodoPhase phase;
  if (steps.is_array())
    js::scan_array(steps.raw, [&](const js::Value& step) {
      const std::string title = unescape(member(step, "title"));
      if (!blank(title)) phase.tasks.push_back({title, todo_status(member(step, "status").body())});
      return true;
    });
  if (!phase.tasks.empty()) list.phases.push_back(std::move(phase));
  return list;
}

// What a call works on, for its row: the command, the file, the query.
std::string call_summary(const AgyCall& c) {
  if (c.name == "manage_task") {
    // "status", "kill": and of which task, by the name after its conversation.
    std::string task = unescape(member(c.args, "TaskId"));
    task = task.substr(task.rfind('/') + 1);
    return tools::one_line(unescape(member(c.args, "Action")) + (task.empty() ? "" : " " + task), 400);
  }
  if (c.name == "invoke_subagent")
    if (const std::string role = unescape(member(c.args, "Role")); !role.empty()) return tools::one_line(role, 400);
  static constexpr std::string_view kByName[] = {"CommandLine", "Path",   "AbsolutePath", "query", "Url",
                                                 "Prompt",      "Message", "Description", "Action"};
  for (std::string_view k : kByName)
    if (const js::Value v = member(c.args, k); v.is_string()) return tools::one_line(unescape(v), 400);
  std::string any;
  if (c.args.is_object())
    js::scan_object(c.args.raw, [&](std::string_view, const js::Value& v) {
      if (!v.is_string()) return true;
      any = tools::one_line(unescape(v), 400);
      return false;
    });
  return any;
}

void put_prefixed(Arena& a, std::string_view text, char prefix, size_t max_lines) {
  size_t pos = 0, n = 0;
  while (pos < text.size() && n < max_lines) {
    const size_t nl = text.find('\n', pos);
    const size_t end = nl == std::string_view::npos ? text.size() : nl;
    a.put(std::string_view(&prefix, 1));
    a.put(text.substr(pos, end - pos));
    a.put("\n");
    n++;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
}

// What an edit is about to do: a written file's content as added lines, each
// replacement as its old lines then its new.
Str call_detail(Arena& arena, const AgyCall& c) {
  if (c.name == "write_file") {
    const std::string content = unescape(member(c.args, "Content"));
    if (content.empty()) return {};
    const uint32_t at = arena.open();
    put_prefixed(arena, content, '+', 400);
    return arena.close(at);
  }
  if (c.name != "edit_file") return {};
  const uint32_t at = arena.open();
  const auto pair = [&](const js::Value& edit) {
    put_prefixed(arena, unescape(member(edit, "Target")), '-', 200);
    put_prefixed(arena, unescape(member(edit, "Replacement")), '+', 200);
  };
  if (const js::Value edits = member(c.args, "Edits"); edits.is_array())
    js::scan_array(edits.raw, [&](const js::Value& e) {
      if (e.is_object()) pair(e);
      return true;
    });
  else pair(c.args);
  return arena.close(at);
}

void add_call(Arena& arena, const AgyCall& c, uint64_t id, std::vector<Event>& out) {
  Event e;
  e.kind = EventKind::ToolCall;
  e.tool_id = id;
  if (c.name == "call_mcp_tool") {
    // Named as claude names them, so mico's own plot draws as a chart.
    const std::string name = agy_tool_name(c);
    const js::Value args = member(c.args, "Arguments");
    e.name = arena.add(name);
    if (is_mico_plot(name) && args.is_object()) {
      make_chart_event(e, arena, args.raw);
    } else {
      e.summary = arena.add(tools::one_line(std::string(args.raw), 400));
    }
    out.push_back(e);
    return;
  }
  e.name = arena.add(c.name);
  if (c.name == "update_steps") {
    const TodoList list = steps_list(member(c.args, "steps"));
    if (!list.empty()) {
      std::string summary = std::to_string(list.closed()) + "/" + std::to_string(list.total()) + " done";
      for (const auto& task : list.phases.front().tasks)
        if (task.status == '>') { summary += " · " + task.text; break; }
      e.summary = arena.add(tools::one_line(summary, 400));
      out.push_back(e);
      out.push_back(make_todo_event(arena, list, id));
      return;
    }
  }
  if (!(c.name == "ask_question" && build_question(e, arena, c.args))) {
    e.summary = arena.add(call_summary(c));
    e.detail = call_detail(arena, c);
  }
  out.push_back(e);
}

}  // namespace

void AntigravityAdapter::read_background(std::string_view raw, uint64_t offset, BackgroundTasks& tasks) const {
  if (tasks.calls.empty() && raw.find("run_command") == std::string_view::npos &&
      raw.find("manage_task") == std::string_view::npos && raw.find("/task-") == std::string_view::npos) return;
  AgyStep s;
  if (!read_agy_step(raw, s)) return;
  const int64_t at = parse_time(s.created_at);
  if (s.type == "PLANNER_RESPONSE") {
    int nth = 0;
    for_each_agy_call(s.tool_calls, [&](const AgyCall& c) {
      const auto step = std::to_string(s.index + 1 + nth++);
      if (c.name == "run_command")
        tasks.calls[step] = {"shell", call_summary(c), at, 0, offset};
      else if (c.name == "manage_task" && member(c.args, "Action").body() == "kill")
        tasks.calls[step] = {"stop", unescape(member(c.args, "TaskId")), at, 0, offset};
    });
  } else if (s.type == "GENERIC") {
    const auto call = tasks.calls.extract(std::to_string(s.index));
    if (!call.empty() && call.mapped().kind == "stop") {
      if (s.status == "DONE") tasks.end(call.mapped().what);
    } else if (s.status == "RUNNING") {
      const std::string id = agy_running_task(agy_result_text(unescape(s.content)));
      if (!id.empty()) {
        // A live tail can begin between a launch and its result.
        if (call.empty()) tasks.start(id, {"shell", id.substr(id.rfind('/') + 1), at, 0, offset});
        else tasks.start(id, call.mapped());
      }
    }
  } else if (s.type == "SYSTEM_MESSAGE") {
    std::string sender;
    const std::string text = agy_message_body(s, sender);
    if (sender.find("/task-") == std::string::npos) return;
    if (agy_finished_task(text, sender)) {
      tasks.end(sender);
    } else if (!text.empty()) {
      // On a resumed chat the first record we see can be a progress notice.
      // A repeated start preserves the original command, offset and time.
      if (text.starts_with("Background command is still running")) {
        const auto colon = text.find(": ");
        const auto what = colon == std::string::npos ? sender.substr(sender.rfind('/') + 1) : text.substr(colon + 2);
        tasks.start(sender, {"shell", tools::one_line(what, 400), at, 0, offset});
      }
      tasks.event(sender, tools::one_line(text, 400), at);
    }
  }
}

uint64_t AntigravityAdapter::record_key(std::string_view raw) const {
  // agy writes the step's number first.
  constexpr std::string_view kHead = "{\"step_index\":";
  if (!raw.starts_with(kHead)) return 0;
  size_t i = kHead.size();
  uint64_t n = 0;
  bool digits = false;
  for (; i < raw.size() && raw[i] >= '0' && raw[i] <= '9'; i++) {
    n = n * 10 + uint64_t(raw[i] - '0');
    digits = true;
  }
  return digits ? n + 1 : 0;
}

void AntigravityAdapter::parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const {
  AgyStep s;
  if (!read_agy_step(raw, s)) {
    if (!blank(raw)) translation_warning(arena, out, id(), "line", raw);
    return;
  }

  if (s.type == "USER_INPUT") {
    const std::string content = unescape(s.content);
    std::string typed = agy_user_request(content);
    // A prompt mico did not see typed (a subagent's task, a scheduled one)
    // is shown whole.
    if (typed.empty() && s.source == "USER_EXPLICIT") typed = content;
    if (blank(typed)) return;
    Event e;
    e.kind = EventKind::User;
    e.text = unwrap_pasted_content(arena, arena.add(typed));
    out.push_back(e);
    return;
  }

  if (s.type == "PLANNER_RESPONSE") {
    if (const std::string thought = unescape(s.thinking); !blank(thought)) {
      Event e;
      e.kind = EventKind::Thinking;
      e.text = arena.add(thought);
      out.push_back(e);
    }
    const std::string text = unescape(s.content);
    if (!blank(text)) {
      Event e;
      e.kind = EventKind::Assistant;
      e.text = arena.add(text);
      out.push_back(e);
    }
    int nth = 0;
    for_each_agy_call(s.tool_calls, [&](const AgyCall& c) { add_call(arena, c, agy_call_id(s.index, nth++), out); });
    // A reply that calls no tool ends the turn.
    if (nth == 0 && !blank(text)) {
      Event end;
      end.kind = EventKind::TurnEnd;
      out.push_back(end);
    }
    return;
  }

  if (s.type == "GENERIC") {
    Event r;
    r.kind = EventKind::ToolResult;
    r.tool_id = agy_call_id(s.index - 1, 0);
    // A command sent to the background returns at once, still running.
    r.ok = s.status == "DONE" || s.status == "RUNNING";
    std::string text = agy_result_text(unescape(s.content));
    if (s.status == "RUNNING") r.name = arena.add(agy_running_task(text));
    if (!r.ok && text.empty()) text = unescape(s.error);
    if (text.starts_with("Encountered error in step execution: ")) text.erase(0, 37);
    r.text = add_capped(arena, text);
    out.push_back(r);
    return;
  }

  if (s.type == "SYSTEM_MESSAGE") {
    std::string sender;
    const std::string text = agy_message_body(s, sender);
    if (blank(text)) return;
    Event e;
    if (agy_conversation_id(sender)) {
      // Another agent's: a subagent's report, or the task its parent set it.
      e.kind = EventKind::Peer;
      e.name = arena.add("agent " + sender.substr(0, 8));
      e.text = arena.add(text);
    } else if (sender.find("/task-") != std::string::npos ||
               (sender == "system" && text.starts_with("Subagent ") && text.find(" has gone idle.") != std::string::npos)) {
      // A background command's or a subagent's news: one line. What the
      // subagent said is in its own chat.
      bool ok = true;
      e.kind = EventKind::TaskStatus;
      e.text = arena.add(agy_task_line(text, &ok));
      // Link the final output to the original terminal in Work, even after
      // the running task has been removed from the live list.
      if (agy_finished_task(text, sender)) {
        e.name = arena.add(sender);
        e.detail = add_capped(arena, text);
      }
      e.ok = ok;
    } else {
      e.kind = EventKind::Notice;
      e.text = add_capped(arena, text);
    }
    out.push_back(e);
    return;
  }

  // The summary a compaction leaves the model.
  if (s.type == "CHECKPOINT") {
    Event e;
    e.kind = EventKind::Notice;
    e.text = arena.add("Conversation compacted");
    out.push_back(e);
    return;
  }
  translation_warning(arena, out, id(), "step type " + std::string(s.type), raw);
}

void AntigravityAdapter::observe(std::string_view raw, SessionState& st) const {
  if (!text::contains(raw, "\"model\":\"")) return;
  AgyStep s;
  if (!read_agy_step(raw, s) || s.model.empty()) return;
  std::string model;
  js::unescape_append(s.model, model);
  st.set("model", "Model", model);
}

void AntigravityAdapter::seed_state(SessionState& st) const {
  st.declare("model", "Model");
  st.declare("mode", "mode");
}

// run_command's toolSummary: "List files".
std::string AntigravityAdapter::tool_description(std::string_view line, uint64_t tool_id) const {
  AgyStep s;
  if (!read_agy_step(line, s)) return {};
  std::string out;
  int nth = 0;
  for_each_agy_call(s.tool_calls, [&](const AgyCall& c) {
    if (agy_call_id(s.index, nth++) != tool_id) return;
    out = unescape(member(c.args, "toolSummary"));
  });
  return out;
}

std::string agy_tool_name(const AgyCall& c) {
  if (c.name != "call_mcp_tool") return c.name;
  return "mcp__" + unescape(member(c.args, "ServerName")) + "__" + unescape(member(c.args, "ToolName"));
}

int64_t agy_completed_at(std::string_view content) {
  constexpr std::string_view kHead = "Completed At: ";
  const size_t at = content.find(kHead);
  if (at == std::string_view::npos) return 0;
  std::string_view t = content.substr(at + kHead.size());
  t = t.substr(0, std::min(t.find('\\'), t.find('\n')));
  int64_t ms = parse_time(t);
  if (!ms) return 0;
  // "2026-12-10T13:53:22+01:00": the offset after the seconds and fraction.
  size_t p = 19;
  while (p < t.size() && (t[p] == '.' || (t[p] >= '0' && t[p] <= '9'))) p++;
  if (p + 6 <= t.size() && (t[p] == '+' || t[p] == '-') && t[p + 3] == ':') {
    const auto digit = [&](size_t i) { return t[i] >= '0' && t[i] <= '9' ? t[i] - '0' : -100; };
    const int minutes = (digit(p + 1) * 10 + digit(p + 2)) * 60 + digit(p + 4) * 10 + digit(p + 5);
    if (minutes >= 0) ms -= (t[p] == '+' ? 1 : -1) * int64_t(minutes) * 60000;
  }
  return ms;
}

}  // namespace mico
