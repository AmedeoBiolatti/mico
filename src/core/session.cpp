#include "adapters/adapters.h"
#include "adapters/screen.h"
#include "base/fs.h"
#include "base/log.h"
#include "base/path.h"
#include "base/progress.h"
#include "base/records.h"
#include "core/scope.h"
#include "core/session.h"
#include "core/store.h"
#include "vt/keys.h"

#include <dirent.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <set>
#include <map>
#include <cstdlib>
#include <functional>
#include "base/json.h"

namespace mico {

// Told to agents at launch so they can use what mico draws. Short on purpose:
// it is in every request the agent makes.
const char* const kAgentHints =
    "You are running inside mico, a terminal UI that renders your replies. It draws "
    "charts: to show one, write a fenced code block with the language `chart` holding JSON, "
    "e.g. {\"type\": \"line\", \"title\": \"loss\", \"x\": [0, 1, 2], \"series\": "
    "[{\"name\": \"train\", \"y\": [2.1, 1.4, 0.9]}], \"xlabel\": \"step\", \"ylabel\": \"loss\"}. "
    "Types: line, scatter, bar (bar takes \"labels\": [...] and values in \"series\"), hist (\"values\"), "
    "spark (one-line sparklines), heatmap (\"z\": rows, \"labels\", \"ylabels\"). Options: "
    "\"log_x\": true, \"log_y\": true, \"height\": rows, \"marker\": \"braille\"|\"line\"|\"block\" (leave it out unless asked), "
    "\"color\": a role on a series, or an array of them on the chart, one per bar or series. "
    "Several charts side by side: {\"subplots\": [chart, chart], \"columns\": n}. For data in a CSV (with a header) or JSONL file, give "
    "{\"type\": \"line\", \"file\": \"path\", \"x\": \"step\", \"y\": [\"loss\", \"val_loss\"]} "
    "instead of inline numbers: mico reads it itself and redraws when it changes, so it follows a "
    "running job; an \"x\" column of text names the bars or points. Use a chart when a trend or a comparison reads better as one; keep inline data "
    "to a few hundred points. A fenced block with the language `mermaid` (flowchart, stateDiagram, "
    "sequenceDiagram) is drawn as a diagram. Colour its nodes with `A[Text]:::role` or `class A,B role`, "
    "its arrows with `linkStyle 0,2 stroke:role` (numbered from 0 as written). Roles, in charts and diagrams: "
    "primary, secondary, tertiary, success, warning, danger, muted; the theme picks the colours. Use them "
    "only where colour means something.";

const char* const kMcpHint =
    " You also have mico's `plot` tool (MCP server \"mico\"): it takes the same fields and draws the "
    "chart in the chat; prefer it to writing the block.";

// The mico binary itself, which agents start as their MCP server.
const std::string& self_exe() {
  static const std::string path = [] {
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, size_t(n)) : std::string();
  }();
  return path;
}

bool mcp_tools_enabled() { return setting_on("mcp", false); }

// mico's tools for pi and omp, which load extensions rather than MCP servers.
// It asks `mico --mcp` for the plot tool as an MCP client would, and hands
// each call to it, so the description, the schema and the check of every
// chart stay in one place. Kept in mico's own state folder, never the agent's.
std::string tool_extension_source(const std::string& exe) {
  return R"js(// Written by mico: its plot tool, for pi and omp. Each call is checked by
// `mico --mcp`, as an MCP agent's is; the chat draws the chart from the call.
import { spawnSync } from "node:child_process";

const MICO = )js" + js::quote(exe) + R"js(;

function ask(method, params, cwd) {
  const req = JSON.stringify({ jsonrpc: "2.0", id: 1, method, params }) + "\n";
  const r = spawnSync(MICO, ["--mcp"], { input: req, cwd, encoding: "utf8", timeout: 15000 });
  const line = (r.stdout || "").split("\n").find((l) => l.trim());
  try {
    return line ? JSON.parse(line).result : undefined;
  } catch {
    return undefined;
  }
}

export default function (pi) {
  const tool = ask("tools/list", {})?.tools?.find((t) => t.name === "plot");
  if (!tool) return;
  pi.registerTool({
    name: "mico_plot",
    label: "Plot",
    description: tool.description,
    parameters: tool.inputSchema,
    async execute(toolCallId, params, signal, onUpdate, ctx) {
      const r = ask("tools/call", { name: "plot", arguments: params }, ctx?.cwd ?? process.cwd());
      const text = r?.content?.map((c) => c.text).join("\n") || "mico did not answer";
      if (!r || r.isError) throw new Error(text);
      return { content: [{ type: "text", text }], details: {} };
    },
  });
}
)js";
}

namespace {


// A numbered menu row's label, read the way an agent lays one out:
// "› 4. GPT-6-Luna (current)   Fast and affordable…" is "GPT-6-Luna", with
// its number. False for any other row.
bool menu_row(const std::string& text, int* number, std::string* label) {
  std::string_view t = text;
  for (bool trimmed = true; trimmed;) {
    trimmed = false;
    while (!t.empty() && t.front() == ' ') t.remove_prefix(1), trimmed = true;
    for (std::string_view cursor : {"\xE2\x80\xBA", "\xE2\x9D\xAF", "\xE2\x96\xB6", ">"})
      if (t.starts_with(cursor)) t.remove_prefix(cursor.size()), trimmed = true;
  }
  size_t i = 0;
  while (i < t.size() && i < 3 && t[i] >= '0' && t[i] <= '9') i++;
  if (i == 0 || i + 1 >= t.size() || t[i] != '.' || t[i + 1] != ' ') return false;
  *number = std::atoi(std::string(t.substr(0, i)).c_str());
  t.remove_prefix(i + 2);
  const size_t gap = t.find("  ");
  if (gap != std::string_view::npos) t = t.substr(0, gap);
  // "(current)", "(default)": what the agent marks, not part of the name.
  while (!t.empty() && t.back() == ')') {
    const size_t open = t.rfind(" (");
    if (open == std::string_view::npos) break;
    t = t.substr(0, open);
  }
  while (!t.empty() && t.back() == ' ') t.remove_suffix(1);
  *label = std::string(t);
  return true;
}

bool same_label(std::string_view row, std::string_view want) {
  if (row.size() < want.size()) return false;
  for (size_t i = 0; i < want.size(); i++)
    if (std::tolower(uint8_t(row[i])) != std::tolower(uint8_t(want[i]))) return false;
  // "More reasoning…" is "More reasoning"; "GPT-6" is not "GPT-6-Luna".
  const std::string_view rest = row.substr(want.size());
  return rest.empty() || rest == "\xE2\x80\xA6" || rest == "...";
}

}  // namespace

std::string pick_key(const Vt& vt, std::string_view step, bool* again, int first, int* scroll) {
  *again = false;
  const size_t bar = step.find('|');
  const std::string_view want = step.substr(0, bar);
  const std::string_view via = bar == std::string_view::npos ? std::string_view() : step.substr(bar + 1);
  const int total = vt.total_rows();
  int found = -1, opener = -1, cursor = -1, high = 0;
  bool above = false, below = false;
  for (int y = total - 1; y >= std::max(first, total - vt.height()); y--) {
    int n = 0;
    std::string label;
    const auto t = row_text(vt.row(y));
    if (!menu_row(t, &n, &label)) {
      above |= trim_left(t) == "↑";
      below |= trim_left(t) == "↓";
      continue;
    }
    if (trim_left(t).starts_with("›")) cursor = n;
    high = std::max(high, n);
    if (found < 0 && same_label(label, want)) found = n;
    else if (!via.empty() && opener < 0 && same_label(label, via)) opener = n;
  }
  if (found > 0 && found < 10) return std::to_string(found);
  if (opener > 0) {
    if (scroll && *scroll < 0) return {};  // the submenu hasn't mounted yet
    if (scroll) *scroll = -1;
    *again = true;
    return std::to_string(opener);
  }
  // Codex windows long lists. Look above the starting page first, then
  // below. Two digits would be two selections in two different menus.
  if (scroll && cursor > 0 && *scroll >= 0 && *scroll < 32) {
    if (found == cursor) return "\r";
    int delta = 0;
    if (found > 0) delta = found - cursor;
    else if (above && *scroll == 0) delta = 1 - cursor;
    else if (below) delta = high + 1 - cursor;
    if (delta && std::abs(delta) <= 64) {
      ++*scroll;
      *again = true;
      std::string keys;
      for (int i = 0; i < std::abs(delta); ++i) keys += delta < 0 ? "\x1b[A" : "\x1b[B";
      return keys;
    }
  }
  return {};
}

namespace {

// The extension's path, written when it is missing or names another mico.
std::string tool_extension() {
  const std::string& exe = self_exe();
  if (exe.empty()) return {};
  const std::string dir = state_dir(), path = dir + "/mico-tools.js";
  const std::string want = tool_extension_source(exe);
  std::string buf;
  if (fs::read_prefix(path, 1u << 16, buf) == want) return path;
  fs::make_dirs(dir);
  return write_file_atomic(path, want) ? path : std::string();
}

}  // namespace

void set_mcp_tools(bool on) { set_setting_on("mcp", on); }

bool plan_limits_enabled() { return setting_on("limits", true); }

void set_plan_limits(bool on) { set_setting_on("limits", on); }

bool agent_hints_enabled() { return setting_on("agent-hints", true); }

void set_agent_hints(bool on) { set_setting_on("agent-hints", on); }

namespace {

int64_t now_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// Transcripts already spoken for by another pane. Two codex sessions started in
// the same directory at the same moment can no longer land on the same file.
std::map<std::string, const LiveSession*>& claimed_transcripts() {
  static std::map<std::string, const LiveSession*> s;
  return s;
}

}  // namespace

LiveSession::~LiveSession() {
  auto it = claimed_transcripts().find(transcript_);
  if (it != claimed_transcripts().end() && it->second == this) claimed_transcripts().erase(it);
}


bool LiveSession::start(const Launch& l) {
  raw_input_ = hibernating_ = launch_held_ = false;
  agent_ = l.agent;
  cwd_ = l.cwd;
  spawn_cwd_ = l.cwd;
  origin_ = l.origin;
  forked_ = l.forked;
  session_id_ = l.session_id;
  started_at_ = int64_t(time(nullptr));
  used_at_ = started_at_;
  turn_open_ = false;
  turns_from_end_ = !session_id_.empty() || forked_;
  turn_file_.clear();
  turn_head_.clear();
  turn_read_ = 0;

  // The adapter follows the agent, never the argv. A resumed or forked session
  // is still a claude session and still gets a chat view.
  adapter_ = adapter_for(agent_);
  fresh_chat_ = adapter_ && l.argv.empty() && l.session_id.empty() && l.origin.empty() && !l.forked;

  // What mico can show, told to the agent so it can use it: charts, today.
  // And mico's own tools, as an MCP server, when the user turned them on with
  // `:mcp on`. The adapter decides how its agent takes them.
  Launch launch = l;
  LaunchExtras extras;
  const bool mcp = mcp_tools_enabled() && !self_exe().empty();
  if (mcp) {
    extras.mcp_exe = self_exe();
    extras.tool_extension = tool_extension();
  }
  if (plan_limits_enabled() && !self_exe().empty()) extras.status_exe = self_exe();
  extras.mico_exe = self_exe();
  if (agent_hints_enabled()) {
    extras.hints = kAgentHints;
    if (mcp) extras.mcp_hint = kMcpHint;
  }
  driver().prepare(launch, extras);
  session_id_ = launch.session_id;
  cwd_ = launch.cwd;

  driver().snapshot_transcripts(launch.argv, cwd_, preexisting_);
  std::sort(preexisting_.begin(), preexisting_.end());

  argv_ = std::move(launch.argv);
  // Not handed over to a new daemon: it is needed only at the spawn.
  env_ = std::move(launch.env);
  {
    std::string j;
    for (auto& a : argv_) { j += a; j += ' '; }
    MLOG("session start: agent=%s cwd=%s id=%s argv=[ %s]", agent_.c_str(), cwd_.c_str(),
         session_id_.c_str(), j.c_str());
  }
  return true;
}

bool LiveSession::restart(const Launch& l) {
  if (!pty_.reset_exited()) return false;
  ++generation_;
  auto claim = claimed_transcripts().find(transcript_);
  if (claim != claimed_transcripts().end() && claim->second == this)
    claimed_transcripts().erase(claim);
  transcript_.clear();
  preexisting_.clear();
  vt_ = Vt{};
  buf_.clear();
  cancel_answer();
  answer_failed_ = false;
  command_blocked_ = false;
  startup_gen_ = input_gen_ = UINT64_MAX;
  spawned_ = was_working_ = was_exited_ = unseen_ = false;
  settle_at_ms_ = 0;
  trust_tries_ = 0;
  trust_next_ms_ = 0;
  last_probe_ = last_output_ms_ = 0;
  last_w_ = last_h_ = 0;
  return start(l);
}

void LiveSession::handoff(Handoff& h) {
  h.fields(pty_, vt_, agent_, cwd_, spawn_cwd_, session_id_, origin_, forked_, transcript_,
           started_at_, used_at_, last_probe_, last_output_ms_, was_working_, work_generation_, generation_,
           was_exited_, trust_tries_, starting_until_ms_, trust_next_ms_, unseen_, settle_at_ms_,
           turn_open_, turns_from_end_, turn_file_, turn_read_, turn_head_, turn_poll_ms_,
           preexisting_, buf_, argv_, spawned_, answer_steps_, answer_step_, answer_key_ms_,
           answer_feedback_, answer_failed_, after_answer_, after_answer_ms_);
  h.items(queue_, [&](auto& parts) {
    h.items(parts, [&](MessagePart& p) { h.fields(p.image, p.text); });
  });
  h.fields(queue_waiting_, queue_gen_, queue_sent_ms_);
  h.items(msg_steps_, [&](Step& s) { h.fields(s.bytes, s.settle_ms); });
  h.fields(msg_step_, msg_key_ms_, msg_feedback_, last_w_, last_h_);
  h.items(bg_.running, [&](BackgroundTask& t) {
    h.fields(t.id, t.kind, t.what, t.started_ms, t.expires_ms, t.offset, t.last_event,
             t.last_event_ms, t.events, t.output, t.fraction, t.done, t.total, t.eta_s,
             t.since_ms, t.since_fraction);
  });
  std::vector<std::string> keys;
  if (!h.reading()) for (const auto& c : bg_.calls) keys.push_back(c.first);
  h.fields(keys);
  for (const auto& key : keys) {
    auto& c = bg_.calls[key];
    h.fields(c.kind, c.what, c.at_ms, c.timeout_ms, c.offset);
  }
  h.fields(bg_.version, bg_file_, continued_to_, continued_, bg_read_, bg_line_, bg_skip_,
           bg_poll_ms_, bg_progress_ms_, bg_tasks_dir_);
  if (h.reading()) {
    // An older daemon cannot tell us whether the raw input box holds a draft.
    raw_input_ = true;
    fresh_chat_ = false;
    first_input_ = false;
    answer_when_ready_ = answer_sending() && answer_steps_.front().starts_with('/');
    adapter_ = adapter_for(agent_);
    if (!transcript_.empty()) claimed_transcripts()[transcript_] = this;
  }
}

void LiveSession::mark_viewed() { viewed_ms_ = now_ms(); }
bool LiveSession::recently_viewed() const { return viewed_ms_ && now_ms() - viewed_ms_ < 5000; }

bool LiveSession::can_hibernate() const {
  // These adapters can positively identify an empty input box.
  if ((agent_ != "claude" && agent_ != "codex") || !adapter_ || !spawned_ || exited() || hibernating_ || recently_viewed() ||
      raw_input_ || session_id_.empty() || transcript_.empty() || starting() ||
      turn_open_ || settle_at_ms_ || busy() || needs_input() || !background().empty() ||
      !queue_.empty() || (queue_waiting_ && work_generation_ == queue_gen_) || !after_answer_.empty() || answer_sending() ||
      answer_failed_ || message_sending() || pty_.has_pending_input() ||
      !driver().input_ready(vt_) || !driver().command_input(vt_, {}) || access(transcript_.c_str(), R_OK) != 0) return false;
  Launch resume;
  resume.agent = agent_;
  resume.cwd = cwd_;
  resume.origin = session_id_;
  std::string note;
  return adapter_->continue_session(resume, session_id_, false, &note) && !resume.forked;
}

void LiveSession::hibernate() {
  hibernating_ = true;
  pty_.terminate();  // Request a graceful exit once. Never escalate.
}

bool LiveSession::set_geometry(int w, int h) {
  if (launch_held()) return false;
  w = w > 0 ? w : 80;
  h = h > 0 ? h : 24;
  if (spawned_) {
    if (w == last_w_ && h == last_h_) return false;
    last_w_ = w;
    last_h_ = h;
    vt_.resize(w, h);
    pty_.resize(w, h);
    return false;
  }
  spawned_ = true;
  starting_until_ms_ = now_ms() + 60000;
  spawned_ms_ = now_ms();
  box_since_ms_ = 0;
  first_input_ = adapter_ != nullptr;
  last_w_ = w;
  last_h_ = h;
  vt_.resize(w, h);
  MLOG("session spawn: %s @ %dx%d", agent_.c_str(), w, h);
  // Its own scope: what it runs is killed for memory without the daemon.
  // Named afresh each spawn: a restart must not meet the scope of the run
  // before, which a process it left behind can keep alive.
  // :reset keeps the pid and the old scopes but resets static counters.
  static int64_t spawns = now_ms();
  if (adapter_ && setting_on("build-jobs", true)) {
    const auto set = [&](const char* name) {
      return getenv(name) || std::any_of(env_.begin(), env_.end(), [&](const std::string& entry) {
        return std::string_view(entry).substr(0, entry.find('=')) == name;
      });
    };
    if (!set("CARGO_BUILD_JOBS")) env_.emplace_back("CARGO_BUILD_JOBS=2");
    if (!set("MAKEFLAGS") && !set("MFLAGS") && !set("GNUMAKEFLAGS")) {
      if (!set("CMAKE_BUILD_PARALLEL_LEVEL")) env_.emplace_back("CMAKE_BUILD_PARALLEL_LEVEL=2");
      env_.emplace_back("MAKEFLAGS=-j2");
    }
  }
  pty_.spawn(argv_, spawn_cwd_, w, h,
             scope::unit_name(agent_.substr(agent_.rfind('/') + 1) + "-" + std::to_string(getpid()) + "-" +
                              std::to_string(++spawns)),
             "mico: " + agent_ + " in " + cwd_, env_);
  return true;
}

std::string LiveSession::label() const {
  std::string s = agent_;
  if (forked_ && !origin_.empty()) s += " fork of " + origin_.substr(0, 8);
  else if (!origin_.empty()) s += " resumed";
  if (!pty_.spawn_error().empty()) s += " (can't start)";
  else if (pty_.exited()) s += " (exited)";
  else if (transcript_.empty() && adapter_) s += " (linking…)";
  return s;
}

void LiveSession::discover_transcript() {
  // A failed or very short resume still has its existing conversation to
  // display. Only probing for a replacement needs a running process.
  if (!adapter_ || (!transcript_.empty() && pty_.exited())) return;
  int64_t t = now_ms();
  if (t - last_probe_ < 500) return;
  last_probe_ = t;

  TranscriptQuery q;
  q.session_id = session_id_;
  q.cwd = cwd_;
  q.origin = origin_;
  q.forked = forked_;
  q.started_at = started_at_;
  q.pid = pty_.pid();
  q.argv = &argv_;
  q.preexisting = &preexisting_;
  q.claimed = [](const std::string& path) { return claimed_transcripts().count(path) > 0; };
  FoundTranscript found;
  const bool replacing = !transcript_.empty();
  if (replacing ? !adapter_->find_replacement_transcript(q, found) : !adapter_->find_transcript(q, found)) return;
  if (found.path == transcript_) return;
  if (replacing) {
    // The previous conversation stays in the agent's history, and cannot
    // be selected again merely because its writer is still open.
    preexisting_.push_back(transcript_);
    std::sort(preexisting_.begin(), preexisting_.end());
    if (auto it = claimed_transcripts().find(transcript_); it != claimed_transcripts().end() && it->second == this)
      claimed_transcripts().erase(it);
    origin_.clear();
    forked_ = false;
    turn_open_ = false;
    turns_from_end_ = false;
    continued_ = true;  // read the new chat's first records, including its first prompt
  }
  transcript_ = std::move(found.path);
  sent_unlinked_.clear();
  if (!found.session_id.empty()) session_id_ = std::move(found.session_id);
  claimed_transcripts()[transcript_] = this;
  MLOG("transcript linked: %s -> %s", agent_.c_str(), transcript_.c_str());
}

bool LiveSession::busy() const {
  if (!spawned_) return false;
  if (pty_.exited()) return false;
  // Time enters only through thresholds of a second and more: a 16 ms tick is
  // fresh enough.
  const int64_t now = now_ms();
  if (vt_.generation() == busy_gen_ && now / 16 == busy_tick_ && turn_open_ == busy_turn_ &&
      last_output_ms_ == busy_out_)
    return busy_;
  busy_gen_ = vt_.generation();
  busy_tick_ = now / 16;
  busy_turn_ = turn_open_;
  busy_out_ = last_output_ms_;
  busy_ = driver().busy(Liveness{vt_, now - last_output_ms_, turn_open_});
  return busy_;
}

bool LiveSession::needs_input() const {
  if (!spawned_ || pty_.exited()) return false;
  if (vt_.generation() != input_gen_) {
    input_gen_ = vt_.generation();
    input_ = startup_prompt() || driver().awaits_input(vt_);
  }
  return input_ || command_blocked_;
}

bool LiveSession::startup_prompt() const {
  if (!spawned_ || pty_.exited()) return false;
  if (vt_.generation() != startup_gen_) {
    startup_gen_ = vt_.generation();
    startup_prompt_ = driver().startup_prompt(vt_);
  }
  return startup_prompt_;
}

const Adapter& LiveSession::driver() const { return adapter_ ? *adapter_ : plain_adapter(); }

void LiveSession::follow_turns() {
  if (!driver().tracks_turns() || transcript_.empty()) return;
  const int64_t now = now_ms();
  if (transcript_ == turn_file_ && now - turn_poll_ms_ < 150) return;
  turn_poll_ms_ = now;
  struct stat st{};
  if (stat(transcript_.c_str(), &st) != 0) return;
  const uint64_t size = uint64_t(st.st_size);
  if (transcript_ != turn_file_) {
    turn_file_ = transcript_;
    turn_open_ = false;
    turn_head_.clear();
    turn_read_ = turns_from_end_ ? size : 0;
  }
  if (size <= turn_read_) return;
  const int fd = open(transcript_.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  // A record's type comes first; the rest of a line can be megabytes.
  constexpr size_t kHead = 200;
  char buf[65536];
  while (turn_read_ < size) {
    const ssize_t n = pread(fd, buf, std::min<uint64_t>(sizeof buf, size - turn_read_), off_t(turn_read_));
    if (n <= 0) break;
    turn_read_ += uint64_t(n);
    std::string_view chunk(buf, size_t(n));
    while (!chunk.empty()) {
      const size_t nl = chunk.find('\n');
      const std::string_view part = chunk.substr(0, nl);
      if (turn_head_.size() < kHead) turn_head_.append(part.substr(0, kHead - turn_head_.size()));
      if (nl == std::string_view::npos) break;
      chunk.remove_prefix(nl + 1);
      if (const int m = driver().turn_marker(turn_head_); m != 0) turn_open_ = m > 0;
      turn_head_.clear();
    }
  }
  close(fd);
}

// The chat went on in another file of its folder: followed there, if it is
// there and no other session has it.
void LiveSession::go_on_in(const std::string& id) {
  const size_t slash = transcript_.rfind('/');
  if (slash == std::string::npos) return;
  const std::string next = transcript_.substr(0, slash + 1) + id + ".jsonl";
  if (next == transcript_ || !fs::exists(next) || claimed_transcripts().count(next)) return;
  if (auto it = claimed_transcripts().find(transcript_); it != claimed_transcripts().end() && it->second == this)
    claimed_transcripts().erase(it);
  transcript_ = next;
  session_id_ = id;
  continued_ = true;
  claimed_transcripts()[transcript_] = this;
  ++generation_;
  MLOG("transcript continued: %s -> %s", agent_.c_str(), transcript_.c_str());
}

// The newest list among the records that end before byte `upto`: the last
// few megabytes are enough, a list in use being set again every few steps.
void LiveSession::seed_todo(uint64_t upto) {
  todo_.clear();
  if (!adapter_ || adapter_->todo_needle().empty() || upto == 0) return;
  constexpr uint64_t kSpan = 4u << 20;
  const uint64_t from = upto > kSpan ? upto - kSpan : 0;
  const int fd = open(transcript_.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  std::string tail(size_t(upto - from), '\0');
  size_t got = 0;
  while (got < tail.size()) {
    const ssize_t n = pread(fd, tail.data() + got, tail.size() - got, off_t(from + got));
    if (n <= 0) break;
    got += size_t(n);
  }
  close(fd);
  tail.resize(got);
  // Newest first; the first line of a span cut out of the middle is partial.
  size_t end = tail.size();
  while (end > 0) {
    if (tail[end - 1] == '\n') { end--; continue; }
    const size_t nl = tail.rfind('\n', end - 1);
    const size_t start = nl == std::string::npos ? 0 : nl + 1;
    if (start == 0 && from > 0) break;
    bool found = false;
    for_each_record(std::string_view(tail).substr(start, end - start), [&](std::string_view line, size_t) {
      found |= adapter_->read_todo(line, todo_);
      return true;
    });
    if (found) return;
    end = start;
  }
}

bool LiveSession::follow_background() {
  if (!adapter_ || transcript_.empty()) return false;
  const uint64_t before = bg_.version;
  if (pty_.exited()) {
    bg_.clear();  // what it ran went with it
    return bg_.version != before;
  }
  const int64_t now = now_ms();
  if (transcript_ == bg_file_ && now - bg_poll_ms_ < 300) return false;
  bg_poll_ms_ = now;
  struct stat st{};
  if (stat(transcript_.c_str(), &st) != 0) return false;
  const uint64_t size = uint64_t(st.st_size);
  if (transcript_ != bg_file_) {
    // A chat this process continued (a resume, a fork) is followed from where
    // it was: tasks from before ran in an agent that is gone.
    bg_file_ = transcript_;
    bg_.clear();
    bg_line_.clear();
    bg_skip_ = false;
    // Unless the chat went on in this file: its tasks are the same agent's.
    bg_read_ = origin_.empty() || continued_ ? 0 : size;
    continued_ = false;
  }
  if (size < bg_read_) bg_read_ = size;  // rewritten
  // The task list outlives the process that set it: omp keeps it with the
  // session, so a chat picked up partway starts from the list it had.
  bool todo_moved = false;
  if (transcript_ != todo_file_) {
    todo_file_ = transcript_;
    const TodoList had = std::move(todo_);
    seed_todo(bg_read_);
    todo_moved = todo_ != had;
  }
  if (size > bg_read_) {
    const int fd = open(transcript_.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    // A record past this is a tool's output, no start or end of a task.
    constexpr size_t kMaxLine = 4u << 20;
    char buf[65536];
    while (bg_read_ < size) {
      const ssize_t n = pread(fd, buf, std::min<uint64_t>(sizeof buf, size - bg_read_), off_t(bg_read_));
      if (n <= 0) break;
      std::string_view chunk(buf, size_t(n));
      uint64_t at = bg_read_;
      bg_read_ += uint64_t(n);
      while (!chunk.empty()) {
        const size_t nl = chunk.find('\n');
        const std::string_view part = chunk.substr(0, nl);
        if (!bg_skip_) {
          if (bg_line_.size() + part.size() > kMaxLine) {
            bg_skip_ = true;
            bg_line_.clear();
          } else {
            bg_line_.append(part);
          }
        }
        if (nl == std::string_view::npos) break;
        if (!bg_skip_) {
          const uint64_t offset = at + nl - bg_line_.size();
          for_each_record(bg_line_, [&](std::string_view line, size_t delta) {
            adapter_->read_background(line, offset + delta, bg_);
            todo_moved |= adapter_->read_todo(line, todo_);
            if (std::string id = adapter_->continued_in(line); !id.empty()) continued_to_ = std::move(id);
            return true;
          });
        }
        bg_line_.clear();
        bg_skip_ = false;
        chunk.remove_prefix(nl + 1);
        at += nl + 1;
      }
    }
    close(fd);
  }
  bg_.expire(int64_t(time(nullptr)) * 1000);
  if (!continued_to_.empty()) go_on_in(std::exchange(continued_to_, {}));
  return bg_.version != before || todo_moved;
}

namespace {

// The last `n` bytes of a file.
bool read_tail(const std::string& path, size_t n, std::string& out) {
  out.clear();
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st{};
  if (fstat(fd, &st) == 0 && st.st_size > 0) {
    const off_t from = st.st_size > off_t(n) ? st.st_size - off_t(n) : 0;
    out.resize(size_t(st.st_size - from));
    const ssize_t got = pread(fd, out.data(), out.size(), from);
    out.resize(got > 0 ? size_t(got) : 0);
  }
  close(fd);
  return !out.empty();
}

// The newest progress in what a command printed: its last line that reads as
// some. A bar that redraws itself does so with \r, so that ends a line too.
bool last_progress(std::string_view text, progress::Progress& out) {
  size_t end = text.size();
  while (end > 0) {
    const size_t start = text.find_last_of("\r\n", end - 1);
    const size_t from = start == std::string_view::npos ? 0 : start + 1;
    if (end > from && progress::parse(text.substr(from, end - from), out)) return true;
    if (start == std::string_view::npos) break;
    end = start;
  }
  return false;
}

}  // namespace

// Claude writes a task's output to <tmp>/claude-<uid>/<folder>/<session>/tasks/
// <task>.output. A background command's result names it; a monitor's does
// not, so it is looked for beside another task's, else under Claude's tmp.
std::string LiveSession::find_task_output(const std::string& id) {
  if (bg_tasks_dir_.empty())
    for (const auto& t : bg_.running)
      if (!t.output.empty() && t.output.rfind('/') != std::string::npos)
        bg_tasks_dir_ = t.output.substr(0, t.output.rfind('/'));
  if (bg_tasks_dir_.empty() && !session_id_.empty()) {
    const char* tmp = getenv("TMPDIR");
    const std::string root = std::string(tmp && *tmp ? tmp : "/tmp") + "/claude-" + std::to_string(getuid());
    fs::list_dir(root, true, [&](const std::string& folder) {
      const std::string dir = root + "/" + folder + "/" + session_id_ + "/tasks";
      if (bg_tasks_dir_.empty() && fs::exists(dir)) bg_tasks_dir_ = dir;
    });
  }
  if (bg_tasks_dir_.empty()) return {};
  const std::string path = bg_tasks_dir_ + "/" + id + ".output";
  return fs::exists(path) ? path : std::string();
}

bool LiveSession::read_background_progress() {
  if (bg_.running.empty()) return false;
  const int64_t now = now_ms();
  if (now - bg_progress_ms_ < 1000) return false;
  bg_progress_ms_ = now;
  const int64_t wall = int64_t(time(nullptr)) * 1000;
  bool moved = false;
  std::string tail;
  // A command whose output is nowhere mico can read may still have a meter
  // on the agent's own screen (omp's job widget). It names no job, so it is
  // taken only when one command could be meant.
  BackgroundTask* on_screen = nullptr;
  int commands = 0;
  for (auto& t : bg_.running)
    if (t.kind == "shell") {
      commands++;
      on_screen = &t;
    }
  if (commands != 1) on_screen = nullptr;
  for (auto& t : bg_.running) {
    if (t.output.empty() && agent_ == "claude") t.output = find_task_output(t.id);
    progress::Progress p;
    bool has = !t.output.empty() && read_tail(t.output, 8192, tail) && last_progress(tail, p);
    if (!has && !t.last_event.empty()) has = progress::parse(t.last_event, p);
    if (!has && &t == on_screen && adapter_) has = adapter_->screen_progress(vt_, p);
    if (!has) continue;
    // The pace is measured from the first sight of it, or from a restart.
    if (t.fraction < 0 || p.fraction < t.fraction) {
      t.since_ms = wall;
      t.since_fraction = p.fraction;
    }
    if (p.fraction != t.fraction || p.done != t.done || p.total != t.total || p.eta_s != t.eta_s) {
      t.fraction = p.fraction;
      t.done = p.done;
      t.total = p.total;
      t.eta_s = p.eta_s;
      moved = true;
    }
  }
  if (moved) bg_.version++;
  return moved;
}

bool LiveSession::starting() const { return spawned_ && now_ms() < starting_until_ms_; }

namespace {
// A message step that is text to paste, encoded when it is written.
constexpr std::string_view kPasteStep = "\x01paste:";
}  // namespace

void LiveSession::delivering() {
  // Its box never seen: a release that draws it differently, which leaves
  // every new chat's first message waiting out kFirstInputMaxMs.
  if (first_input_ && !box_since_ms_)
    MLOG("first input: %s's input box not seen %lld ms after it started; sent anyway", agent_.c_str(),
         (long long)(now_ms() - spawned_ms_));
  starting_until_ms_ = 0;
  first_input_ = false;
}

bool LiveSession::takes_input() const {
  if (!spawned_ || pty_.exited() || startup_prompt() || command_blocked_) return false;
  if (!first_input_) return true;
  const int64_t now = now_ms();
  if (box_since_ms_ && now - box_since_ms_ >= kBoxSettleMs) return true;
  return now - spawned_ms_ >= kFirstInputMaxMs;
}

bool LiveSession::send_parts(const std::vector<MessagePart>& parts, std::string_view first) {
  if (!spawned_ || pty_.exited() || message_sending()) return false;
  used_at_ = int64_t(time(nullptr));
  bool has_image = false;
  for (const auto& p : parts) has_image |= p.image;
  if (transcript_.empty() && adapter_) {
    std::string said;
    for (const auto& p : parts) said += p.image ? std::string("[image]") : p.text;
    // A command ("/model") is the agent's own business, not a turn.
    if (!said.empty() && said[0] != '/') sent_unlinked_.push_back(std::move(said));
  }
  if (first.empty() && !has_image && !answer_sending() && takes_input()) {
    std::string all;
    for (const auto& p : parts) all += p.text;
    delivering();
    pty_.write(encode_paste(all, vt_.bracketed_paste()));
    pty_.write("\r");
    return true;
  }
  // Pasted as the agent's terminal is when the step goes: an agent still
  // loading has not yet turned bracketed paste on.
  std::vector<Step> steps;
  if (!first.empty()) steps.push_back({std::string(first), 300});
  for (const auto& p : parts)
    steps.push_back({std::string(kPasteStep) + p.text, p.image ? 400 : 120});
  steps.push_back({"\r", 0});
  return send_message(std::move(steps));
}

std::vector<MessagePart> LiveSession::take_last_queued() {
  if (queue_.empty()) return {};
  std::vector<MessagePart> last = std::move(queue_.back());
  queue_.pop_back();
  ++generation_;
  return last;
}

void LiveSession::flush_queue() {
  if (queue_.empty() || !spawned_ || pty_.exited()) return;
  // A newly forked agent must mount its input before the first queued side
  // question arrives.
  if (!takes_input()) return;
  if (message_sending() || answer_sending() || busy() || needs_input()) return;
  // One per turn. The last one sent has to have started a turn (the work
  // generation moves) before the next goes; a message that starts none, like
  // a slash command handled locally, releases the next after a few seconds.
  if (queue_waiting_ && work_generation_ == queue_gen_ && now_ms() - queue_sent_ms_ < 5000) return;
  if (!send_parts(queue_.front())) return;
  queue_.erase(queue_.begin());
  queue_waiting_ = true;
  queue_gen_ = work_generation_;
  queue_sent_ms_ = now_ms();
}

bool LiveSession::send_message(std::vector<Step> steps) {
  if (!spawned_ || pty_.exited() || message_sending() || steps.empty()) return false;
  msg_steps_ = std::move(steps);
  msg_step_ = 0;
  msg_key_ms_ = 0;  // the first step goes at once
  msg_feedback_ = false;
  return true;
}

bool LiveSession::send_answer(std::vector<std::string> steps, bool when_ready) {
  if (!spawned_ || pty_.exited() || answer_sending() || steps.empty()) return false;
  if (when_ready && (command_blocked_ || (!first_input_ && !startup_prompt() &&
                                          !driver().command_input(vt_, {})))) return false;
  answer_steps_ = std::move(steps);
  answer_when_ready_ = when_ready;
  answer_step_ = 0;
  menu_scroll_ = 0;
  answer_key_ms_ = now_ms();
  answer_feedback_ = false;
  answer_failed_ = false;
  return true;
}

void LiveSession::cancel_answer() {
  if (answer_sending() && answer_when_ready_) {
    answer_failed_ = true;
    command_blocked_ = !driver().command_input(vt_, {});
  }
  answer_steps_.clear();
  answer_step_ = 0;
}

void LiveSession::send_after_answer(std::string text) {
  after_answer_ = std::move(text);
  after_answer_ms_ = now_ms() + 400;
}

const char* LiveSession::crumb() {
  if (crumb_.empty() || crumb_id_ != session_id_) {
    crumb_id_ = session_id_;
    crumb_ = agent_ + " " + (session_id_.empty() ? std::string("(no id yet)") : session_id_) + " in " + cwd_;
  }
  return crumb_.c_str();
}

LiveSession::Status LiveSession::status() const {
  if (pty_.exited()) return Status::Exited;
  if (needs_input()) return Status::Waiting;
  if (busy()) return Status::Working;
  return Status::Idle;
}

bool LiveSession::pump() {
  if (!spawned_) return false;
  pty_.poll_exit();
  pty_.flush_input();
  if (pty_.exited()) {
    auto it = claimed_transcripts().find(transcript_);
    if (it != claimed_transcripts().end() && it->second == this) claimed_transcripts().erase(it);
  }
  buf_.clear();
  if (!pty_.read_available(buf_) && buf_.empty()) {
    // EOF: the child closed its terminal.
  }
  if (!buf_.empty()) {
    vt_.write(buf_);
    last_output_ms_ = now_ms();
    if (answer_step_ > 0) answer_feedback_ = true;
    if (msg_step_ > 0) msg_feedback_ = true;
  }

  // Until its first input, how long the agent's input box has been there.
  if (first_input_) {
    if (!driver().input_ready(vt_) || startup_prompt()) box_since_ms_ = 0;
    else if (!box_since_ms_) box_since_ms_ = now_ms();
  }

  bool answer_changed = false;
  // A cancelled or timed-out picker can leave a command or a submenu open.
  // Never append the next held message to it, even after the first turn.
  if (command_blocked_ && !startup_prompt() && driver().command_input(vt_, {}) &&
      now_ms() - last_output_ms_ >= 80) {
    command_blocked_ = false;
    answer_changed = true;
  }
  if (message_sending()) {
    const int64_t now = now_ms();
    if (pty_.exited()) {
      msg_steps_.clear();
    } else {
      const Step* prev = msg_step_ > 0 ? &msg_steps_[msg_step_ - 1] : nullptr;
      const int64_t since = now - msg_key_ms_;
      // After the agent has visibly taken the last step and gone quiet, or
      // after a second and a half regardless: a step that changed nothing on
      // screen must not strand the rest of the message. The first waits for
      // an agent just started to take input, and for a command typed into
      // its box (a chip's) to be done: the two would run into one line.
      const bool ready = !prev ? !answer_sending() && takes_input()
                               : (since >= prev->settle_ms &&
                                  ((msg_feedback_ && now - last_output_ms_ >= 40) || since >= 1500));
      if (ready && !startup_prompt()) {
        if (!prev) delivering();
        const std::string& bytes = msg_steps_[msg_step_++].bytes;
        if (bytes.starts_with(kPasteStep))
          pty_.write(encode_paste(bytes.substr(kPasteStep.size()), vt_.bracketed_paste()));
        else
          pty_.write(bytes);
        msg_key_ms_ = now;
        msg_feedback_ = false;
        if (msg_step_ == msg_steps_.size()) {
          msg_steps_.clear();
          msg_step_ = 0;
        }
        answer_changed = true;
      }
    }
  }
  if (answer_sending()) {
    const int64_t now = now_ms();
    // Wait for a terminal update and a quiet frame before each subsequent
    // key. In particular, the review screen must mount before its Enter.
    if (answer_step_ == 0 && !pty_.exited() && (msg_step_ > 0 || (answer_when_ready_ && !takes_input()))) {
      answer_key_ms_ = now;  // held, not failing
    } else if (pty_.exited() || now - answer_key_ms_ > (answer_when_ready_ ? 5000 : 3000)) {
      cancel_answer();
      answer_failed_ = true;
      answer_changed = true;
    } else if (now - answer_key_ms_ >= 120 && now - last_output_ms_ >= 40 &&
               (answer_step_ == 0 || answer_feedback_) && !startup_prompt()) {
      // Output from a spinner, a partial repaint or the previous picker is
      // not acknowledgement of this step. Leave the key pending until the
      // expected screen appears, with the same deadline as a silent agent.
      const auto& line = answer_steps_.front();
      const bool done = answer_step_ == answer_steps_.size();
      const bool open_picker = done && answer_steps_.size() == 2 && line.find(' ') == std::string::npos;
      bool ready = true;
      int first = 0;
      if (answer_when_ready_) {
        if (answer_step_ == 0 || (done && !open_picker)) ready = driver().command_input(vt_, {});
        else if (answer_step_ == 1) ready = driver().command_input(vt_, line);
        else {
          first = driver().command_menu(vt_, line, answer_step_);
          ready = first >= 0;
        }
      }
      if (ready && done) {
        command_blocked_ = answer_when_ready_ && open_picker && !driver().command_input(vt_, {});
        answer_steps_.clear();
        answer_step_ = 0;
        after_answer_ms_ = now + 250;
        answer_changed = true;
      } else if (ready) {
        std::string key = answer_steps_[answer_step_];
        bool again = false;
        if (key.starts_with(kPickStep))
          key = pick_key(vt_, std::string_view(key).substr(kPickStep.size()), &again, first, &menu_scroll_);
        if (!key.empty()) {
          if (answer_step_ == 0) delivering();
          if (!again) {
            answer_step_++;
            menu_scroll_ = 0;
          }
          pty_.write(key);
          answer_key_ms_ = now;
          answer_feedback_ = false;
          answer_changed = true;
        }
      }
    }
  }

  // A dialog the agent opens at startup, answered for the user: the folder is
  // on their tracked list, which is trust enough; codex's offer to update
  // itself is skipped. Only while it is starting, before anything else is
  // typed (a message waits for it, takes_input()): a resumed chat is asked
  // too, its transcript there all along. One key at a time, each once the
  // screen has been still for a moment.
  if (starting() && answer_step_ == 0 && msg_step_ == 0 && trust_tries_ < 20 &&
      now_ms() >= trust_next_ms_ && now_ms() - last_output_ms_ >= 250) {
    bool confirms = false;
    const std::string key = driver().startup_answer(vt_, &confirms);
    if (!key.empty()) {
      pty_.write(key);
      trust_tries_++;
      trust_next_ms_ = now_ms() + (confirms ? 3000 : 300);
      if (confirms) MLOG("answered %s's startup prompt in %s", agent_.c_str(), cwd_.c_str());
    }
  }

  follow_turns();
  // Both, every time: one finding nothing must not skip the other.
  const bool followed = follow_background();
  const bool progressed = read_background_progress();
  const bool background_moved = followed || progressed;
  // Mark the moment a turn ends, not the state itself: that is what the user
  // missed while their attention was on another pane.
  const bool working = busy();
  if (working && !was_working_) ++work_generation_;
  if (pty_.exited() && !was_exited_) {
    std::string tail;
    for (int y = 0; y < vt_.total_rows(); y++) {
      std::string r;
      for (const Cell& c : vt_.row(y)) {
        if (c.width == 0) continue;
        r.push_back(c.cp >= 0x20 && c.cp < 0x7f ? char(c.cp) : ' ');
      }
      while (!r.empty() && r.back() == ' ') r.pop_back();
      if (!r.empty()) {
        if (!tail.empty()) tail += " | ";
        tail += r;
      }
    }
    if (tail.size() > 400) tail = tail.substr(tail.size() - 400);
    MLOG("session EXITED: %s code=%d  last screen: %s", agent_.c_str(), pty_.exit_status(),
         tail.empty() ? "(blank)" : tail.c_str());
    // Killed outright: nearly always for memory. Its scope is in the journal.
    if (pty_.exit_signal() == SIGKILL)
      MLOG("session KILLED (SIGKILL): %s; for memory, if the journal says so: journalctl --user -u %s", crumb(),
           pty_.unit().empty() ? "(no scope of its own)" : pty_.unit().c_str());
  }
  bool finished = false;
  if (working || pty_.exited()) settle_at_ms_ = 0;
  else if (was_working_) settle_at_ms_ = now_ms() + kSettleMs;
  else if (settle_at_ms_ && now_ms() >= settle_at_ms_) {
    settle_at_ms_ = 0;
    finished = !unseen_;
    unseen_ = true;
  }
  const bool changed = answer_changed || !buf_.empty() || working != was_working_ ||
                       pty_.exited() != was_exited_ || finished || background_moved;
  was_working_ = working;
  if (hibernating_ && !was_exited_ && pty_.exited()) vt_.trim_history(0);
  was_exited_ = pty_.exited();

  // Notes follow the answer as a message of their own. While the agent works
  // on, that is steering: claude reads it at its next step, right after the
  // answer. A failed answer keeps them for the pane to hand back.
  if (!after_answer_.empty() && !answer_sending() && !answer_failed_ && !message_sending() &&
      now_ms() >= after_answer_ms_ && !pty_.exited()) {
    if (send_parts({MessagePart{false, after_answer_}})) after_answer_.clear();
    answer_changed = true;
  }

  const size_t held = queue_.size();
  flush_queue();

  const std::string before = transcript_;
  discover_transcript();
  // Followed from the moment it is found, not the next turn of the loop (up
  // to a second later): what the agent writes in between would be skipped.
  if (transcript_ != before) { follow_turns(); follow_background(); }
  const bool moved = changed || queue_.size() != held || transcript_ != before;
  if (moved) ++generation_;
  return moved;
}

}  // namespace mico
