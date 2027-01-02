#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "adapters/adapter.h"
#include "base/json.h"

namespace mico {

// Google's Antigravity CLI ("agy"). Its data is <home>/.gemini/antigravity-cli,
// a conversation's folder there brain/<conversation id>, and its transcript
// brain/<id>/.system_generated/logs/transcript_full.jsonl.
//
// Each line is one step, numbered (step_index) from 0: a prompt (USER_INPUT),
// the model's turn (PLANNER_RESPONSE: text, thinking, tool_calls), what a call
// returned (GENERIC, one per call, in the order of the calls), a note
// (SYSTEM_MESSAGE). Steps are appended as they finish. A rewind writes nothing:
// the next prompt takes the number of the step it went back to, so a step
// number met again drops the steps from its earlier line on
// (Adapter::key_rewinds()).
//
// The transcript has no folder in it: history.jsonl, the prompts typed, has
// the folder and conversation of each. agy cannot be told the id to use, and
// does not make the conversation until the first prompt; mico learns it from
// its own hook (workspace.cpp), and resumes by id (--conversation).
class AntigravityAdapter final : public Adapter {
 public:
  std::string_view id() const override { return "agy"; }
  std::string_view name() const override { return "Antigravity CLI"; }
  std::string_view label() const override { return "Antigravity"; }

  // transcript.cpp
  void parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const override;
  void observe(std::string_view raw, SessionState& st) const override;
  void seed_state(SessionState& st) const override;
  bool key_rewinds() const override { return true; }
  uint64_t record_key(std::string_view raw) const override;
  std::string tool_description(std::string_view line, uint64_t tool_id) const override;
  void read_background(std::string_view raw, uint64_t offset, BackgroundTasks& t) const override;
  std::string_view todo_needle() const override { return "\"update_steps\""; }

  // records.cpp
  void read_tools(std::string_view raw, uint64_t offset, ToolSink& sink) const override;
  void read_usage(LineReader& j, UsageEntry& e, UsageResume& r) const override;
  bool may_have_changes(std::string_view raw) const override;
  void read_changes(std::string_view raw, std::string_view cwd, bool text,
                    std::vector<LineChanges>& out) const override;

  // session.cpp
  void list_sessions(const std::function<void(SessionRef&&)>& add) const override;
  void call_subagents(const std::string& path, std::string_view line, uint64_t tool_id,
                      std::vector<SubagentRun>& out) const override;
  void prepare(Launch& l, const LaunchExtras& x) const override;
  bool continue_session(Launch& l, std::string_view id, bool fork, std::string* note) const override;
  bool can_fork() const override { return false; }
  void snapshot_transcripts(const std::vector<std::string>& argv, const std::string& cwd,
                            std::vector<std::string>& out) const override;
  bool find_transcript(const TranscriptQuery& q, FoundTranscript& out) const override;
  bool find_replacement_transcript(const TranscriptQuery& q, FoundTranscript& out) const override;

  // screen.cpp
  void observe_screen(const Vt& vt, SessionState& st) const override;
  bool busy(const Liveness& l) const override;
  bool awaits_input(const Vt& vt) const override;
  bool startup_prompt(const Vt& vt) const override;
  std::string startup_answer(const Vt& vt, bool* confirms) const override;
  bool input_ready(const Vt& vt) const override;
  bool permission_prompt(const Vt& vt, PermissionPrompt& out) const override;
  // agy draws its whole chat into the terminal: splicing its tail would show
  // the turn twice.
  void live_rows(const Vt&, std::vector<int>& out, int) const override { out.clear(); }
  // Its menus start on the first choice and take arrows and Enter.
  MenuKeys menu_keys() const override { return MenuKeys{false, false, true}; }

  // commands.cpp
  std::vector<SlashCommand> builtin_commands() const override;
  void file_commands(const std::string& cwd, const std::string& home,
                     std::vector<SlashCommand>& out) const override;
  ChipControl chip_control(std::string_view key) const override;
};

// agy's own folder: <home>/.gemini/antigravity-cli.
std::string agy_dir();
// A conversation's transcript, by id.
std::string agy_transcript_of(std::string_view id);
// The conversation a transcript is of: the name of its brain/ folder.
std::string agy_conversation_of(std::string_view transcript);

// One step, as read off its line. Strings are still escaped.
struct AgyStep {
  int64_t index = -1;
  std::string_view type, status, source, created_at, model;
  js::Value content, thinking, tool_calls, error;
  int64_t input_tokens = 0, output_tokens = 0, cache_read_tokens = 0;
};
// False for a line that is no step.
bool read_agy_step(std::string_view raw, AgyStep& s);

// One entry of a step's tool_calls.
struct AgyCall {
  std::string name;
  js::Value args;
};
void for_each_agy_call(const js::Value& tool_calls, const std::function<void(const AgyCall&)>& fn);
// A call's name as mico shows it: an MCP server's tool, which agy calls
// through call_mcp_tool, as claude names them ("mcp__mico__plot").
std::string agy_tool_name(const AgyCall& c);
// When a result's tool finished (unix ms): the "Completed At" agy puts in
// it, with its offset from UTC; 0 when it has none.
int64_t agy_completed_at(std::string_view content);
// The id that links call `nth` of the model's step `step` to its result: the
// step that result is, the nth after the call's own.
uint64_t agy_call_id(int64_t step, int nth);
// A tool result's text: what agy told the model, without the header it puts
// on every result ("Created At: …", "Completed At: …").
std::string agy_result_text(std::string_view content);
std::string agy_message_body(const AgyStep& step, std::string& sender);
std::string agy_running_task(std::string_view result);
bool agy_finished_task(std::string_view text, const std::string& id);
// True for a conversation's id: a lowercase UUID.
bool agy_conversation_id(std::string_view s);
// A background task's or the system's news to the model, in one line:
// "Background task task-34 finished · 2m42s · exit 0". `ok` false when the
// command it ran failed.
std::string agy_task_line(std::string_view text, bool* ok);
// What the user typed, out of the prompt agy sent: the <USER_REQUEST> it is
// wrapped in, without the metadata after it. Empty for a prompt that has none.
std::string agy_user_request(std::string_view content);

// What mico adds to an agy it starts (workspace.cpp): a folder of its own,
// added to the workspace (--add-dir), whose .agents/ holds the hints (a rule),
// mico's MCP server and its SessionStart hook; and OSC 7501 status reports.
void add_agy_workspace(Launch& l, const LaunchExtras& x);
// `mico --agy-hook`: records the conversation the agy running it is on.
int run_agy_hook();

// Reading its screen (screen.cpp).

// A choice of numbered options under its input box, the focused one led by
// "> ": a permission, a question, folder trust, a picker.
bool screen_awaits_agy_input(const Vt& vt);
// Under a rule: "Requesting permission for:" … "Run this command?", or
// "mico/plot" … "Allow calling this tool?"; its choices "Yes, …" and "No, …".
bool parse_agy_permission_prompt(const Vt& vt, PermissionPrompt& out);

}  // namespace mico
