#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "adapters/adapter.h"
#include "base/uuid.h"
#include "model/message.h"
#include "core/pty.h"
#include "vt/vt.h"

namespace mico {

// What mico tells agents at launch about what it can draw (charts). On unless
// turned off with `:charts off`; applies to agents started afterwards.
extern const char* const kAgentHints;
bool agent_hints_enabled();
void set_agent_hints(bool on);
// mico's MCP tools (`mico --mcp`: plot) for the agents it starts. Off unless
// turned on with `:mcp on`; applies to agents started afterwards.
bool mcp_tools_enabled();
void set_mcp_tools(bool on);

// mico's tools as an extension pi and omp load (-e), running `exe --mcp` for
// each call; see LaunchExtras::tool_extension.
std::string tool_extension_source(const std::string& exe);

// An answer step that names a menu row rather than a key: "\x01pick:<label>",
// or "\x01pick:<label>|<submenu>" for a row that may sit behind another one
// ("Max" behind "More reasoning…"). See ChipControl::steps.
inline constexpr std::string_view kPickStep = "\x01pick:";
// The key that picks that row off `vt`: its number. When only the submenu's
// row is there, its number, with `again` set: the step is to be taken again
// once the submenu shows. Empty when neither is on the screen.
std::string pick_key(const Vt& vt, std::string_view step, bool* again, int first = 0, int* scroll = nullptr);

// Whether agents report their usage limits to mico (claude, through its
// status line). On unless turned off.
bool plan_limits_enabled();
void set_plan_limits(bool on);


// A running agent: its pty, its emulated screen, and the transcript it is
// writing. The two planes are always both live; the view toggle only chooses
// which one is painted.
class LiveSession {
 public:
  // What can be known without the hooks plane. "Blocked" is deliberately not
  // here: telling a permission prompt apart from an idle prompt means reading
  // the agent's screen, and that guess would be wrong often enough to be worse
  // than no answer.
  enum class Status { Working, Idle, Waiting, Exited };
  ~LiveSession();
  // Unique among every session this process has run, and never reused: how a
  // client names a session across messages.
  uint64_t serial() const { return serial_; }
  using Launch = mico::Launch;


  // Prepares the launch but does not fork: the pty is spawned by the first
  // set_geometry() call, so the agent starts at the size it will actually be
  // drawn at and never has to repaint over its own startup banner.
  bool start(const Launch& l);
  // Reuse the session identity so its pane and unsent draft survive a restart.
  bool restart(const Launch& l);
  void hold_launch(bool hold) { launch_held_ = hold; }
  bool launch_held() const { return launch_held_ && !spawned_; }
  bool can_hibernate() const;
  void hibernate();
  bool sleeping() const { return hibernating_ && exited(); }
  void mark_viewed();
  bool recently_viewed() const;
  void handoff(Handoff& h);
  // Spawns on the first call, resizes on later ones. Returns true if this call
  // spawned the process.
  bool set_geometry(int w, int h);
  bool spawned() const { return spawned_; }
  // From the spawn until the user first sends it something (a minute at
  // most): when an agent asks its startup questions, a folder's trust. A
  // resumed chat has its transcript from the start, so that cannot say.
  bool starting() const;
  bool startup_prompt() const;
  // A fresh agent which has received no user input or queued work. The
  // startup deadline stays set after it expires, until the first input, so
  // this also recognizes an empty chat left open for more than a minute.
  bool unused_new_chat() const {
    return fresh_chat_ && adapter_ && origin_.empty() && !forked_ && !turns_from_end_ &&
           (!spawned_ || starting_until_ms_ != 0) && work_generation_ == 0 &&
           queue_.empty() && after_answer_.empty() && !message_sending() && !answer_sending();
  }
  // Input forwarded directly to the agent's raw terminal is use too.
  void note_user_input() {
    raw_input_ = true;
    starting_until_ms_ = 0;
    fresh_chat_ = false;
    if (!startup_prompt()) first_input_ = false;
  }
  // Whether keys written now reach the agent's input box. An agent just
  // started is sent nothing until it has drawn that box and kept it, with no
  // dialog over it, for a moment: claude keeps what is typed while it loads
  // but drops the Enter, so a message sat in its box and the next was written
  // after it ("/model opusWhat is…"); codex draws its box, then opens its
  // update dialog over it, where an Enter runs npm. Messages, chips' commands
  // and the queue wait for it. An agent whose box mico cannot see is sent to
  // after kFirstInputMaxMs, unless a startup dialog is up.
  bool takes_input() const;
  // The command start() settled on, including anything mico added to it.
  const std::vector<std::string>& argv() const { return argv_; }

  // Reads whatever the pty has produced and feeds the emulator. Also retries
  // transcript discovery until it succeeds.
  // Returns true if anything changed: new output, or a status transition.
  bool pump();

  // Deliver form navigation one key at a time, after the preceding terminal
  // update settles. Owned by the session so changing chats cannot reroute it.
  // `when_ready`: not an answer to something on screen but a command typed
  // into the agent's box (a chip's "/model …"), which waits for takes_input().
  bool send_answer(std::vector<std::string> steps, bool when_ready = false);
  bool answer_sending() const { return !answer_steps_.empty(); }
  // How soon pump() has work that only the passage of time advances, or -1.
  // Output from the agent wakes the loop by itself; these do not, so the loop
  // has to come back for them. Keys are paced out tens of milliseconds apart;
  // a transcript is looked for at most every 500 ms, and may never appear (a
  // fresh claude writes none before its first message), so looking for it
  // must not hold the loop at the fast rate.
  int timer_ms() const {
    if (answer_sending() || message_sending() || pty_.has_pending_input() ||
        !after_answer_.empty())
      return 30;
    if (!queue_.empty()) return 250;  // to notice the turn end that releases it
    if (turn_open_) return 250;         // to read the turn's end in the transcript
    if (settle_at_ms_) return 100;      // to call the turn finished on time
    if (spawned_ && !pty_.exited() && transcript_.empty() && adapter_) return 500;
    return -1;
  }
  bool answer_failed() const { return answer_failed_; }
  bool command_failed() const { return answer_when_ready_ && answer_failed_; }
  bool command_blocked() const { return command_blocked_; }
  void cancel_answer();

  // A message to send once the answer being delivered has landed: notes on
  // it, which the agent then reads right after the answer. Without an answer
  // in flight it goes after a short pause, for agents whose keys were written
  // at once. An answer that fails hands it back through take_after_answer().
  void send_after_answer(std::string text);
  std::string take_after_answer() { return std::exchange(after_answer_, {}); }

  // Writes a message in steps, each after the agent has redrawn from the one
  // before: an image path pasted on its own, then the text, then Enter.
  // claude attaches a pasted image asynchronously, and text or an Enter
  // arriving in the same burst overtook it: the text landed before the image,
  // and a quick Enter could send the message without it. Unlike an answer, a
  // message is never abandoned: a step with no visible effect is followed by
  // the next after a while, not dropped.
  struct Step {
    std::string bytes;
    int settle_ms = 120;  // least time before the next step
  };
  bool send_message(std::vector<Step> steps);
  bool message_sending() const { return !msg_steps_.empty(); }

  // Sends a composed message now. Text alone goes as one paste and an Enter;
  // with an image it goes through send_message(). While the agent is working
  // this is steering: claude takes it at its next tool call, codex at once.
  // `first`, when given, goes before the message and is given time to land:
  // an Esc that closes a panel which would otherwise take the typing.
  bool send_parts(const std::vector<MessagePart>& parts, std::string_view first = {});
  // The ids clients gave the messages it has taken, the latest of them: one
  // whose answer was lost on the way is sent again, and must not be typed
  // twice. Not handed to an updated daemon.
  bool took(std::string_view id) const {
    return !id.empty() && std::find(taken_ids_.begin(), taken_ids_.end(), id) != taken_ids_.end();
  }
  void take(std::string id) {
    if (id.empty()) return;
    if (taken_ids_.size() >= 64) taken_ids_.pop_front();
    taken_ids_.push_back(std::move(id));
  }
  // What was sent before the agent's transcript was found, oldest first: omp
  // and pi write theirs only once the first reply is complete, so until then
  // the chat has nothing else to show of the conversation. Cleared when the
  // transcript is linked; it holds the same turns.
  const std::vector<std::string>& sent_unlinked() const { return sent_unlinked_; }
  // When you last used it, unix seconds: started or resumed it, or sent it a
  // message. What the chat list orders by; what the agent does meanwhile
  // does not move it.
  int64_t used_at() const { return used_at_; }

  // Messages held until the agent has finished its turn (Alt+Enter), oldest
  // first. Kept here rather than in the pane so they go out while another
  // chat is on screen. One is sent per turn: the next waits until the agent
  // has worked on the last one and come back to its prompt.
  void enqueue(std::vector<MessagePart> parts) {
    queue_.push_back(std::move(parts));
    ++generation_;
  }
  const std::vector<std::vector<MessagePart>>& queued() const { return queue_; }
  // Takes the newest queued message back, for editing. Empty when none.
  std::vector<MessagePart> take_last_queued();

  Pty& pty() { return pty_; }
  Vt& vt() { return vt_; }
  const Vt& vt() const { return vt_; }
  const std::string& agent() const { return agent_; }
  const std::string& cwd() const { return cwd_; }
  const std::string& session_id() const { return session_id_; }
  const std::string& origin() const { return origin_; }
  bool forked() const { return forked_; }
  const std::string& transcript() const { return transcript_; }
  const Adapter* adapter() const { return adapter_; }
  // The adapter, or the defaults for a command mico has none for: what to ask
  // about the agent's screen and how it takes keys, whichever agent it is.
  const Adapter& driver() const;
  bool exited() const { return pty_.exited(); }
  // True while the agent appears active. Claude uses its visible working
  // footer, Codex its status line and its transcript's turns; other agents
  // use recent terminal output as a fallback.
  bool busy() const;
  // Moves whenever anything about the session a front end shows may have
  // changed: its screen, its status, its transcript, its queue.
  uint64_t generation() const { return generation_; }
  // Changes when work starts, even while this chat is not being drawn.
  uint64_t work_generation() const { return work_generation_; }
  // Live, idle, and showing a prompt that wants a keypress (trust dialog, y/n).
  bool needs_input() const;
  Status status() const;
  // True when this agent stopped working while you were looking at something
  // else. This is the signal that matters when several are running.
  bool unseen() const { return unseen_; }
  void mark_seen() { unseen_ = false; }
  std::string label() const;
  // What the agent is running in the background now — monitors, commands it
  // moved off its turn — from the lines it writes while this process runs:
  // what an earlier process left running went with it.
  const std::vector<BackgroundTask>& background() const { return bg_.running; }
  // The agent's task list as its transcript last set it; empty when it keeps
  // none. Read as the transcript grows and, for a chat picked up partway (a
  // resume, a reloaded daemon), from the end of what was there already.
  const TodoList& todo() const { return todo_; }
  // Who this is, for a crash report: "claude <id> in <folder>". Kept, so the
  // pointer outlives the call (see logs::doing()).
  const char* crumb();
  const std::string& start_error() const { return pty_.spawn_error(); }
  int exit_status() const { return pty_.exit_status(); }
  // The signal that ended it, or 0 when it exited on its own.
  int exit_signal() const { return pty_.exit_signal(); }

 private:
  void discover_transcript();
  void follow_turns();
  bool follow_background();
  void go_on_in(const std::string& id);
  bool read_background_progress();
  std::string find_task_output(const std::string& id);

  Pty pty_;
  Vt vt_;
  std::string agent_;
  std::string cwd_;
  std::string spawn_cwd_;  // before the agent's --cwd / --cd takes effect
  std::string session_id_;
  std::string origin_;
  bool forked_ = false;
  std::string transcript_;
  const Adapter* adapter_ = nullptr;
  // Cleanup is opt-in for an ordinary new chat. Explicit commands and
  // sessions restored across a daemon reload are conservatively kept.
  bool fresh_chat_ = false;
  int64_t started_at_ = 0;
  int64_t used_at_ = 0;
  int64_t last_probe_ = 0;
  int64_t last_output_ms_ = 0;
  bool was_working_ = false;
  uint64_t work_generation_ = 0;
  uint64_t generation_ = 0;
  // busy() and needs_input() read the screen, and a frame asks each a dozen
  // times: the answers are kept until the screen, the turn or the clock moves.
  mutable uint64_t input_gen_ = UINT64_MAX;
  mutable bool input_ = false;
  mutable uint64_t startup_gen_ = UINT64_MAX;
  mutable bool startup_prompt_ = false;
  mutable uint64_t busy_gen_ = UINT64_MAX;
  mutable int64_t busy_tick_ = -1, busy_out_ = -1;
  mutable bool busy_turn_ = false, busy_ = false;
  const uint64_t serial_ = next_serial();
  static uint64_t next_serial() {
    static uint64_t n = 0;
    return ++n;
  }
  bool was_exited_ = false;
  bool launch_held_ = false, raw_input_ = false, hibernating_ = false;
  int64_t viewed_ms_ = 0;
  int trust_tries_ = 0;
  int64_t starting_until_ms_ = 0;
  int64_t trust_next_ms_ = 0;
  bool unseen_ = false;
  // When work that stopped counts as a finished turn, if it stays stopped:
  // Claude's spinner blinks out between steps, and each blink is no answer.
  int64_t settle_at_ms_ = 0;
  static constexpr int64_t kSettleMs = 1200;
  // Codex's turns as its transcript records them: task_started, then
  // task_complete or turn_aborted. Read from what it appends, a line's head at
  // a time; a resumed chat's history counts for nothing, since it can end
  // mid-turn if codex was killed.
  bool turn_open_ = false;
  bool turns_from_end_ = false;
  std::string turn_file_;
  uint64_t turn_read_ = 0;
  std::string turn_head_;
  int64_t turn_poll_ms_ = 0;
  // Rollout files that already existed when this session started. Codex offers
  // no id flag, and an *already running* session in the same directory has a
  // fresh mtime and a matching cwd — so "newest matching file" would happily
  // attach to someone else's conversation.
  std::vector<std::string> preexisting_;
  std::string buf_;
  std::vector<std::string> argv_;
  std::vector<std::string> env_;
  bool spawned_ = false;
  std::vector<std::string> answer_steps_;
  size_t answer_step_ = 0;
  bool answer_when_ready_ = false;
  bool command_blocked_ = false;
  int menu_scroll_ = 0;
  int64_t answer_key_ms_ = 0;
  bool answer_feedback_ = false;
  bool answer_failed_ = false;
  std::string after_answer_;
  int64_t after_answer_ms_ = 0;  // not before this
  void flush_queue();
  // Called with the first key that reaches the agent.
  void delivering();
  // Until the first input is delivered: when it was spawned, and since when
  // its input box has been on screen with no dialog over it (0: not now).
  bool first_input_ = false;
  int64_t spawned_ms_ = 0;
  int64_t box_since_ms_ = 0;
  static constexpr int64_t kBoxSettleMs = 1000;
  static constexpr int64_t kFirstInputMaxMs = 10000;
  std::vector<std::vector<MessagePart>> queue_;
  bool queue_waiting_ = false;  // the last one sent has not visibly started a turn yet
  std::vector<std::string> sent_unlinked_;
  std::deque<std::string> taken_ids_;
  uint64_t queue_gen_ = 0;
  int64_t queue_sent_ms_ = 0;
  std::vector<Step> msg_steps_;
  size_t msg_step_ = 0;
  int64_t msg_key_ms_ = 0;
  bool msg_feedback_ = false;
  int last_w_ = 0, last_h_ = 0;
  std::string crumb_, crumb_id_;
  BackgroundTasks bg_;
  std::string bg_file_;   // the transcript being followed
  std::string continued_to_;  // the chat its last record hands on to
  bool continued_ = false;    // the file followed now is where the chat went on
  uint64_t bg_read_ = 0;  // how far
  std::string bg_line_;   // a line not yet ended
  bool bg_skip_ = false;  // the rest of a line too long to hold
  int64_t bg_poll_ms_ = 0;
  int64_t bg_progress_ms_ = 0;
  std::string bg_tasks_dir_;  // where Claude writes this session's task output
  TodoList todo_;
  std::string todo_file_;  // the transcript todo_ was read from
  // Finds the list as it stood at byte `upto` of the transcript, from the
  // records before it.
  void seed_todo(uint64_t upto);
};


}  // namespace mico
