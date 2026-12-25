#pragma once
#include "adapters/adapter.h"
#include "adapters/screen.h"

namespace mico {

// OpenAI Codex. Rollouts are $CODEX_HOME/sessions/YYYY/MM/DD/rollout-*.jsonl
// (~/.codex without it).
// Codex cannot be told an id, so a new session's rollout is found after the
// fact: one this agent's processes hold open, that did not exist before.
class CodexAdapter final : public Adapter {
 public:
  std::string_view id() const override { return "codex"; }
  std::string_view name() const override { return "Codex"; }
  std::string_view label() const override { return "Codex"; }

  // transcript.cpp
  void parse(std::string_view raw, Arena& arena, std::vector<Event>& out) const override;
  void observe(std::string_view raw, SessionState& st) const override;
  bool owns_images(std::string_view raw) const override;
  void seed_state(SessionState& st) const override;
  std::string_view todo_needle() const override { return "\"update_plan\""; }
  std::string_view rewind_needle() const override { return "\"thread_rolled_back\""; }
  int rewound_turns(std::string_view raw) const override;
  bool starts_turn(std::string_view raw) const override;

  // tools.cpp
  void read_tools(std::string_view raw, uint64_t offset, ToolSink& sink) const override;

  // background.cpp
  void read_background(std::string_view raw, uint64_t offset, BackgroundTasks& t) const override;

  // usage.cpp
  void read_usage(LineReader& j, UsageEntry& e, UsageResume& r) const override;
  bool resumes_usage() const override { return true; }

  // changes.cpp
  bool may_have_changes(std::string_view raw) const override;
  void read_changes(std::string_view raw, std::string_view cwd, bool text,
                    std::vector<LineChanges>& out) const override;

  // list.cpp
  void list_sessions(const std::function<void(SessionRef&&)>& add) const override;

  // session.cpp
  void prepare(Launch& l, const LaunchExtras& x) const override;
  bool continue_session(Launch& l, std::string_view id, bool fork, std::string* note) const override;
  void snapshot_transcripts(const std::vector<std::string>& argv, const std::string& cwd,
                            std::vector<std::string>& out) const override;
  bool find_transcript(const TranscriptQuery& q, FoundTranscript& out) const override;
  bool find_replacement_transcript(const TranscriptQuery& q, FoundTranscript& out) const override;
  bool busy(const Liveness& l) const override;
  bool awaits_input(const Vt& vt) const override;
  bool tracks_turns() const override { return true; }
  int turn_marker(std::string_view head) const override;

  // screen.cpp
  // Its "Trust this folder?" dialog, answered for a tracked folder as
  // claude's is.
  bool startup_prompt(const Vt& vt) const override;
  bool input_ready(const Vt& vt) const override;
  bool command_input(const Vt& vt, std::string_view expected) const override;
  int command_menu(const Vt& vt, std::string_view command, size_t step) const override;
  std::string startup_answer(const Vt& vt, bool* confirms) const override;
  bool permission_prompt(const Vt& vt, PermissionPrompt& out) const override;

  // side.cpp
  std::vector<std::string> side_question_argv(std::string_view id) const override;
  bool read_side_answer(std::string_view line, std::string& answer, std::string& error) const override;
  std::string screen_reply(const Vt& vt) const override;
  // The envelope naming each question by its call (async_reply_envelope).
  std::string async_reply(const std::vector<AsyncReply>& replies) const override;

  // commands.cpp
  std::vector<SlashCommand> builtin_commands() const override;
  ChipControl chip_control(std::string_view key) const override;
  // `codex debug models`: the catalog its /model picker lists.
  std::vector<std::string> command_probe_argv() const override { return {"codex", "debug", "models"}; }
  bool read_command_probe(std::string_view output, bool ended, CommandProbeAnswer& out) const override;
};

// The type of a rollout record's payload, read from the record's head, where
// codex writes it: {"timestamp":…,"type":…,"payload":{"type":"function_call",….
// Empty when the head does not have that shape; a caller then reads the line.
std::string_view codex_payload_type(std::string_view raw);

// Reading its screen (screen.cpp).

// Codex's "Working (12s • esc to interrupt)" line, just above its input box.
// Only there: the conversation higher up can quote the same words.
bool screen_shows_codex_activity(const Vt& vt);
// Codex's dialogs (a command to approve, the folder trust question) take the
// place of its input box and lead the focused choice with its "›" and a
// number. The input box leads with the same glyph and no number.
bool screen_awaits_codex_input(const Vt& vt);

// Codex's approval dialog in the same terms: "Would you like to run the
// following command?" as the question, what it is about (the reason, "$ cmd")
// as the heading, and the choices without the key each answers to ("(y)").
// Codex offers no Tab to amend: a note goes as a message after the answer.
// Also its "Implement this plan?" (plan = true), each choice with a
// description beside it and possibly disabled.
bool parse_codex_permission_prompt(const Vt& vt, PermissionPrompt& out);

// Where codex keeps its sessions and config: $CODEX_HOME, or ~/.codex.
std::string codex_home();

}  // namespace mico
