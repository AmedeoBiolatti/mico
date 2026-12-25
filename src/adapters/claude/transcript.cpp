#include <iterator>

#include "adapters/claude/claude.h"
#include "adapters/user_text.h"

namespace mico {
namespace {

// Joins a `content` field, which is either a string or an array of blocks, into
// one arena run. Only text-bearing blocks contribute.
// At most `cap` bytes: a tool's output is capped, a message is not.
Str add_content(Arena& arena, const js::Value& content, size_t cap = Arena::kMaxText) {
  if (content.is_string()) return arena.add_json(content, cap);
  uint32_t off = arena.open();
  if (content.is_array()) {
    bool first = true;
    js::scan_array(content.raw, [&](const js::Value& b) {
      if (b.is_string()) {
        if (!first) arena.put("\n");
        arena.put_json(b, cap);
        first = false;
        return true;
      }
      if (!b.is_object()) return true;
      js::scan_object(b.raw, [&](std::string_view k, const js::Value& v) {
        if (k != "text" || !v.is_string()) return true;
        if (!first) arena.put("\n");
        arena.put_json(v, cap);
        first = false;
        return false;
      });
      return arena.since(off) < cap;
    });
  }
  return arena.close(off);
}

// Preferred argument to show for a tool call, in priority order.
Str tool_arg_summary(Arena& arena, const js::Value& input) {
  if (!input.is_object()) return {};
  static constexpr std::string_view kByName[] = {"command", "file_path", "pattern",
                                                 "description", "path", "prompt", "url"};
  js::Value best{};
  int best_rank = 99;
  js::Value fallback{};

  js::scan_object(input.raw, [&](std::string_view k, const js::Value& v) {
    if (!v.is_string()) return true;
    for (int i = 0; i < int(std::size(kByName)); i++) {
      if (k == kByName[i]) {
        if (i < best_rank) { best_rank = i; best = v; }
        return best_rank != 0;  // "command" wins outright; stop scanning
      }
    }
    if (fallback.type == js::Type::Null) fallback = v;
    return true;
  });
  const js::Value& pick = best_rank < 99 ? best : fallback;
  return pick.is_string() ? arena.add_json(pick) : Str{};
}

// Writes `text` into the arena with every line prefixed, so the chat can show
// an edit as a diff instead of as two opaque blobs.
void put_prefixed(Arena& a, std::string_view text, char prefix, size_t max_lines) {
  size_t pos = 0, n = 0;
  while (pos <= text.size() && n < max_lines) {
    size_t nl = text.find('\n', pos);
    size_t end = nl == std::string_view::npos ? text.size() : nl;
    a.put(std::string_view(&prefix, 1));
    a.put(text.substr(pos, end - pos));
    a.put("\n");
    n++;
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
}

// Builds the expanded payload for edit-shaped tools. Returns an empty slice for
// tools that have no natural diff, which leaves them showing their arguments.
Str build_detail(Arena& arena, std::string_view name, const js::Value& input) {
  if (!input.is_object()) return {};
  const bool is_edit = name == "Edit" || name == "NotebookEdit";
  const bool is_write = name == "Write";
  if (!is_edit && !is_write) return {};

  js::Value old_s{}, new_s{}, content{};
  js::scan_object(input.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "old_string") old_s = v;
    else if (k == "new_string") new_s = v;
    else if (k == "content") content = v;
    return true;
  });

  thread_local std::string scratch;
  auto unesc = [&](const js::Value& v) -> std::string_view {
    scratch.clear();
    if (v.is_string()) js::unescape_append(v.body(), scratch);
    return scratch;
  };

  constexpr size_t kMaxDiffLines = 400;
  uint32_t off = arena.open();
  if (is_write) {
    put_prefixed(arena, unesc(content), '+', kMaxDiffLines);
  } else {
    put_prefixed(arena, unesc(old_s), '-', kMaxDiffLines / 2);
    put_prefixed(arena, unesc(new_s), '+', kMaxDiffLines / 2);
  }
  return arena.close(off);
}

// Claude records slash-commands, their output, and injected reminders as user
// messages. They are not things the user said, and left alone they outnumber
// the real turns. Rewrites `text` in place and returns what it really is.
EventKind classify_user_text(Arena& arena, Str& text) {
  std::string_view v = arena.view(text);
  auto starts = [&](std::string_view m) {
    return v.size() >= m.size() && v.compare(0, m.size(), m) == 0;
  };

  // The output of a slash command is machinery.
  if (starts("<local-command-stdout>") || starts("<local-command-caveat>")) return EventKind::Meta;

  // A slash command the user ran (/model, /clear, …) is control, not
  // conversation. It is hidden entirely; its effect shows up as a state
  // change, not as a chat line.
  if (starts("<command-name>")) return EventKind::Meta;

  // Reminders are injected into otherwise real turns; strip them and keep the
  // rest. If nothing survives, the whole record was machinery.
  static constexpr std::string_view kOpen = "<system-reminder>";
  static constexpr std::string_view kClose = "</system-reminder>";
  if (v.find(kOpen) == std::string_view::npos) return EventKind::User;

  uint32_t off = arena.open();
  size_t pos = 0;
  while (pos < v.size()) {
    size_t a = v.find(kOpen, pos);
    if (a == std::string_view::npos) { arena.put(v.substr(pos)); break; }
    arena.put(v.substr(pos, a - pos));
    size_t b = v.find(kClose, a);
    if (b == std::string_view::npos) break;
    pos = b + kClose.size();
  }
  Str stripped = arena.close(off);

  std::string_view out = arena.view(stripped);
  size_t lo = 0, hi = out.size();
  while (lo < hi && (out[lo] == ' ' || out[lo] == '\n' || out[lo] == '\t')) lo++;
  while (hi > lo && (out[hi - 1] == ' ' || out[hi - 1] == '\n' || out[hi - 1] == '\t')) hi--;
  text = Str{stripped.off + uint32_t(lo), uint32_t(hi - lo)};
  return text.empty() ? EventKind::Meta : EventKind::User;
}

// Background commands are reported as synthetic user messages. Render their
// summary as task activity instead of attributing the XML envelope to the user.
bool task_notification(Arena& arena, Event& e) {
  auto source = arena.view(e.text);
  while (!source.empty() && (source.front() == ' ' || source.front() == '\n' ||
                            source.front() == '\r' || source.front() == '\t')) source.remove_prefix(1);
  constexpr std::string_view open = "<task-notification>", close = "</task-notification>";
  if (!source.starts_with(open)) return false;
  const size_t end = source.find(close, open.size());
  if (end == std::string_view::npos) return false;
  // Only a whole notification is synthetic. Quoted examples and messages
  // with additional human text retain their original content.
  if (source.substr(end + close.size()).find_first_not_of(" \t\r\n") != std::string_view::npos) return false;
  source = source.substr(open.size(), end - open.size());
  const auto field = [&](std::string_view name) {
    const std::string a = "<" + std::string(name) + ">";
    const std::string b = "</" + std::string(name) + ">";
    const size_t start = source.find(a);
    if (start == std::string_view::npos) return std::string_view{};
    const size_t finish = source.find(b, start + a.size());
    if (finish == std::string_view::npos) return std::string_view{};
    return source.substr(start + a.size(), finish - start - a.size());
  };
  // Any whole envelope naming a task is Claude's: completions, failures,
  // "stopped" orphans left by a previous session, and Monitor events (which
  // carry an <event> and no <status> at all).
  if (field("task-id").empty()) return false;
  const auto status = field("status");
  const auto id = field("tool-use-id");
  e.tool_id = id.empty() ? 0 : hash_id(id);
  e.ok = status.empty() || status == "completed";
  std::string summary(field("summary"));
  if (summary.empty()) summary = status.empty() ? "Background task update" : "Background task " + std::string(status);
  if (const auto event = field("event"); !event.empty()) summary += " \xE2\x80\x94 " + std::string(event);  // —
  // Decode XML's named entities in a single pass (never interpret markup in
  // the summary as another notification).
  std::string display;
  for (size_t i = 0; i < summary.size();) {
    bool decoded = false;
    for (const auto& [entity, value] : {std::pair{"&amp;", '&'}, {"&lt;", '<'},
                                      {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}}) {
      if (std::string_view(summary).substr(i).starts_with(entity)) {
        display += value;
        i += std::char_traits<char>::length(entity);
        decoded = true;
        break;
      }
    }
    if (!decoded) display += summary[i++];
  }
  e.text = arena.add(display);
  e.kind = EventKind::TaskStatus;
  return true;
}

}  // namespace

void ClaudeAdapter::seed_state(SessionState& st) const {
  st.declare("model", "model");
  st.declare("effort", "effort");
  st.declare("mode", "mode");
  st.declare("perm", "permissions");
}

void ClaudeAdapter::observe(std::string_view raw, SessionState& st) const {
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "type") {
      // Mode records lead with their type, so they resolve immediately.
      std::string_view t = v.body();
      return t == "mode" || t == "permission-mode" || t == "assistant";
    }
    if (k == "mode") st.set("mode", "mode", v.body());
    else if (k == "permissionMode") st.set("perm", "permissions", v.body());
    else if (k == "effort") st.set("effort", "effort", v.body());
    else if (k == "message") {
      js::scan_object(v.raw, [&](std::string_view mk, const js::Value& mv) {
        if (mk != "model") return true;
        st.set("model", "model", mv.body());
        return false;
      });
    }
    return true;
  });
}

bool ClaudeAdapter::owns_images(std::string_view raw) const {
  bool message = false, compact_summary = false;
  js::scan_keys(raw, [&](std::string_view k, std::string_view rest) {
    if (k == "type") {
      const auto type = js::string_body(rest);
      message = type == "user" || type == "assistant";
      if (!message) return false;
    } else if (k == "isCompactSummary") {
      compact_summary = rest.starts_with("true");
      if (compact_summary) return false;
    }
    return true;
  });
  // Request/debug records can mirror whole messages, including screenshots.
  // Only the conversation records own those images.
  return message && !compact_summary;
}

namespace {

// The list a TodoWrite call sets: its input is the whole of it, {"todos":
// [{"content": "Run the tests", "status": "in_progress", "activeForm": …}]}.
bool todo_write(const js::Value& input, TodoList& out) {
  out.clear();
  if (!input.is_object()) return false;
  TodoPhase phase;
  js::scan_object(input.raw, [&](std::string_view k, const js::Value& v) {
    if (k != "todos" || !v.is_array()) return true;
    js::scan_array(v.raw, [&](const js::Value& item) {
      if (!item.is_object()) return true;
      TodoTask t;
      js::scan_object(item.raw, [&](std::string_view tk, const js::Value& tv) {
        if (tk == "content" && tv.is_string()) js::unescape_append(tv.body(), t.text);
        else if (tk == "status") t.status = todo_status(tv.body());
        return true;
      });
      if (!t.text.empty()) phase.tasks.push_back(std::move(t));
      return true;
    });
    return false;
  });
  if (phase.tasks.empty()) return false;
  out.phases.push_back(std::move(phase));
  return true;
}

}  // namespace

void ClaudeAdapter::parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const {
  // Metadata records (mode, permission-mode, ai-title, …) write "type" as
  // their first key, so they are rejected after one member. User and
  // assistant records lead with parentUuid, so their type is found later —
  // but skipping the message object is a depth scan, not a parse.
  js::Value message{};
  bool is_user = false, is_assistant = false, is_meta = false;
  bool is_system = false, compact_summary = false;
  bool is_queue = false, is_attachment = false;
  bool ends_turn = false;  // the receipt of a subagent's handback
  std::string_view queue_op;
  js::Value queue_text{}, attachment{};

  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    // An attachment record writes its object before its type; take it
    // whichever comes first and stop once both are in.
    if (k == "attachment") { attachment = v; return !is_attachment; }
    if (k == "type") {
      std::string_view t = v.body();
      is_user = t == "user";
      is_assistant = t == "assistant";
      is_system = t == "system";
      is_queue = t == "queue-operation";
      is_attachment = t == "attachment";
      if (is_attachment) return attachment.type == js::Type::Null;
      return is_user || is_assistant || is_system || is_queue;
    }
    if (is_queue) {
      if (k == "operation") { queue_op = v.body(); return true; }
      if (k == "content") { queue_text = v; return false; }
      return true;
    }
    if (is_system) {
      // Only a compaction boundary is of interest; its subtype follows type.
      if (k == "subtype") {
        if (v.body() == "compact_boundary") {
          Event e;
          e.kind = EventKind::Notice;
          e.text = arena.add("Conversation compacted");
          out.push_back(e);
        }
        return false;
      }
      return true;
    }
    if (k == "message") { message = v; return true; }
    if (k == "isMeta") { is_meta = v.is_true(); return true; }
    if (k == "toolEndsTurn") { ends_turn = v.is_true(); return true; }
    // The summary a compaction hands the model: pages of recap written for
    // it, not for the reader. The boundary's notice already marks the spot.
    if (k == "isCompactSummary") { compact_summary = v.is_true(); return !compact_summary; }
    return true;
  });

  if (is_attachment) {
    // Of attachments only one kind is conversation: a message the user sent
    // mid-turn, handed to the model at a tool boundary (steering).
    js::Value prompt{};
    bool queued = false;
    js::scan_object(attachment.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "type") { queued = v.body() == "queued_command"; return queued; }
      if (k == "prompt") { prompt = v; return false; }
      return true;
    });
    // Background-task notices ride the same queue; they are not the user.
    if (queued && prompt.is_string() && !prompt.body().starts_with("<")) {
      Event e;
      e.kind = EventKind::User;
      e.text = add_content(arena, prompt, Arena::kWhole);
      if (!e.text.empty()) out.push_back(e);
    }
    return;
  }
  if (is_queue) {
    // What the user sent while the agent worked, until the agent takes it.
    const bool add = queue_op == "enqueue";
    if (!add && queue_op != "dequeue" && queue_op != "remove") return;
    if (queue_text.is_string() && queue_text.body().starts_with("<")) return;  // a task notice
    if (add && !queue_text.is_string()) return;
    Event e;
    e.kind = add ? EventKind::QueueAdd : EventKind::QueueTake;
    if (queue_text.is_string()) e.text = arena.add_json(queue_text, Arena::kWhole);
    out.push_back(e);
    return;
  }
  if ((!is_user && !is_assistant) || !message.is_object() || compact_summary) return;

  js::Value content{};
  std::string_view stop_reason;
  js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "content") content = v;
    else if (k == "stop_reason") stop_reason = v.body();
    return true;
  });
  if (content.type == js::Type::Null) return;

  if (is_user) {
    // A user record carrying tool_result blocks is the tool's output, not a
    // human turn; it must not render as something the user said.
    bool had_result = false;
    if (content.is_array()) {
      js::scan_array(content.raw, [&](const js::Value& b) {
        if (!b.is_object()) return true;
        js::Value inner{};
        uint64_t id = 0;
        bool is_result = false, err = false;
        js::scan_object(b.raw, [&](std::string_view k, const js::Value& v) {
          if (k == "type") is_result = v.body() == "tool_result";
          else if (k == "tool_use_id") id = hash_id(v.body());
          else if (k == "is_error") err = v.is_true();
          else if (k == "content") inner = v;
          return true;
        });
        if (!is_result) return true;
        Event e;
        // A subagent hands its report back through a tool whose result only
        // says it was delivered, and ends the turn: the report is the answer.
        if (ends_turn) {
          e.kind = EventKind::TurnEnd;
          out.push_back(e);
          had_result = true;
          return true;
        }
        e.kind = EventKind::ToolResult;
        e.tool_id = id;
        e.ok = !err;
        if (inner.type != js::Type::Null) e.text = add_content(arena, inner);
        out.push_back(e);
        had_result = true;
        return true;
      });
    }
    if (had_result) return;

    Event e;
    e.text = add_content(arena, content, Arena::kWhole);
    if (e.text.empty()) return;
    e.kind = is_meta ? EventKind::Meta : classify_user_text(arena, e.text);
    if (e.kind == EventKind::User) task_notification(arena, e);
    if (e.kind == EventKind::User) e.text = unwrap_pasted_content(arena, e.text);
    if (!e.text.empty()) out.push_back(e);
    return;
  }

  // Assistant: one record holds thinking + prose + tool calls, in order.
  if (!content.is_array()) return;
  js::scan_array(content.raw, [&](const js::Value& b) {
    if (!b.is_object()) return true;
    js::Value text{}, thinking{}, name{}, id{}, input{};
    std::string_view bt;
    js::scan_object(b.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "type") bt = v.body();
      else if (k == "text") text = v;
      else if (k == "thinking") thinking = v;
      else if (k == "name") name = v;
      else if (k == "id") id = v;
      else if (k == "input") input = v;
      return true;
    });

    Event e;
    if (bt == "text" && text.is_string() && !text.body().empty()) {
      e.kind = EventKind::Assistant;
      e.text = arena.add_json(text, Arena::kWhole);
    } else if (bt == "thinking" && thinking.is_string() && !thinking.body().empty()) {
      e.kind = EventKind::Thinking;
      e.text = arena.add_json(thinking, Arena::kWhole);
    } else if (bt == "tool_use" && name.body() == "SubagentHandback" && input.is_object()) {
      // A subagent's report to its caller: its answer, in markdown.
      js::Value report{};
      js::scan_object(input.raw, [&](std::string_view k, const js::Value& v) {
        if (k == "message") report = v;
        return true;
      });
      if (!report.is_string() || report.body().empty()) return true;
      e.kind = EventKind::Assistant;
      e.text = arena.add_json(report, Arena::kWhole);
    } else if (bt == "tool_use") {
      e.kind = EventKind::ToolCall;
      e.name = name.is_string() ? arena.add_json(name) : arena.add("?");
      e.tool_id = hash_id(id.body());
      if (is_mico_plot(arena.view(e.name)) && input.is_object()) {
        make_chart_event(e, arena, input.raw);
      } else if (name.body() == "ExitPlanMode" && input.is_object()) {
        // The plan in the terminal is a scrolling window. The call carries
        // the complete markdown, even when planFilePath comes before it.
        js::scan_object(input.raw, [&](std::string_view k, const js::Value& v) {
          if (k == "plan" && v.is_string()) e.summary = arena.add_json(v, Arena::kWhole);
          return e.summary.empty();
        });
      } else if (!(is_question_tool(arena.view(e.name)) && build_question(e, arena, input))) {
        e.summary = tool_arg_summary(arena, input);
        e.detail = build_detail(arena, arena.view(e.name), input);
      }
    } else {
      return true;
    }
    out.push_back(e);
    // The call that sets the task list carries the list, drawn under it.
    if (TodoList list; e.kind == EventKind::ToolCall && name.body() == "TodoWrite" && todo_write(input, list))
      out.push_back(make_todo_event(arena, list, e.tool_id));
    return true;
  });
  if (stop_reason == "end_turn" || stop_reason == "stop_sequence") {
    Event end;
    end.kind = EventKind::TurnEnd;
    out.push_back(end);
  }
}

}  // namespace mico
