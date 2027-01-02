#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/conversation.h"
#include "core/workspace.h"
#include "core/work.h"

// mico's state protocol: one client's view of a Workspace, as messages. It
// carries state, not frames, so a client draws it however it likes — a web
// page, another program. Transport-agnostic: whatever carries the messages
// feeds receive() and sends what poll() returns, one JSON object each.
//
// Server to client:
//   hello      {protocol, run, adapters: [{id, name,           first, once
//               chips: [{key, label}]}]}
//               run: this daemon process, so that a client back after a
//               while knows whether the keys it holds still name the same
//               agents: they are given out anew by each
//               chips: the state fields the agent reports (model,
//               effort…), there before its first turn has said any
//   pong                                                     answers ping
//   folders    {folders: [{path, name, subs: [{name, path}],   whenever the
//               chats: [{agent, id, path, title, cwd, mtime,    listing changed
//               bytes, sub, archived, parent?}]}]}
//               parent: a subagent's run, and the transcript of the session
//               that started it; the terminal's list leaves these out
//               subs[].name is a path, "web/api" for "api" inside "web",
//               listed each after what it is in; a chat's sub is the
//               one it is in, a chat of "web/api" being in "web" too
//   agents     {agents: [{key, agent, title, cwd, session_id,  whenever a running
//               transcript, status, used_at, archived,           agent changed
//               queued: [text]}]}
//               status: "working" | "idle" | "waiting" | "exited"
//               used_at: when you last started it or sent it a message, unix
//               seconds: what the terminal's list orders running chats by
//               archived: the chat is put away; a client hides the row once
//               the agent has exited, as the listing hides its stored row
//               background: [{id, kind, what, at, started_ms, expires_ms,
//                 last_event, last_event_ms, events, percent?, done?, total?, eta_s?}]
//               permission: {title: [text], question, options: [text],
//               details: [text], disabled: [bool], cursor, amend, plan},
//               only while the agent shows a permission dialog or a plan
//               to approve: what a client answers with answer_permission
//   chat       {path, events: [event], where: "tail"|"older"|"newer",
//               start: bool, more?: true}                      start: nothing older
//               more: a tail whose window goes on, sent at once after it
//               as "older": the latest events first, to show while the
//               rest is on its way
//   chat_state {path, state: {key: value}, waiting: [id],      when it changed
//               optional: [id], running: [id], held: [text]}
//   result     {rid, ok, error?, key?, retry?: true}           answers a command
//               retry: refused only for now (the agent is still taking the
//               last message, or has not started), so worth sending again
//   chip_choices {rid, key, field, title, choices: [{label,     answers
//               detail?, hint?, id, checked}]}                 chip_choices
//               the values a client can set the field to; empty when
//               only the agent's own screen can change it
//   error      {message}
//   image      {path, at, off, media, data, w?, h?, preview?}  answers `image`
//   file_image {path, file, media, data, w?, h?, preview? | error}
//                                                            answers `file_image`
//               preview: true when `data` is a smaller copy made for
//               max_w by max_h; w, h: the original's size in pixels,
//               when it is known
//   diagram    {id, rows | error}  answers `diagram`: rows of [text, ink, cells?]
//               runs, ink "t" text, "l" line, "b" box, "h" title. Non-ASCII
//               text and titles include their width in terminal cells.
//   math       {id, items: [{w, h, depth, data} | {error}]}  answers `math`, an item
//               each: data is a base64 PNG as opaque as the ink, w by h
//               pixels, the last `depth` rows below the text's baseline
//   work_state {path, items: [{id, kind, title, status, at, info, path, key}],
//               supports_btw, selected, output?}              work panel snapshot
//   todos      {path, tasks: [{line, mark, text, section,     while followed: when
//               indent, done}]}                                asked, and as they change
//               a folder's notes/TODO.md, whoever writes it; no tasks where
//               there is no such file. line and mark name a task in todo_done
//   event: {k, at, text?, name?, summary?, detail?, tool?, ok?}
//     k: "user" | "assistant" | "thinking" | "tool_call" | "tool_result" |
//        "task" | "question" | "turn_end" | "notice" | "queue_add" |
//        "queue_take" | "chart" | "image" | "meta"
//     at: byte offset of the transcript line it came from; stable for the life
//         of the file, unlike line numbers
//     tool: a call's id as 16 hex digits, which links a result to its call
//
// Client to server (rid, when given, comes back on the result):
//   ping                              check that the client can receive replies
//   open   {path}                      a stored or running chat: its tail, then
//                                      what is appended as it grows
//   older  {path}                      the next slab of history before the window
//   close  {path}                      stop following it
//   image  {path, at, off, len,        the picture of an "image" event, named by
//           max_w?, max_h?}            its summary "media off len" and its `at`:
//                                      answered by image {path, at, off, media, data}
//                                      (data is base64). With max_w and max_h, the
//                                      pixels it is shown in, a smaller copy that
//                                      fits them comes when one can be made and
//                                      is worth it: later than other answers,
//                                      being made off the loop. Without them, the
//                                      original
//   file_image {path, file,            a picture file the chat's text points
//               max_w?, max_h?}        at: file_image {path, file, media, data}
//                                      or {path, file, error}
//   diagram {id, text, cols}           a ```mermaid block's source (a flowchart,
//                                      state or sequence diagram), drawn as the
//                                      terminal draws it, at most `cols` wide, or
//                                      wider when it cannot fit: answered by
//                                      diagram {id, rows} or {id, error}
//   math {id, em, scale,               equations as LaTeX, without the $ around
//         items: [{tex, display}]}     them, drawn `em` CSS pixels to the em at
//                                      `scale` pixels to each, at most kMaxMath of
//                                      them: answered by math {id, items}
//   start  {rid, agent, cwd}           an agent mico has an adapter for, in a
//                                      tracked folder
//   resume {rid, agent, id, fork}      a stored chat
//   stop   {rid, key}
//   rename {rid, agent, id, title}     mico's own name for a chat, over the
//                                      agent's title; "" clears it
//   archive {rid, agent, id, on}       put a chat away (on) or bring it back.
//                                      Archiving stops the chat's agent when
//                                      it is idle; mid-turn it is refused
//   send   {rid, key, text, images?,   a message to a running agent; images:
//           id?}                       base64 PNG, JPEG, GIF or WebP, at most
//                                      kMaxImages, attached ahead of the text.
//                                      id: the client's own name for the message.
//                                      One the agent already has is answered ok
//                                      and not sent again, so a client that lost
//                                      the answer can repeat it
//   answer_permission {rid, key, index, note?}
//                                      choice `index` of the dialog the agent
//                                      shows; `note` goes where it has room
//   answer {rid, key, tool, chosen}    the question card whose call is `tool`
//                                      (a waiting id from chat_state): `chosen`
//                                      lists, per question, the option
//                                      indexes picked, [[1], [0, 2]]
//   interrupt {rid, key}               Esc to the agent: stop what it is doing
//   work {path, item, open}            subscribe to the selected work's detail
//   btw {rid, key, text?, action?}     side question; action: previous|next|close
//   todos {path, open}                 follow the todos of a folder or sub-project,
//                                      by its path in `folders`, or stop
//   todo_add {rid, path, text,         one more, after the last of `section`, or of
//             section?}                the list's first; the first makes the file
//   todo_done {rid, path, line, mark,  tick a task (on) or untick it; refused when
//              on}                     that line has changed since it was sent
//   chip_choices {rid, key, field}     what state field `field` (a chat_state
//                                      key: model, effort…) can be set to
//   chip_set {rid, key, field, id}     set it to the choice whose id is `id`
namespace mico::api {

inline constexpr int kProtocol = 1;
// Pictures one `send` may carry.
inline constexpr size_t kMaxImages = 8;

// Equations one `math` may carry.
inline constexpr size_t kMaxMath = 64;

// A drawn ```mermaid block, as rows of runs of one ink: 't' text, 'l' line,
// 'b' box, 'h' title. One in a colour names it after its ink: "b danger".
struct DiagramRun {
  std::string text;
  char ink = 't';
  std::string_view role = {};  // primary, danger… (static storage), or none
};
using DiagramRows = std::vector<std::vector<DiagramRun>>;
// Draws `src` at most `cols` wide; false when it is not a kind drawn, does
// not parse, or does not fit. The drawing lives in a layer above this one.
using DrawDiagram = std::function<bool(std::string_view src, int cols, DiagramRows& rows)>;

struct MathSource {
  std::string tex;
  bool display = false;
};
// An equation drawn for a page: `data` a base64 PNG, w by h pixels, `depth` of
// them below the baseline; empty when it cannot be drawn.
struct MathPicture {
  int w = 0, h = 0, depth = 0;
  std::string data;
};
// Those of one ask, in its order. As with Preview below, `done` turns true once
// they are all there.
struct MathSheet {
  std::vector<MathPicture> items;
  std::atomic<bool> done{false};
};
// Starts on `items`, at `em` CSS pixels to the em and `scale` pixels to each. In a
// layer beside this one, and off the loop: dozens take a while.
using DrawMath =
    std::function<std::shared_ptr<const MathSheet>(std::vector<MathSource> items, float em, float scale)>;

// A picture made smaller for where a client shows it, off the loop. `done`
// turns true once the rest is filled in; nothing is written after that.
struct Preview {
  std::string media, data;  // `data` is base64; empty when the original is to go
  int w = 0, h = 0;         // the original's size in pixels, 0 when not known
  std::atomic<bool> done{false};
};
// Starts on the picture whose encoded bytes, or their base64, are `data`, to be
// shown within max_w by max_h pixels. The caller looks at `done` on its polls;
// whoever makes it sees that one comes. Made in a layer beside this one.
using MakePreview =
    std::function<std::shared_ptr<const Preview>(std::string_view data, bool base64, int max_w, int max_h)>;

class Client {
 public:
  explicit Client(Workspace& ws);
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Handles one message from the client. Its answer, if any, goes out with
  // the next poll().
  void receive(std::string_view message);
  // Appends a message for each thing that changed since the last call, and
  // the answers to what was received, in order.
  void poll(std::vector<std::string>& out);
  // Optional transport backpressure. Called once per new outgoing message,
  // including replies waiting for poll(). False means the connection is lost.
  void set_output_check(std::function<bool(size_t)> check) { output_check_ = std::move(check); }
  // How `diagram` asks are drawn; without it they are answered as not drawn.
  void set_diagram_drawer(DrawDiagram draw) { draw_diagram_ = std::move(draw); }
  // How `math` is drawn; without it every equation is answered as not drawn.
  void set_math_drawer(DrawMath draw) { draw_math_ = std::move(draw); }
  // How pictures are made smaller; without it the originals go.
  void set_preview_maker(MakePreview make) { make_preview_ = std::move(make); }

 private:
  struct Chat {
    std::unique_ptr<Conversation> conv;
    std::string facts;  // the chat_state last sent
    WorkSet work;
    std::string work_selected, work_sent;
    bool work_open = false;
    int64_t work_polled_ms = 0;
  };

  // A picture a client asked for: in the transcript, or in a file of its own.
  struct Picture {
    std::string path, file;  // `file` empty: in the transcript, at the below
    uint64_t at = 0, off = 0, len = 0;
    int max_w = 0, max_h = 0;  // 0: the original
  };

  void follow_todos(const std::string& path, bool on);
  void todo_add(std::string_view rid, const std::string& path, const std::string& text,
                const std::optional<std::string>& section);
  void todo_done(std::string_view rid, const std::string& path, int line, const std::string& mark, bool on);
  void send_todos(std::vector<std::string>& out);
  void open_chat(const std::string& path);
  void older(const std::string& path);
  // `made`: the smaller copy, once there is one (or it is known there is not).
  void image(const Picture& p, const Preview* made = nullptr);
  void file_image(const Picture& p, const Preview* made = nullptr);
  // Has a smaller copy made of `data`, when `p` asks for one. True when it is
  // to be waited for; else `made` is the copy when there is one already.
  bool preview_first(const Picture& p, std::string_view data, bool base64, std::shared_ptr<const Preview>& made);
  void send_picture(const Picture& p, std::string_view media, std::string_view data, const Preview* made);
  void diagram(const std::string& id, std::string_view src, int cols);
  void math(const std::string& id, std::string_view items, float em, float scale);
  void send_math(const std::string& id, const MathSheet& sheet);
  void start(std::string_view rid, const std::string& agent, const std::string& cwd);
  void resume(std::string_view rid, const std::string& agent, const std::string& id, bool fork);
  void stop(std::string_view rid, uint64_t key);
  void rename(std::string_view rid, const std::string& agent, const std::string& id, const std::string& title);
  void archive(std::string_view rid, const std::string& agent, const std::string& id, bool on);
  void send(std::string_view rid, uint64_t key, const std::string& text,
            const std::vector<std::string_view>& images, const std::string& id);
  void answer_permission(std::string_view rid, uint64_t key, int index, const std::string& note);
  void answer_question(std::string_view rid, uint64_t key, const std::string& tool, std::string_view chosen);
  void interrupt(std::string_view rid, uint64_t key);
  void send_chip_choices(std::string_view rid, uint64_t key, const std::string& field);
  void set_chip(std::string_view rid, uint64_t key, const std::string& field, const std::string& id);
  // What a running agent's chips show: its open chat's state, else the fields
  // its adapter declares before the first turn.
  SessionState state_of(const LiveSession& s) const;
  void result(std::string_view rid, bool ok, std::string_view error = {}, uint64_t key = 0, bool retry = false);
  void error(std::string_view message);

  // The adapter a chat at `path` is read with, or null when the path is no
  // chat the workspace knows: a client never names an arbitrary file.
  const Adapter* chat_adapter(const std::string& path) const;
  LiveSession* session(uint64_t key) const;
  // Whether a chat the listings name — stored, or running — is `id` of `agent`.
  bool known_chat(const std::string& agent, const std::string& id) const;
  bool tracked_dir(const std::string& dir) const;
  // Whether the listing names `dir` itself: what is written goes nowhere else.
  bool listed_dir(const std::string& dir) const;

  void send_folders(std::vector<std::string>& out);
  void send_agents(std::vector<std::string>& out);
  // Events [from, to) of a chat's window. `more`: a tail whose window goes
  // on in an "older" message straight after.
  void send_events(const std::string& path, Chat& chat, size_t from, size_t to, std::string_view where,
                   std::vector<std::string>& out, bool more = false);
  // The window, as an opening sends it: the latest events, then the rest.
  void send_tail(const std::string& path, Chat& chat, std::vector<std::string>& out);
  void send_facts(const std::string& path, Chat& chat, std::vector<std::string>& out);
  void send_work(const std::string& path, Chat& chat, std::vector<std::string>& out);
  void btw(std::string_view rid, uint64_t key, const std::string& text, const std::string& action);

  Workspace& ws_;
  std::function<bool(size_t)> output_check_;
  void emit(std::vector<std::string>& out, std::string message) {
    if (!output_check_ || output_check_(message.size())) out.push_back(std::move(message));
  }
  std::vector<std::string> queued_;  // answers and chats opened, for the next poll
  struct PendingChoice { std::string rid, field, value; };
  std::map<uint64_t, PendingChoice> pending_choices_;
  bool hello_ = false;
  uint64_t store_seen_ = 0;
  uint64_t agents_seen_ = 0;
  std::string agents_sent_;
  std::map<std::string, Chat> chats_;
  std::map<std::string, std::string> todos_;  // folder followed -> the message last sent
  int64_t todos_polled_ms_ = 0;               // 0: look at the next poll
  DrawDiagram draw_diagram_;
  DrawMath draw_math_;
  MakePreview make_preview_;
  struct PendingMath { std::string id; std::shared_ptr<const MathSheet> sheet; };
  std::vector<PendingMath> pending_maths_;  // being drawn
  struct PendingPicture { Picture ask; std::shared_ptr<const Preview> made; };
  std::vector<PendingPicture> pending_pictures_;
};

}  // namespace mico::api
