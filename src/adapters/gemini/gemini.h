#pragma once
#include <functional>
#include <string>
#include <string_view>

#include "adapters/adapter.h"
#include "adapters/screen.h"
#include "base/json.h"

namespace mico {

// Google's Gemini CLI ("gemini"). Sessions are
// <home>/.gemini/tmp/<project>/chats/session-<time>-<id8>.jsonl, where <home>
// is $GEMINI_CLI_HOME or the home directory and <project> a short name for the
// folder, which <project>/.project_root names. A subagent's run is
// chats/<session id>/<agent id>.jsonl.
//
// Each line is one record: the session's metadata first, then messages, and
// between them {"$set": …} (metadata changes), {"$rewindTo": id} and
// {"$patch": …} (context management rewriting what the model sees). A message
// is written whole again each time it changes — its tool calls scheduled,
// their results in — so the newest line of an id is the message
// (rewrites_records). gemini takes the id it is to use (--session-id), resumes
// by id (--resume), and copies a session into a new one (--session-file),
// which is how it forks.
class GeminiAdapter final : public Adapter {
 public:
  std::string_view id() const override { return "gemini"; }
  std::string_view name() const override { return "Gemini CLI"; }
  std::string_view label() const override { return "Gemini"; }

  // transcript.cpp
  void parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const override;
  void observe(std::string_view raw, SessionState& st) const override;
  void seed_state(SessionState& st) const override;
  bool rewrites_records() const override { return true; }
  int enter_after_paste_ms() const override { return 150; }
  uint64_t record_key(std::string_view raw) const override;
  uint64_t rewinds_to(std::string_view raw) const override;
  std::string tool_description(std::string_view line, uint64_t tool_id) const override;
  void call_subagents(const std::string& path, std::string_view line, uint64_t tool_id,
                      std::vector<SubagentRun>& out) const override;

  // records.cpp
  void read_tools(std::string_view raw, uint64_t offset, ToolSink& sink) const override;
  void read_usage(LineReader& j, UsageEntry& e, UsageResume& r) const override;
  bool may_have_changes(std::string_view raw) const override;
  void read_changes(std::string_view raw, std::string_view cwd, bool text,
                    std::vector<LineChanges>& out) const override;

  // session.cpp
  void list_sessions(const std::function<void(SessionRef&&)>& add) const override;
  void prepare(Launch& l, const LaunchExtras& x) const override;
  bool continue_session(Launch& l, std::string_view id, bool fork, std::string* note) const override;
  void snapshot_transcripts(const std::vector<std::string>& argv, const std::string& cwd,
                            std::vector<std::string>& out) const override;
  bool find_transcript(const TranscriptQuery& q, FoundTranscript& out) const override;
  bool find_replacement_transcript(const TranscriptQuery& q, FoundTranscript& out) const override;

  // screen.cpp
  bool busy(const Liveness& l) const override;
  bool awaits_input(const Vt& vt) const override;
  bool startup_prompt(const Vt& vt) const override;
  std::string startup_answer(const Vt& vt, bool* confirms) const override;
  bool input_ready(const Vt& vt) const override;
  bool permission_prompt(const Vt& vt, PermissionPrompt& out) const override;
  std::string screen_reply(const Vt& vt) const override;
  // gemini draws its whole chat into the terminal, as pi does: splicing its
  // tail would show the turn twice. screen_reply() is what is in flight.
  void live_rows(const Vt&, std::vector<int>& out, int) const override { out.clear(); }
  // Its ask_user dialog is an Ink menu: the cursor starts on the first
  // option, and a key sent while it redraws is lost.
  MenuKeys menu_keys() const override { return MenuKeys{false, false, true}; }

  // commands.cpp
  std::vector<SlashCommand> builtin_commands() const override;
  void file_commands(const std::string& cwd, const std::string& home,
                     std::vector<SlashCommand>& out) const override;
};

// gemini's own directory: $GEMINI_CLI_HOME/.gemini, else ~/.gemini.
std::string gemini_dir();

// One message record, as read off its line. Strings are still escaped.
struct GeminiMessage {
  std::string_view id, type, timestamp, model;
  js::Value content, display, tool_calls, thoughts, tokens;
};
// False for a line that is no message: the metadata head, $set, $rewindTo,
// $patch, or something else.
bool read_gemini_message(std::string_view raw, GeminiMessage& m);

// One entry of a message's toolCalls.
struct GeminiCall {
  std::string_view id, name, status, timestamp, agent_id;
  js::Value args, result, display;
  // Finished one way or another: its result is in.
  bool done() const { return status == "success" || status == "error" || status == "cancelled"; }
};
void for_each_gemini_call(const js::Value& tool_calls, const std::function<void(const GeminiCall&)>& fn);
// What a finished call showed: its resultDisplay as text. A command run in a
// terminal shows its screen, rows of styled spans; a string is itself; an
// edit's diff, or anything else, is not text and gives "".
std::string gemini_display_text(const js::Value& display);

// What mico adds to a gemini it starts (extension.cpp): its extension,
// installed and turned off everywhere, turned on for this launch (-e), with
// the hints and tools switch in the environment.
void add_gemini_extension(Launch& l, const LaunchExtras& x);
bool install_gemini_extension(const std::string& exe);
std::string gemini_extensions_dir();
// The extensions other than mico's that gemini would load in `cwd`.
std::vector<std::string> gemini_active_extensions(const std::string& cwd);
// Whether extension-enablement.json's rules leave `name` on in `cwd`.
bool gemini_extension_enabled(std::string_view enablement, std::string_view name, const std::string& cwd);
// extension-enablement.json's text with mico's turned off everywhere; false
// for one that is not a plain JSON object.
bool with_extension_disabled(std::string_view enablement, std::string& out);
// `mico --gemini-hook`: records the transcript the gemini running it is on.
int run_gemini_hook();
// What the hook last recorded for the agent leading terminal session
// `session_leader`, if it wrote since `since` (unix seconds).
bool gemini_hooked_session(long session_leader, int64_t since, std::string& path, std::string& id);
std::string gemini_hook_file(long session_leader);

// Reading its screen (screen.cpp).

// "⠴ Thinking... (esc to cancel, 1s)", just above its input box.
bool screen_shows_gemini_activity(const Vt& vt);
// A dialog with numbered choices, the focused one led by "●", in place of the
// input box: a permission, a question, folder trust, a picker.
bool screen_awaits_gemini_input(const Vt& vt);
// Its tool confirmation: "Allow execution of [Shell]?", "Apply this change?",
// "Do you want to proceed?" with "Allow once" among the choices; the tool's
// heading and what it will run or change as the title.
bool parse_gemini_permission_prompt(const Vt& vt, PermissionPrompt& out);

}  // namespace mico
