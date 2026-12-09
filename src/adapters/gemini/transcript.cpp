#include <algorithm>

#include "adapters/gemini/gemini.h"
#include "adapters/tool_calls.h"
#include "adapters/translation.h"
#include "adapters/user_text.h"
#include "base/fs.h"
#include "base/text.h"

// Reading a gemini transcript: see gemini.h.
namespace mico {

bool read_gemini_message(std::string_view raw, GeminiMessage& m) {
  if (!raw.starts_with("{\"") || raw.starts_with("{\"$")) return false;
  bool has_id = false;
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "id") { m.id = v.body(); has_id = v.is_string(); }
    else if (k == "type") m.type = v.body();
    else if (k == "timestamp") m.timestamp = v.body();
    else if (k == "model") m.model = v.body();
    else if (k == "content") m.content = v;
    else if (k == "displayContent") m.display = v;
    else if (k == "toolCalls") m.tool_calls = v;
    else if (k == "thoughts") m.thoughts = v;
    else if (k == "tokens") m.tokens = v;
    return true;
  });
  return has_id && !m.type.empty();
}

void for_each_gemini_call(const js::Value& tool_calls, const std::function<void(const GeminiCall&)>& fn) {
  if (!tool_calls.is_array()) return;
  js::scan_array(tool_calls.raw, [&](const js::Value& item) {
    if (!item.is_object()) return true;
    GeminiCall c;
    js::scan_object(item.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "id") c.id = v.body();
      else if (k == "name") c.name = v.body();
      else if (k == "status") c.status = v.body();
      else if (k == "timestamp") c.timestamp = v.body();
      else if (k == "agentId") c.agent_id = v.body();
      else if (k == "args") c.args = v;
      else if (k == "result") c.result = v;
      else if (k == "resultDisplay") c.display = v;
      return true;
    });
    if (!c.id.empty()) fn(c);
    return true;
  });
}

namespace {

std::string unescape(std::string_view body) {
  std::string s;
  js::unescape_append(body, s);
  return s;
}
std::string unescape(const js::Value& v) { return v.is_string() ? unescape(v.body()) : std::string(); }

// What a message's content (a string, or an array of parts) says. Parts are
// joined as gemini joins them, with nothing between: each brings its own
// line breaks. Images (inlineData) are drawn from the line by the chat itself.
struct Parts {
  std::string text, thought;
  bool tool_response = false;
  std::vector<std::string_view> unknown;  // parts mico cannot show
};
void read_parts(const js::Value& content, Parts& p) {
  if (content.is_string()) {
    js::unescape_append(content.body(), p.text);
    return;
  }
  if (!content.is_array()) return;
  js::scan_array(content.raw, [&](const js::Value& part) {
    if (!part.is_object()) {
      if (part.is_string()) js::unescape_append(part.body(), p.text);
      return true;
    }
    js::Value text{};
    bool thought = false, known = false;
    js::scan_object(part.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "text") text = v;
      else if (k == "thought") thought = v.is_true();
      else if (k == "functionResponse") p.tool_response = known = true;
      // The calls are read from the message's toolCalls, which has them with
      // their results.
      else if (k == "functionCall" || k == "inlineData") known = true;
      return true;
    });
    if (text.is_string()) js::unescape_append(text.body(), thought ? p.thought : p.text);
    else if (!known) p.unknown.push_back(part.raw);
    return true;
  });
}

bool blank(std::string_view s) { return s.find_first_not_of(" \t\r\n") == std::string_view::npos; }

// Context gemini adds as a user turn of its own, which it leaves out of its
// own chat too.
bool injected(std::string_view text) {
  const size_t a = text.find_first_not_of(" \t\r\n");
  if (a == std::string_view::npos) return true;
  text.remove_prefix(a);
  return text.starts_with("<session_context>") || text.starts_with("<hook_context>");
}

Str add_capped(Arena& arena, std::string_view s) { return arena.add(s.substr(0, Arena::kMaxText)); }

// What a call works on, for its row: the command, the file, the pattern.
Str call_summary(Arena& arena, const js::Value& args) {
  if (!args.is_object()) return {};
  static constexpr std::string_view kByName[] = {"command", "file_path", "dir_path", "pattern", "query",
                                                 "url",     "prompt",    "name",     "path",    "fact",
                                                 "description"};
  js::Value best{}, fallback{};
  size_t rank = std::size(kByName);
  js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
    if (!v.is_string()) return true;
    for (size_t i = 0; i < rank; i++)
      if (k == kByName[i]) {
        best = v;
        rank = i;
        return rank != 0;
      }
    if (fallback.type == js::Type::Null) fallback = v;
    return true;
  });
  const js::Value& pick = best.is_string() ? best : fallback;
  return pick.is_string() ? arena.add(tools::one_line(unescape(pick), 400)) : Str{};
}

void put_prefixed(Arena& a, std::string_view text, char prefix, size_t max_lines) {
  size_t pos = 0, n = 0;
  while (pos < text.size() && n < max_lines) {
    size_t nl = text.find('\n', pos);
    const size_t end = nl == std::string_view::npos ? text.size() : nl;
    a.put(std::string_view(&prefix, 1));
    a.put(text.substr(pos, end - pos));
    a.put("\n");
    n++;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
}

// What an edit is about to do, from its arguments: a written file's content
// as added lines, a replacement as its old lines then its new.
Str call_detail(Arena& arena, std::string_view name, const js::Value& args) {
  if ((name != "write_file" && name != "replace") || !args.is_object()) return {};
  std::string content, old_s, new_s;
  js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "content") content = unescape(v);
    else if (k == "old_string") old_s = unescape(v);
    else if (k == "new_string") new_s = unescape(v);
    return true;
  });
  const uint32_t at = arena.open();
  if (name == "write_file") {
    put_prefixed(arena, content, '+', 400);
  } else {
    put_prefixed(arena, old_s, '-', 200);
    put_prefixed(arena, new_s, '+', 200);
  }
  return arena.close(at);
}

// A finished edit's diff, as gemini shows it: resultDisplay.fileDiff, a
// unified diff whose file header is left out.
std::string result_diff(const GeminiCall& c) {
  if (!c.display.is_object()) return {};
  std::string diff;
  js::scan_object(c.display.raw, [&](std::string_view k, const js::Value& v) {
    if (k != "fileDiff" || !v.is_string()) return true;
    diff = unescape(v);
    return false;
  });
  const size_t hunk = diff.starts_with("@@") ? 0 : diff.find("\n@@");
  if (hunk == std::string::npos) return {};
  diff.erase(0, hunk == 0 ? 0 : hunk + 1);
  while (diff.ends_with('\n')) diff.pop_back();
  return diff;
}

// What the model was told a call returned: each functionResponse's output,
// or its error.
std::string response_text(const js::Value& result) {
  std::string out;
  if (result.is_string()) return unescape(result);
  if (!result.is_array()) return out;
  js::scan_array(result.raw, [&](const js::Value& part) {
    if (!part.is_object()) return true;
    js::scan_object(part.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "text" && v.is_string()) {
        out += unescape(v);
      } else if (k == "functionResponse" && v.is_object()) {
        js::scan_object(v.raw, [&](std::string_view fk, const js::Value& fv) {
          if (fk != "response" || !fv.is_object()) return true;
          js::scan_object(fv.raw, [&](std::string_view rk, const js::Value& rv) {
            if ((rk == "output" || rk == "error" || rk == "content") && rv.is_string()) {
              if (!out.empty()) out += "\n";
              out += unescape(rv);
            }
            return true;
          });
          return false;
        });
      }
      return true;
    });
    return out.size() < Arena::kMaxText;
  });
  return out;
}

// Shell output reaches the model wrapped; gemini shows it without.
std::string unwrap_untrusted(std::string s) {
  constexpr std::string_view open = "<untrusted_context>", close = "</untrusted_context>";
  const size_t a = s.find(open);
  if (a == std::string::npos) return s;
  const size_t b = s.rfind(close);
  std::string inner = s.substr(a + open.size(), (b == std::string::npos || b < a ? s.size() : b) - a - open.size());
  while (!inner.empty() && inner.front() == '\n') inner.erase(0, 1);
  while (!inner.empty() && inner.back() == '\n') inner.pop_back();
  return inner;
}

// ask_user's answer is {"answers":{"0":"Blue"}}, keyed by the question's
// place. Written the way claude writes its own — "<question>"="<answer>" —
// which is what a question card reads its answers from.
std::string ask_answers(const GeminiCall& c, std::string_view output) {
  std::vector<std::string> questions;
  js::scan_object(c.args.raw, [&](std::string_view k, const js::Value& v) {
    if (k != "questions" || !v.is_array()) return true;
    js::scan_array(v.raw, [&](const js::Value& q) {
      std::string text;
      if (q.is_object())
        js::scan_object(q.raw, [&](std::string_view qk, const js::Value& qv) {
          if (qk == "question") text = unescape(qv);
          return true;
        });
      questions.push_back(std::move(text));
      return true;
    });
    return false;
  });
  std::vector<std::pair<int, std::string>> answers;
  js::scan_object(output, [&](std::string_view k, const js::Value& v) {
    if (k != "answers" || !v.is_object()) return true;
    js::scan_object(v.raw, [&](std::string_view i, const js::Value& a) {
      answers.emplace_back(std::atoi(std::string(i).c_str()), a.is_string() ? unescape(a) : std::string(a.raw));
      return true;
    });
    return false;
  });
  if (answers.empty()) return std::string(output);
  std::sort(answers.begin(), answers.end());
  std::string out = "User has answered your questions: ";
  for (size_t i = 0; i < answers.size(); i++) {
    const auto& [at, answer] = answers[i];
    if (i) out += ", ";
    const std::string q = at >= 0 && size_t(at) < questions.size() ? questions[size_t(at)] : std::to_string(at);
    out += "\"" + q + "\"=\"" + answer + "\"";
  }
  return out + ".";
}

void add_call(Arena& arena, const GeminiCall& c, std::vector<Event>& out) {
  Event e;
  e.kind = EventKind::ToolCall;
  e.tool_id = hash_id(c.id);
  // Its own copy: the arena moves as it grows.
  const std::string name = unescape(c.name);
  e.name = arena.add(name);
  if (is_mico_plot(name) && c.args.is_object()) {
    make_chart_event(e, arena, c.args.raw);
  } else if (!(name == "ask_user" && build_question(e, arena, c.args))) {
    e.summary = call_summary(arena, c.args);
    e.detail = call_detail(arena, name, c.args);
  }
  out.push_back(e);
  if (!c.done()) return;

  Event r;
  r.kind = EventKind::ToolResult;
  r.tool_id = e.tool_id;
  r.ok = c.status == "success";
  std::string text;
  text = gemini_display_text(c.display);
  if (text.empty() || name == "ask_user") text = unwrap_untrusted(response_text(c.result));
  if (name == "ask_user" && r.ok) text = ask_answers(c, text);
  if (text.empty() && c.status == "cancelled") text = "Cancelled";
  r.text = add_capped(arena, text);
  if (r.ok)
    if (const std::string diff = result_diff(c); !diff.empty()) r.detail = add_capped(arena, diff);
  out.push_back(r);
}

}  // namespace

std::string gemini_display_text(const js::Value& display) {
  std::string out;
  if (display.is_string()) {
    js::unescape_append(display.body(), out);
    return out;
  }
  if (!display.is_array()) return out;
  js::scan_array(display.raw, [&](const js::Value& row) {
    if (!row.is_array()) return true;
    const size_t start = out.size();
    js::scan_array(row.raw, [&](const js::Value& span) {
      if (span.is_object())
        js::scan_object(span.raw, [&](std::string_view k, const js::Value& v) {
          if (k == "text" && v.is_string()) js::unescape_append(v.body(), out);
          return k != "text";
        });
      return true;
    });
    while (out.size() > start && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    out += '\n';
    return out.size() < Arena::kMaxText;
  });
  while (!out.empty() && out.back() == '\n') out.pop_back();
  return out;
}

uint64_t GeminiAdapter::record_key(std::string_view raw) const {
  // gemini writes a message's id first.
  constexpr std::string_view kHead = "{\"id\":\"";
  if (raw.starts_with(kHead)) {
    const size_t end = raw.find('"', kHead.size());
    return end == std::string_view::npos ? 0 : hash_id(raw.substr(kHead.size(), end - kHead.size()));
  }
  GeminiMessage m;
  return read_gemini_message(raw, m) ? hash_id(m.id) : 0;
}

uint64_t GeminiAdapter::rewinds_to(std::string_view raw) const {
  constexpr std::string_view kHead = "{\"$rewindTo\":\"";
  if (!raw.starts_with(kHead)) return 0;
  const size_t end = raw.find('"', kHead.size());
  return end == std::string_view::npos ? 0 : hash_id(raw.substr(kHead.size(), end - kHead.size()));
}

void GeminiAdapter::parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const {
  GeminiMessage m;
  if (!read_gemini_message(raw, m)) {
    // The session's metadata, its changes, and context management's own
    // bookkeeping (what the model is shown, not what was said).
    if (!(raw.starts_with("{\"$set\"") || raw.starts_with("{\"$patch\"") || raw.starts_with("{\"$rewindTo\"") ||
          raw.starts_with("{\"sessionId\"") || blank(raw)))
      translation_warning(arena, out, id(), "record", raw);
    return;
  }
  const auto unknown = [&](const Parts& p) {
    for (std::string_view part : p.unknown)
      translation_warning(arena, out, id(), "content part", part);
  };

  if (m.type == "user") {
    Parts p;
    read_parts(m.content, p);
    // A tool's response, which the call it answers already shows.
    if (p.tool_response) return;
    // What the user typed, before gemini added the files it names.
    if (m.display.type != js::Type::Null) {
      Parts shown;
      read_parts(m.display, shown);
      if (!blank(shown.text)) p.text = std::move(shown.text);
    }
    unknown(p);
    if (blank(p.text) || injected(p.text)) return;
    Event e;
    e.kind = EventKind::User;
    e.text = unwrap_pasted_content(arena, add_capped(arena, p.text));
    out.push_back(e);
    return;
  }

  if (m.type == "gemini") {
    if (m.thoughts.is_array())
      js::scan_array(m.thoughts.raw, [&](const js::Value& t) {
        if (!t.is_object()) return true;
        std::string subject, description;
        js::scan_object(t.raw, [&](std::string_view k, const js::Value& v) {
          if (k == "subject") subject = unescape(v);
          else if (k == "description") description = unescape(v);
          return true;
        });
        if (blank(subject) && blank(description)) return true;
        Event e;
        e.kind = EventKind::Thinking;
        const uint32_t at = arena.open();
        if (!blank(subject)) arena.put("**" + subject + "**" + (blank(description) ? "" : "\n\n"));
        arena.put(description);
        e.text = arena.close(at);
        out.push_back(e);
        return true;
      });
    Parts p;
    read_parts(m.content, p);
    unknown(p);
    if (!blank(p.thought)) {
      Event e;
      e.kind = EventKind::Thinking;
      e.text = add_capped(arena, p.thought);
      out.push_back(e);
    }
    if (!blank(p.text)) {
      Event e;
      e.kind = EventKind::Assistant;
      e.text = add_capped(arena, p.text);
      out.push_back(e);
    }
    bool calls = false;
    for_each_gemini_call(m.tool_calls, [&](const GeminiCall& c) {
      calls = true;
      add_call(arena, c, out);
    });
    // A reply that calls no tool ends the turn.
    if (!calls && !blank(p.text)) {
      Event end;
      end.kind = EventKind::TurnEnd;
      out.push_back(end);
    }
    return;
  }

  // What gemini's own chat showed as a note: an import, a compression, an
  // error the turn ended on.
  if (m.type == "info" || m.type == "warning" || m.type == "error") {
    Parts p;
    read_parts(m.content, p);
    if (blank(p.text)) return;
    Event e;
    e.kind = EventKind::Notice;
    e.text = add_capped(arena, (m.type == "info" ? "" : m.type == "error" ? "Error: " : "Warning: ") + p.text);
    out.push_back(e);
    return;
  }
  translation_warning(arena, out, id(), "message type " + std::string(m.type), raw);
}

void GeminiAdapter::observe(std::string_view raw, SessionState& st) const {
  if (!text::contains(raw, "\"model\":\"")) return;
  GeminiMessage m;
  if (!read_gemini_message(raw, m) || m.type != "gemini" || m.model.empty()) return;
  st.set("model", "Model", unescape(m.model));
}

void GeminiAdapter::seed_state(SessionState& st) const { st.declare("model", "Model"); }

std::string GeminiAdapter::tool_description(std::string_view line, uint64_t tool_id) const {
  GeminiMessage m;
  if (!read_gemini_message(line, m)) return {};
  std::string out;
  for_each_gemini_call(m.tool_calls, [&](const GeminiCall& c) {
    if (hash_id(c.id) != tool_id || !c.args.is_object()) return;
    js::scan_object(c.args.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "description") out = unescape(v);
      return true;
    });
  });
  return out;
}

// A subagent's run is <chats>/<session id>/<agent id>.jsonl, and the call
// names the agent once it has run.
void GeminiAdapter::call_subagents(const std::string& path, std::string_view line, uint64_t tool_id,
                                   std::vector<SubagentRun>& out) const {
  GeminiMessage m;
  if (!read_gemini_message(line, m) || !text::contains(line, "\"agentId\"")) return;
  for_each_gemini_call(m.tool_calls, [&](const GeminiCall& c) {
    if (hash_id(c.id) != tool_id || c.agent_id.empty()) return;
    thread_local std::string buf;
    std::string session;
    js::scan_object(fs::read_first_line(path, buf), [&](std::string_view k, const js::Value& v) {
      if (k == "sessionId") session = unescape(v);
      return session.empty();
    });
    const std::string agent = unescape(c.agent_id);
    if (session.empty() || session.find('/') != std::string::npos || agent.find('/') != std::string::npos) return;
    SubagentRun r;
    r.id = agent;
    r.kind = unescape(c.name);
    if (c.args.is_object())
      js::scan_object(c.args.raw, [&](std::string_view k, const js::Value& v) {
        if ((k == "agent_name" || k == "name") && v.is_string()) r.name = unescape(v);
        return true;
      });
    if (r.name.empty()) r.name = r.kind;
    r.path = path.substr(0, path.rfind('/') + 1) + session + "/" + agent + ".jsonl";
    out.push_back(std::move(r));
  });
}

}  // namespace mico
