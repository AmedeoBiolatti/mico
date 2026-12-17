#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include "adapters/pi/form.h"
#include "adapters/pi/pi.h"
#include "adapters/user_text.h"
#include "adapters/translation.h"

// The transcript reader pi and omp share; see pi.h.
namespace mico {

std::string edit_script_paths(std::string_view script) {
  std::vector<std::string_view> paths;
  size_t pos = 0;
  while (pos < script.size()) {
    size_t nl = script.find('\n', pos);
    if (nl == std::string_view::npos) nl = script.size();
    std::string_view line = script.substr(pos, nl - pos);
    pos = nl + 1;
    std::string_view path;
    if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
      path = line.substr(1, line.size() - 2);
      if (const size_t hash = path.rfind('#'); hash != std::string_view::npos) path = path.substr(0, hash);
    } else {
      for (std::string_view tag : {std::string_view("*** Update File: "), std::string_view("*** Add File: "),
                                   std::string_view("*** Delete File: ")})
        if (line.starts_with(tag)) path = line.substr(tag.size());
    }
    if (!path.empty() && std::find(paths.begin(), paths.end(), path) == paths.end()) paths.push_back(path);
  }
  std::string out;
  for (std::string_view p : paths) {
    if (!out.empty()) out += ", ";
    out += p;
  }
  return out;
}

namespace {

// content is an array of {"type":"text","text":...} blocks (images and other
// block types are skipped; a chat pane has nowhere to put them yet).
// At most `cap` bytes: a tool's output is capped, a message is not.
Str add_content(Arena& arena, const js::Value& content, size_t cap = Arena::kMaxText) {
  if (content.is_string()) return arena.add_json(content, cap);
  uint32_t off = arena.open();
  if (content.is_array()) {
    bool first = true;
    js::scan_array(content.raw, [&](const js::Value& b) {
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

// Preferred argument to show for a tool call, in priority order. "input" leads
// because omp's edit tool carries its whole edit script there; "code" is omp's
// eval. Failing those, omp's "i" — the intent every one of its calls states
// ("Awaiting worker reports") — says more than whichever string comes first.
Str tool_arg_summary(Arena& arena, const js::Value& args) {
  if (!args.is_object()) return {};
  static constexpr std::string_view kByName[] = {"command", "input",       "path",
                                                 "pattern", "query",       "description",
                                                 "prompt",  "url",         "code",
                                                 "i"};
  js::Value best{};
  int best_rank = 99;
  js::Value fallback{};

  js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
    if (!v.is_string()) return true;
    for (int i = 0; i < int(std::size(kByName)); i++) {
      if (k == kByName[i]) {
        if (i < best_rank) { best_rank = i; best = v; }
        return best_rank != 0;
      }
    }
    if (fallback.type == js::Type::Null) fallback = v;
    return true;
  });
  const js::Value& pick = best_rank < 99 ? best : fallback;
  return pick.is_string() ? arena.add_json(pick) : Str{};
}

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

// Builds the expanded payload for edit-shaped tools. write's argument is a
// plain path+content pair, shown as a "+" diff like any other new file.
// omp's edit argument is an edit script between apply_patch's markers — once
// apply_patch itself, now omp's own language of "[path#hash]" headers and
// SWAP/INS/DEL/CUT commands — and is shown narrowed to those markers. What it
// did, as a diff, comes with the result; see edit_diff().
Str build_detail(Arena& arena, std::string_view name, const js::Value& args, Str summary) {
  if (name == "write") {
    if (!args.is_object()) return {};
    js::Value content{};
    js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
      if (k != "content") return true;
      content = v;
      return false;
    });
    if (!content.is_string()) return {};
    thread_local std::string scratch;
    scratch.clear();
    js::unescape_append(content.body(), scratch);
    uint32_t off = arena.open();
    put_prefixed(arena, scratch, '+', 400);
    return arena.close(off);
  }
  if (name == "edit") {
    std::string_view s = arena.view(summary);
    size_t begin = s.find("*** Begin Patch");
    if (begin == std::string_view::npos) return {};
    size_t end = s.find("*** End Patch", begin);
    end = end == std::string_view::npos ? s.size() : end + 13;
    return Str{uint32_t(summary.off + begin), uint32_t(end - begin)};
  }
  return {};
}

// mico's plot tool, as the extension gives it to pi ("mico_plot") and as omp
// calls an extension's tool: through its write tool, at "xd://mico_plot", the
// arguments as the content. `out` gets the arguments' JSON.
bool plot_args(std::string_view name, const js::Value& args, std::string& out) {
  if (!args.is_object()) return false;
  if (is_mico_plot(name)) {
    out = std::string(args.raw);
    return true;
  }
  if (name != "write") return false;
  std::string_view path;
  js::Value content{};
  js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "path") path = v.body();
    else if (k == "content") content = v;
    return true;
  });
  if (path != "xd://mico_plot" || !content.is_string()) return false;
  js::unescape_append(content.body(), out);
  return true;
}

// omp's ask since 18.x: one HTML form ({"html": "<form>…"}) rather than a
// questions array, read into the questions a card shows (omp_form_questions).
bool form_question(Event& e, Arena& arena, const js::Value& args) {
  if (arena.view(e.name) != "ask" || !args.is_object()) return false;
  js::Value html{};
  js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "html") html = v;
    return true;
  });
  if (!html.is_string()) return false;
  std::string form, questions, first;
  js::unescape_append(html.body(), form);
  if (!omp_form_questions(form, questions, first)) return false;
  e.kind = EventKind::Question;
  e.text = arena.add(first);
  e.detail = arena.add(questions);
  return true;
}

// omp's edit result carries what the edit did as a numbered diff
// (details.diff: " 17|kept", "+18|added", "-19|removed"): the result shows it
// in place of its one-line acknowledgement.
Str edit_diff(Arena& arena, const js::Value& message) {
  std::string_view tool;
  js::Value details{};
  js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "toolName") tool = v.body();
    else if (k == "details") details = v;
    return true;
  });
  if (tool != "edit" || !details.is_object()) return {};
  js::Value diff{};
  js::scan_object(details.raw, [&](std::string_view k, const js::Value& v) {
    if (k != "diff") return true;
    diff = v;
    return false;
  });
  return diff.is_string() ? arena.add_json(diff) : Str{};
}

// The value of attribute `name` in an XML-ish tag's text (`from="parent"`).
std::string_view attr_of(std::string_view tag, std::string_view name) {
  for (size_t at = tag.find(name); at != std::string_view::npos; at = tag.find(name, at + 1)) {
    if (at > 0 && tag[at - 1] != ' ') continue;
    const size_t eq = at + name.size();
    if (tag.compare(eq, 2, "=\"") != 0) continue;
    const size_t end = tag.find('"', eq + 2);
    if (end == std::string_view::npos) return {};
    return tag.substr(eq + 2, end - eq - 2);
  }
  return {};
}

// Each <tag …>body</tag> in `text`, with the opening tag's text and the body,
// trimmed of blank lines.
void for_each_element(std::string_view text, std::string_view tag,
                      const std::function<void(std::string_view open, std::string_view body)>& fn) {
  const std::string open = "<" + std::string(tag), close = "</" + std::string(tag) + ">";
  for (size_t at = text.find(open); at != std::string_view::npos; at = text.find(open, at + 1)) {
    const size_t gt = text.find('>', at);
    if (gt == std::string_view::npos) return;
    const size_t end = text.find(close, gt);
    if (end == std::string_view::npos) return;
    std::string_view body = text.substr(gt + 1, end - gt - 1);
    while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) body.remove_prefix(1);
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.remove_suffix(1);
    fn(text.substr(at, gt - at), body);
    at = end;
  }
}

// What a subagent's session said to it while it worked, as omp hands the
// message over: a user turn attributed to an agent, "[Wait interrupted by
// message]" and then <irc from="parent" agent="Main">…</irc>. One message
// for each, or nothing when the turn holds none.
bool irc_turn(Arena& arena, std::string_view text, std::vector<Event>& out) {
  bool any = false;
  for_each_element(text, "irc", [&](std::string_view open, std::string_view body) {
    if (body.empty()) return;
    std::string_view from = attr_of(open, "agent");
    if (from.empty()) from = attr_of(open, "from");
    Event e;
    e.kind = EventKind::Peer;
    if (!from.empty()) e.name = arena.add(from);
    e.text = arena.add(body);
    out.push_back(e);
    any = true;
  });
  return any;
}

// "15s", "2m 05s", "1h 02m": how long a job took.
std::string job_duration(int64_t s) {
  char buf[32];
  if (s >= 3600) snprintf(buf, sizeof buf, "%dh %02dm", int(s / 3600), int(s / 60 % 60));
  else if (s >= 60) snprintf(buf, sizeof buf, "%dm %02ds", int(s / 60), int(s % 60));
  else snprintf(buf, sizeof buf, "%ds", int(s));
  return buf;
}

std::string unescaped(const js::Value& v) {
  std::string out;
  if (v.is_string()) js::unescape_append(v.body(), out);
  return out;
}

// Each object of the array `key` holds in `obj`.
void for_each_in(const js::Value& obj, std::string_view key, const std::function<void(const js::Value&)>& fn) {
  if (!obj.is_object()) return;
  js::scan_object(obj.raw, [&](std::string_view k, const js::Value& v) {
    if (k != key || !v.is_array()) return true;
    js::scan_array(v.raw, [&](const js::Value& item) {
      if (item.is_object()) fn(item);
      return true;
    });
    return false;
  });
}

// One line for each background job an async-result's details list: its id,
// how it ended, what it was for and how long it took. omp puts the job's
// command in its own sentence, so a command that says "failed" made a job
// that completed read as failed; the details say how it ended. False when
// they list none but those in `told`, the subagents whose reports were shown.
bool job_lines(Arena& arena, const js::Value& details, const std::vector<std::string>& told, std::vector<Event>& out) {
  bool any = false;
  for_each_in(details, "jobs", [&](const js::Value& job) {
    std::string id, status, what, label;
    int64_t ms = -1, exit_code = 0;
    js::scan_object(job.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "jobId") id = unescaped(v);
      else if (k == "status") status = unescaped(v);
      else if (k == "intent") what = unescaped(v);
      else if (k == "label") label = unescaped(v);
      else if (k == "durationMs" && v.type == js::Type::Number) ms = std::strtoll(std::string(v.raw).c_str(), nullptr, 10);
      else if (k == "exitCode" && v.type == js::Type::Number) exit_code = std::strtoll(std::string(v.raw).c_str(), nullptr, 10);
      return true;
    });
    if (id.empty() || std::find(told.begin(), told.end(), id) != told.end()) return;
    if (what.empty()) what = label;
    Event e;
    e.kind = EventKind::TaskStatus;
    e.ok = status.empty() || status == "completed";
    std::string line = "Background job " + id + " " + (status.empty() ? std::string("finished") : status);
    if (!what.empty() && what != id) line += ": " + what;
    if (exit_code != 0) line += " (exit " + std::to_string(exit_code) + ")";
    if (ms >= 1000) line += " \xC2\xB7 " + job_duration(ms / 1000);
    e.text = arena.add(line);
    out.push_back(e);
    any = true;
  });
  return any;
}

// What a watched background job's output matched while it ran
// (async-notify): the job, the pattern, and the lines.
bool watch_reports(Arena& arena, const js::Value& details, std::vector<Event>& out) {
  bool any = false;
  for_each_in(details, "reports", [&](const js::Value& report) {
    std::string id, pattern, lines;
    int64_t omitted = 0;
    bool stopped = false;
    js::scan_object(report.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "id") id = unescaped(v);
      else if (k == "pattern") pattern = unescaped(v);
      else if (k == "stopped") stopped = v.is_true();
      else if (k == "omitted" && v.type == js::Type::Number) omitted = std::strtoll(std::string(v.raw).c_str(), nullptr, 10);
      else if (k == "lines" && v.is_array())
        js::scan_array(v.raw, [&](const js::Value& l) {
          if (!l.is_string()) return true;
          if (!lines.empty()) lines += "\n";
          js::unescape_append(l.body(), lines);
          return lines.size() < Arena::kMaxText;
        });
      return true;
    });
    if (id.empty()) return;
    if (omitted > 0) lines += "\n\xE2\x80\xA6 " + std::to_string(omitted) + " more";
    Event e;
    e.kind = EventKind::Peer;
    e.name = arena.add("Background job " + id + (pattern.empty() ? std::string() : " matched /" + pattern + "/") +
                       (stopped ? " \xC2\xB7 stopped" : ""));
    e.text = arena.add(lines.empty() ? std::string("(no lines)") : lines);
    out.push_back(e);
    any = true;
  });
  return any;
}

// What a displayed omp custom_message shows, or false when it is not one mico
// shows: background jobs finishing (async-result), a watched job's output
// matching (async-notify), and other agents' messages (irc:incoming). A guest's prompt (collab-prompt, attributed to
// the user) is a user turn. A subagent finishing is a message from it: its
// name, how it ended and how long it took, then what it reported.
bool custom_message(Arena& arena, std::string_view raw, std::vector<Event>& out) {
  Event e;
  std::string_view kind, attribution;
  bool display = false;
  js::Value content{}, details{};
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "customType") kind = v.body();
    else if (k == "display") display = v.is_true();
    else if (k == "attribution") attribution = v.body();
    else if (k == "content") content = v;
    else if (k == "details") details = v;
    return true;
  });
  if (!display) return false;
  if (kind == "launch-completion") {
    e.text = add_content(arena, content);
    if (e.text.empty()) return false;
    e.kind = EventKind::Peer;
    e.name = arena.add("Background process completion");
    out.push_back(e);
    return true;
  }
  // Post-edit diagnostics arrive independently of the edit's tool result.
  // Keep the complete report visible, including when the turn's steps fold.
  if (kind == "lsp-late-diagnostic" || kind == "lsp-post-edit" || kind == "lsp-post-edit-diagnostics") {
    e.text = add_content(arena, content);
    if (e.text.empty()) return false;
    e.kind = EventKind::Peer;
    e.name = arena.add("LSP diagnostics");
    out.push_back(e);
    return true;
  }
  if (attribution == "user") {
    e.text = add_content(arena, content, Arena::kWhole);
    if (e.text.empty()) return false;
    e.kind = EventKind::User;
    out.push_back(e);
    return true;
  }
  if (kind == "async-notify") return watch_reports(arena, details, out);
  thread_local std::string text;
  text.clear();
  if (kind == "async-result") {
    if (!content.is_string()) return false;
    js::unescape_append(content.body(), text);
    bool reported = false;
    std::vector<std::string> told;
    for_each_element(text, "task-result", [&](std::string_view open, std::string_view body) {
      const std::string_view id = attr_of(open, "id"), status = attr_of(open, "status"),
                             took = attr_of(open, "duration");
      if (id.empty()) return;
      std::string_view output;
      for_each_element(body, "output", [&](std::string_view, std::string_view o) { output = o; });
      Event r;
      r.kind = EventKind::Peer;
      std::string who(id);
      if (!status.empty()) who += " \xC2\xB7 " + std::string(status);
      if (!took.empty()) who += " \xC2\xB7 " + std::string(took);
      r.name = arena.add(who);
      r.text = arena.add(output.empty() ? body : output);
      r.ok = status.empty() || status == "completed";
      out.push_back(r);
      told.emplace_back(id);
      reported = true;
    });
    if (job_lines(arena, details, told, out) || reported) return true;
    // "<system-notice>\nBackground job X has completed. Resume your work …":
    // the sentence before the instructions.
    size_t at = text.find("<system-notice>");
    at = at == std::string::npos ? 0 : at + 15;
    while (at < text.size() && text[at] == '\n') at++;
    size_t end = text.find('\n', at);
    std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
    if (const size_t cut = line.find(" Resume your work"); cut != std::string::npos) line.resize(cut);
    if (line.empty()) return false;
    // How it ended is said after the job's command, "(…) has failed.": the
    // command may say anything.
    const size_t paren = line.rfind(')');
    const std::string_view ending = std::string_view(line).substr(paren == std::string::npos ? 0 : paren + 1);
    e.ok = ending.find("failed") == std::string_view::npos && ending.find("cancelled") == std::string_view::npos;
    e.text = arena.add(line);
  } else if (kind == "irc:incoming") {
    // details carries the sender and the message, without the envelope.
    if (!details.is_object()) return false;
    std::string from;
    js::scan_object(details.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "from") js::unescape_append(v.body(), from);
      else if (k == "message") js::unescape_append(v.body(), text);
      return true;
    });
    if (text.empty()) return false;
    e.kind = EventKind::Peer;
    if (!from.empty()) e.name = arena.add(from);
    e.text = arena.add(text);
    out.push_back(e);
    return true;
  } else {
    return false;
  }
  e.kind = EventKind::TaskStatus;
  out.push_back(e);
  return true;
}

// omp's task list, as the details of its todo tool's result give it and as
// its record of the user's own edit does: {"phases": [{"name": "Tasks",
// "tasks": [{"content": "…", "status": "in_progress"}]}]}. False without a
// task.
bool read_phases(const js::Value& holder, TodoList& out) {
  out.clear();
  for_each_in(holder, "phases", [&](const js::Value& phase) {
    TodoPhase p;
    js::scan_object(phase.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "name") p.name = unescaped(v);
      else if (k == "tasks" && v.is_array())
        js::scan_array(v.raw, [&](const js::Value& task) {
          if (!task.is_object()) return true;
          TodoTask t;
          js::scan_object(task.raw, [&](std::string_view tk, const js::Value& tv) {
            if (tk == "content") t.text = unescaped(tv);
            else if (tk == "status") t.status = todo_status(tv.body());
            return true;
          });
          if (!t.text.empty()) p.tasks.push_back(std::move(t));
          return true;
        });
      return true;
    });
    if (!p.tasks.empty()) out.phases.push_back(std::move(p));
  });
  return !out.empty();
}

// The list a todo call's result leaves: every op answers with the whole of
// it. A failed call changed nothing, and says so in words alone.
bool todo_result(const js::Value& message, TodoList& out) {
  std::string_view role, tool;
  js::Value details{};
  bool is_error = false;
  js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "role") role = v.body();
    else if (k == "toolName") tool = v.body();
    else if (k == "details") details = v;
    else if (k == "isError") is_error = v.is_true();
    return true;
  });
  return role == "toolResult" && tool == "todo" && !is_error && read_phases(details, out);
}

// The list as the user left it, editing it in omp's own panel: a custom
// record, {"customType": "user_todo_edit", "data": {"phases": […]}}.
bool user_todo_edit(std::string_view raw, TodoList& out) {
  std::string_view custom;
  js::Value data{};
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "customType") custom = v.body();
    else if (k == "data") data = v;
    return true;
  });
  return custom == "user_todo_edit" && read_phases(data, out);
}

// A write to "agent://<name>" is omp's way of messaging another agent: shown
// as who it goes to and what it says, not as a path.
Str agent_write_summary(Arena& arena, std::string_view name, const js::Value& args) {
  if (name != "write" || !args.is_object()) return {};
  std::string_view path;
  js::Value content{};
  js::scan_object(args.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "path") path = v.body();
    else if (k == "content") content = v;
    return true;
  });
  if (!path.starts_with("agent://")) return {};
  const uint32_t at = arena.open();
  arena.put("\xE2\x86\x92 ");  // →
  arena.put(path.substr(8) == "all" ? std::string_view("all agents") : path.substr(8));
  if (content.is_string()) {
    arena.put(": ");
    arena.put_json(content, 400);
  }
  return arena.close(at);
}

}  // namespace

void PiFamilyAdapter::seed_state(SessionState& st) const {
  st.declare("model", "model");
  st.declare("provider", "provider");
  st.declare("effort", "thinking");
}

void PiFamilyAdapter::observe(std::string_view raw, SessionState& st) const {
  std::string_view type;
  js::Value message{};
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "type") {
      type = v.body();
      return type == "model_change" || type == "thinking_level_change" || type == "message" ||
             type == "mode_change" || type == "service_tier_change";
    }
    if (type == "model_change") {
      if (k == "modelId") st.set("model", "model", v.body());
      else if (k == "provider") st.set("provider", "provider", v.body());
      return true;
    }
    if (type == "thinking_level_change") {
      if (k == "thinkingLevel") st.set("effort", "thinking", v.body());
      return true;
    }
    // omp's modes (plan, vibe, goal) and its service tier
    // ({"openai":"priority"}), each back to "none"/null when left.
    if (type == "mode_change") {
      if (k == "mode") st.set("mode", "mode", v.body() == "none" ? "default" : v.body());
      return true;
    }
    if (type == "service_tier_change") {
      if (k != "serviceTier") return true;
      std::string_view tier = "default";
      if (v.is_object())
        js::scan_object(v.raw, [&](std::string_view, const js::Value& t) {
          if (t.is_string()) tier = t.body();
          return !t.is_string();
        });
      st.set("tier", "tier", tier);
      return true;
    }
    if (k == "message") { message = v; return false; }
    return true;
  });
  // A message record also carries the model/provider it was actually
  // answered with — useful the moment a session is opened, before any
  // model_change event has had a chance to fire.
  if (type == "message" && message.is_object()) {
    js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "role") return v.body() == "assistant";
      if (k == "model") st.set("model", "model", v.body());
      else if (k == "provider") st.set("provider", "provider", v.body());
      return true;
    });
  }
}

void PiFamilyAdapter::parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const {
  // "type" leads every record, so the hundreds of omp "custom" telemetry
  // lines that dwarf the conversation in a session are rejected after one
  // member; the rest are model_change/thinking_level_change/title records,
  // already handled by observe(), and records omp keeps out of its own chat:
  // model_usage (what a side request — a title, a memory pass, a discarded
  // turn — cost; see read_usage) and ttsr_injection (the rules it injected).
  std::string_view type;
  js::Value message{};
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k == "type") {
      type = v.body();
      return type == "message";
    }
    if (k == "message") { message = v; return false; }
    return true;
  });
  // omp's reset drops the context the way a compaction does, summary-less.
  if (type == "compaction" || type == "reset_boundary") {
    Event e;
    e.kind = EventKind::Notice;
    e.text = arena.add(type == "compaction" ? "Conversation compacted" : "Context reset");
    out.push_back(e);
    return;
  }
  // omp writes a custom message as a record of its own or, since 19, as a
  // message with role "custom": the same fields either way.
  const auto custom = [&](std::string_view obj) {
    if (custom_message(arena, obj, out)) {
      js::scan_object(obj, [&](std::string_view k, const js::Value& v) {
        if (k == "content") warn_content(arena, out, id(), v);
        return true;
      });
      return;
    }
    bool display = false;
    std::string_view kind;
    js::scan_object(obj, [&](std::string_view k, const js::Value& v) {
      if (k == "display") display = v.is_true();
      else if (k == "customType") kind = v.body();
      return true;
    });
    if (display) translation_warning(arena, out, id(), "custom message " + std::string(kind), raw);
  };
  if (type == "custom_message") {
    custom(raw);
    return;
  }
  if (type == "custom") {
    // Its own bookkeeping, but for the task list as the user edited it.
    if (TodoList list; raw.find("user_todo_edit") != std::string_view::npos && user_todo_edit(raw, list))
      out.push_back(make_todo_event(arena, list, 0));
    return;
  }
  if (type != "message") {
    if (type != "session" && type != "session_init" && type != "title" && type != "title_change" &&
        type != "session_info" && type != "model_change" && type != "thinking_level_change" && type != "custom" &&
        type != "credential_pin" && type != "branch_summary" && type != "mode_change" && type != "service_tier_change" &&
        type != "label" && type != "leaf" && type != "model_usage" && type != "ttsr_injection")
      translation_warning(arena, out, id(), "record " + std::string(type), raw);
    return;
  }
  if (!message.is_object()) {
    translation_warning(arena, out, id(), "message record", raw);
    return;
  }

  std::string_view role, stop_reason, attribution;
  js::Value content{}, error{};
  js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
    if (k == "role") role = v.body();
    else if (k == "stopReason") stop_reason = v.body();
    else if (k == "content") content = v;
    else if (k == "attribution") attribution = v.body();
    else if (k == "errorMessage") error = v;
    return true;
  });

  if (role == "custom") {
    custom(message.raw);
    return;
  }

  if (role == "fileMention") {
    js::Value files{};
    js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "files") files = v;
      return true;
    });
    if (!files.is_array()) {
      translation_warning(arena, out, id(), "file mention", message.raw);
      return;
    }
    js::scan_array(files.raw, [&](const js::Value& file) {
      js::Value path{}, body{}, skipped{}, image{};
      if (file.is_object()) js::scan_object(file.raw, [&](std::string_view k, const js::Value& v) {
        if (k == "path") path = v;
        else if (k == "content") body = v;
        else if (k == "skippedReason") skipped = v;
        else if (k == "image") image = v;
        return true;
      });
      if (!path.is_string()) {
        translation_warning(arena, out, id(), "file mention item", file.raw);
        return true;
      }
      Event e;
      e.kind = EventKind::Notice;
      const uint32_t at = arena.open();
      arena.put("Attached file: ");
      arena.put_json(path);
      if (skipped.is_string()) {
        arena.put(" (skipped: ");
        arena.put_json(skipped);
        arena.put(")");
      } else if (image.is_object()) arena.put(" (image)");
      e.text = arena.close(at);
      if (body.is_string()) e.detail = arena.add_json(body);
      out.push_back(e);
      return true;
    });
    return;
  }

  if (role == "user") {
    if (content.type == js::Type::Null) return;
    warn_content(arena, out, id(), content);
    Event e;
    e.text = add_content(arena, content, Arena::kWhole);
    if (e.text.empty()) return;
    // Another agent's message, handed to this one as a turn.
    if (attribution == "agent") {
      const std::string text(arena.view(e.text));
      if (irc_turn(arena, text, out)) return;
    }
    e.kind = EventKind::User;
    e.text = unwrap_pasted_content(arena, e.text);
    out.push_back(e);
    return;
  }

  if (role == "toolResult") {
    std::string_view call_id;
    js::Value result{};
    bool is_error = false;
    js::scan_object(message.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "toolCallId") call_id = v.body();
      else if (k == "content") result = v;
      else if (k == "isError") is_error = v.is_true();
      return true;
    });
    Event e;
    e.kind = EventKind::ToolResult;
    e.tool_id = hash_id(call_id);
    e.ok = !is_error;
    if (result.type != js::Type::Null) e.text = add_content(arena, result);
    warn_content(arena, out, id(), result);
    if (e.ok) e.detail = edit_diff(arena, message);
    out.push_back(e);
    // A todo call's result is the list it left, drawn as one.
    if (TodoList list; todo_result(message, list)) out.push_back(make_todo_event(arena, list, e.tool_id));
    return;
  }

  if (role != "assistant") {
    translation_warning(arena, out, id(), "message role " + std::string(role), message.raw);
    return;
  }
  if (content.is_string()) {
    Event e;
    e.kind = EventKind::Assistant;
    e.text = arena.add_json(content, Arena::kWhole);
    if (!e.text.empty()) out.push_back(e);
  } else if (!content.is_array()) {
    translation_warning(arena, out, id(), "assistant content", message.raw);
  }

  js::scan_array(content.raw, [&](const js::Value& item) {
    if (!item.is_object()) { translation_warning(arena, out, id(), "assistant content block", item.raw); return true; }
    std::string_view itype;
    js::Value text{}, thinking{}, name{}, id{}, args{};
    js::scan_object(item.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "type") itype = v.body();
      else if (k == "text") text = v;
      else if (k == "thinking") thinking = v;
      else if (k == "name") name = v;
      else if (k == "id") id = v;
      else if (k == "arguments") args = v;
      return true;
    });

    Event e;
    if (itype == "text") {
      if (!text.is_string()) { translation_warning(arena, out, this->id(), "text block", item.raw); return true; }
      e.text = arena.add_json(text, Arena::kWhole);
      if (e.text.empty()) return true;
      e.kind = EventKind::Assistant;
    } else if (itype == "thinking") {
      if (!thinking.is_string()) { translation_warning(arena, out, this->id(), "thinking block", item.raw); return true; }
      e.text = arena.add_json(thinking, Arena::kWhole);
      if (e.text.empty()) return true;
      e.kind = EventKind::Thinking;
    } else if (itype == "toolCall") {
      e.kind = EventKind::ToolCall;
      e.name = name.is_string() ? arena.add_json(name) : arena.add("?");
      e.tool_id = hash_id(id.body());
      if (std::string chart; plot_args(arena.view(e.name), args, chart)) {
        make_chart_event(e, arena, chart);
      } else if (form_question(e, arena, args)) {
      } else if (!(is_question_tool(arena.view(e.name)) && build_question(e, arena, args))) {
        e.summary = agent_write_summary(arena, arena.view(e.name), args);
        if (e.summary.empty()) {
          e.summary = tool_arg_summary(arena, args);
          e.detail = build_detail(arena, arena.view(e.name), args, e.summary);
        }
        // An edit script's first line is a marker; the files it edits say more.
        if (arena.view(e.name) == "edit" && !e.detail.empty())
          if (const std::string paths = edit_script_paths(arena.view(e.detail)); !paths.empty())
            e.summary = arena.add(paths);
      }
    } else {
      if (itype != "redacted_thinking" && itype != "redactedThinking")
        warn_content(arena, out, this->id(), js::Value{"[" + std::string(item.raw) + "]", js::Type::Array});
      return true;
    }
    out.push_back(e);
    return true;
  });
  // What the turn ended on, as omp's chat shows it: "Error: 403 …".
  if (stop_reason == "error" && error.is_string() && !error.body().empty()) {
    Event e;
    e.kind = EventKind::Notice;
    const uint32_t at = arena.open();
    arena.put("Error: ");
    arena.put_json(error, 2000);
    e.text = arena.close(at);
    out.push_back(e);
  }
  if (stop_reason == "stop" || stop_reason == "error" || stop_reason == "aborted") {
    Event end;
    end.kind = EventKind::TurnEnd;
    end.ok = stop_reason == "stop";
    out.push_back(end);
  }
}

}  // namespace mico
