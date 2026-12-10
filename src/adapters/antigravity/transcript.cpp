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

// What a call works on, for its row: the command, the file, the query.
std::string call_summary(const AgyCall& c) {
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
  if (!(c.name == "ask_question" && build_question(e, arena, c.args))) {
    e.summary = arena.add(call_summary(c));
    e.detail = call_detail(arena, c);
  }
  out.push_back(e);
}

}  // namespace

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
    e.text = unwrap_pasted_content(arena, add_capped(arena, typed));
    out.push_back(e);
    return;
  }

  if (s.type == "PLANNER_RESPONSE") {
    if (const std::string thought = unescape(s.thinking); !blank(thought)) {
      Event e;
      e.kind = EventKind::Thinking;
      e.text = add_capped(arena, thought);
      out.push_back(e);
    }
    const std::string text = unescape(s.content);
    if (!blank(text)) {
      Event e;
      e.kind = EventKind::Assistant;
      e.text = add_capped(arena, text);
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
    r.ok = s.status == "DONE";
    std::string text = agy_result_text(unescape(s.content));
    if (!r.ok && text.empty()) text = unescape(s.error);
    if (text.starts_with("Encountered error in step execution: ")) text.erase(0, 37);
    r.text = add_capped(arena, text);
    out.push_back(r);
    return;
  }

  if (s.type == "SYSTEM_MESSAGE") {
    // A note agy gives the model, wrapped: "<SYSTEM_MESSAGE>\n[Message] …
    // priority=… content=<text>\n</SYSTEM_MESSAGE>". Low priority ones are
    // housekeeping, as the one every resume brings ("your subagents have
    // been stopped"): agy shows none of them, nor does mico.
    std::string text = unescape(s.content);
    if (const size_t m = text.find("[Message] "); m != std::string::npos) {
      const size_t eol = text.find('\n', m);
      const std::string_view head = std::string_view(text).substr(m, eol == std::string::npos ? std::string::npos : eol - m);
      if (head.find(" priority=MESSAGE_PRIORITY_LOW ") != std::string_view::npos) return;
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
    if (blank(text)) return;
    Event e;
    e.kind = EventKind::Notice;
    e.text = add_capped(arena, text);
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

void AntigravityAdapter::seed_state(SessionState& st) const { st.declare("model", "Model"); }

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
