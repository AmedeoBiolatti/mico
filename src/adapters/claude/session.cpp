#include "adapters/claude/claude.h"

#include <algorithm>

#include "adapters/cmdline.h"
#include "adapters/screen.h"
#include "base/fs.h"
#include "base/json.h"
#include "base/uuid.h"

namespace mico {

std::string claude_home() {
  const char* dir = getenv("CLAUDE_CONFIG_DIR");
  return dir && *dir ? std::string(dir) : fs::home() + "/.claude";
}

std::string claude_state_file() {
  const char* dir = getenv("CLAUDE_CONFIG_DIR");
  return dir && *dir ? std::string(dir) + "/.claude.json" : fs::home() + "/.claude.json";
}

void ClaudeAdapter::prepare(Launch& l, const LaunchExtras& x) const {
  std::vector<std::string>& argv = l.argv;
  if (argv.empty()) {
    // Pre-assigning the id makes correlation exact: no races, no guessing
    // which of several concurrently-started sessions is ours.
    if (l.session_id.empty()) l.session_id = make_uuid_v4();
    argv = {"claude", "--session-id", l.session_id};
  }
  if (l.session_id.empty()) cmdline::adopt_session_id(argv, l.session_id);

  // The rest is claude's own flags, and any other program would choke on them.
  if (cmdline::program(argv) != "claude") return;

  // Claude keeps an AskUserQuestion call in memory while its dialog is up and
  // writes it only with the answer, so the chat saw nothing and the agent
  // looked stopped. It does flush the transcript before running a hook (hooks
  // are handed transcript_path), so a do-nothing PreToolUse hook on that
  // tool and ExitPlanMode lands the question or plan before the dialog opens.
  // For a call waiting on permission the PermissionRequest hook fires
  // only when the dialog is about to show, so the chat can show the command
  // or edit being approved, not an agent that seems to have stopped. Flag
  // settings merge with the user's own and are never written to ~/.claude.
  // A command line that already brings --settings is left alone: claude reads
  // only one.
  //
  // The status line is mico too, when it reads claude's usage limits: claude
  // hands its status line command the limits it reads off the API's replies
  // (see limits.cpp), and that command runs the user's own status line, if
  // they set one, on the same input.
  if (!cmdline::has_flag(argv, "--settings")) {
    std::string settings = R"({"hooks":{"PreToolUse":[{"matcher":"AskUserQuestion",)"
                           R"("hooks":[{"type":"command","command":"true"}]},{"matcher":"ExitPlanMode",)"
                           R"("hooks":[{"type":"command","command":"true"}]}],)"
                           R"("PermissionRequest":[{"matcher":"",)"
                           R"("hooks":[{"type":"command","command":"true"}]}]})";
    if (!x.status_exe.empty()) {
      // Run by a shell: the path single-quoted, any quote in it closed and
      // reopened around an escaped one.
      std::string sh = "'";
      for (char c : x.status_exe) sh += c == '\'' ? std::string("'\\''") : std::string(1, c);
      sh += "' --claude-status";
      settings += R"(,"statusLine":{"type":"command","command":)" + cmdline::json_string(sh) + "}";
    }
    settings += "}";
    argv.push_back("--settings");
    argv.push_back(std::move(settings));
  }

  // mico's own tools, handed over on the command line, never written into
  // claude's config. plot is allowed without a prompt, since drawing a chart
  // changes nothing.
  if (!x.mcp_exe.empty()) {
    argv.push_back("--mcp-config={\"mcpServers\":{\"mico\":{\"type\":\"stdio\",\"command\":" +
                   cmdline::json_string(x.mcp_exe) + ",\"args\":[\"--mcp\"]}}}");
    argv.push_back("--allowedTools=mcp__mico__plot");
  }

  // Appended: claude's own system prompt stays.
  if (!x.hints.empty() && !cmdline::mentions(argv, "system-prompt")) {
    argv.push_back("--append-system-prompt");
    argv.push_back(x.hints + x.mcp_hint);
  }
}

bool ClaudeAdapter::continue_session(Launch& l, std::string_view id, bool fork, std::string*) const {
  l.argv = {"claude", "--resume", std::string(id)};
  if (fork) {
    // Verified: claude honours --session-id alongside --fork-session, so the
    // branch is correlated exactly from the moment it is created.
    l.session_id = make_uuid_v4();
    l.argv.push_back("--fork-session");
    l.argv.push_back("--session-id");
    l.argv.push_back(l.session_id);
  } else {
    l.session_id = id;  // resuming keeps the original transcript
  }
  return true;
}

// The transcript is exactly <uuid>.jsonl, so search for that name and accept
// no substitutes.
bool ClaudeAdapter::find_transcript(const TranscriptQuery& q, FoundTranscript& out) const {
  const std::string root = claude_home() + "/projects";
  fs::list_dir(root, true, [&](const std::string& slug) {
    if (!out.path.empty()) return;
    std::string cand = root + "/" + slug + "/" + q.session_id + ".jsonl";
    if (fs::exists(cand) && !q.claimed(cand)) out.path = cand;
  });
  out.session_id = q.session_id;
  return !out.path.empty();
}

// /clear (and /resume from inside a session) moves claude on to another
// transcript and writes nothing more to the old one, which holds no pointer to
// the new. Claude keeps the session each process is on in sessions/<pid>.json,
// rewritten on every switch: the pane follows that. A file older than this
// launch is a dead process's that had the same pid.
bool ClaudeAdapter::find_replacement_transcript(const TranscriptQuery& q, FoundTranscript& out) const {
  if (q.pid <= 0) return false;
  std::string buf;
  const std::string_view rec =
      fs::read_prefix(claude_home() + "/sessions/" + std::to_string(q.pid) + ".json", 16384, buf);
  std::string id;
  int64_t pid = -1, started_ms = 0;
  js::scan_object(rec, [&](std::string_view key, const js::Value& v) {
    if (key == "pid") pid = strtoll(std::string(v.raw).c_str(), nullptr, 10);
    else if (key == "startedAt") started_ms = strtoll(std::string(v.raw).c_str(), nullptr, 10);
    else if (key == "sessionId" && v.is_string() && v.literal()) id = v.body();
    return true;
  });
  if (pid != q.pid || id.empty() || id == q.session_id) return false;
  if (q.started_at > 0 && started_ms / 1000 + 5 < q.started_at) return false;
  for (char c : id)
    if (!isalnum(static_cast<unsigned char>(c)) && c != '-') return false;
  TranscriptQuery next = q;
  next.session_id = id;
  return find_transcript(next, out);
}

// {"type":"continued-in",...,"continuedInSessionId":"<id>"}: claude went on in
// another file, and wrote nothing more to this one.
std::string ClaudeAdapter::continued_in(std::string_view line) const {
  if (line.size() > 400 || !line.starts_with("{\"type\":\"continued-in\"")) return {};
  constexpr std::string_view key = "\"continuedInSessionId\":\"";
  const size_t at = line.find(key);
  if (at == std::string_view::npos) return {};
  const std::string_view rest = line.substr(at + key.size());
  const size_t end = rest.find('"');
  if (end == std::string_view::npos) return {};
  const std::string_view id = rest.substr(0, end);
  for (char c : id)
    if (!isalnum(static_cast<unsigned char>(c)) && c != '-') return {};
  return std::string(id);
}

bool ClaudeAdapter::busy(const Liveness& l) const {
  // Claude redraws its prompt, notices and timers even while idle. Output
  // recency is not evidence of work; follow its live spinner instead. This
  // also keeps a quiet model request active until Claude clears the footer.
  return screen_shows_claude_activity(l.vt);
}

// Claude's first-run "do you trust this folder" dialog, answered so it does
// not time out and kill the session while nobody is looking at it.
//
// The dialog's cursor starts on "No, exit": Enter there quits claude. And a
// key sent before the dialog listens is dropped, so a scripted "down, enter"
// can land as a bare Enter. So one step at a time, each judged from the
// screen: an arrow while the cursor is elsewhere, and Enter only once the
// screen shows it on "Yes".
// Its input box: a ❯ row directly under a rule, in the screen's last rows,
// whichever renderer drew it. What is typed while claude loads lands in the
// box once it shows, but an Enter typed then is lost: the message stays in
// the box, and the next one is written after it.
static int claude_box(const Vt& vt) {
  const int top = std::max(0, vt.total_rows() - vt.height());
  int bottom = vt.total_rows() - 1;
  while (bottom > top && row_is_blank(vt.row(bottom))) bottom--;
  for (int y = bottom; y > std::max(top, bottom - 12); y--)
    if (row_lead(vt.row(y)) == 0x276F && row_is_chrome(vt.row(y - 1))) return y;
  return -1;
}

bool ClaudeAdapter::input_ready(const Vt& vt) const {
  return claude_box(vt) >= 0 && !startup_prompt(vt);
}

bool ClaudeAdapter::command_input(const Vt& vt, std::string_view expected) const {
  const int y = claude_box(vt);
  if (y < 0) return false;
  const std::string line = row_text(vt.row(y));
  const auto rest = trim_left(trim_left(line).substr(3));
  return rest == expected || (expected.empty() && rest.starts_with("Try \""));
}

std::string ClaudeAdapter::startup_answer(const Vt& vt, bool* confirms) const {
  if (!screen_is_trust_prompt(vt)) return {};
  const int moves = trust_prompt_moves(vt);
  if (moves == kNoTrustMove) return {};
  *confirms = moves == 0;
  return moves > 0 ? "\x1b[B" : moves < 0 ? "\x1b[A" : "\r";
}

}  // namespace mico
