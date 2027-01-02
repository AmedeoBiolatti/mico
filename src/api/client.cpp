#include "api/client.h"

#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "adapters/adapters.h"
#include "adapters/screen.h"
#include "base/json.h"
#include "base/json_write.h"
#include "base/text.h"
#include "core/answers.h"
#include "core/chips.h"
#include "core/clipboard.h"
#include "core/images.h"
#include "core/notes.h"
#include "base/base64.h"

namespace mico::api {
namespace {

// A window's first read and each read of older history: about a screen of
// chat, without reading a long transcript whole.
constexpr size_t kChunkLines = 512;
constexpr size_t kTailEvents = 200;
// What an opening sends first: about a phone's screen of the latest events.
// The rest of the window follows in a message of its own, so the end of the
// chat shows while the rest is on its way.
constexpr size_t kFirstEvents = 40;
// The largest side of a picture made smaller for a client, in pixels.
constexpr int kMaxPreview = 4096;

// The window read afresh at the end of the file, back to about a screen.
void fill_tail(Conversation& conv) {
  conv.reanchor(conv.file().line_count());
  while (conv.events().size() < kTailEvents) {
    const size_t from = conv.parsed_from();
    if (conv.grow_backwards(kChunkLines) == 0 && conv.parsed_from() == from) break;
  }
  conv.replay_facts();
}

const char* kind_name(EventKind k) {
  switch (k) {
    case EventKind::Meta: return "meta";
    case EventKind::User: return "user";
    case EventKind::Assistant: return "assistant";
    case EventKind::Thinking: return "thinking";
    case EventKind::ToolCall: return "tool_call";
    case EventKind::ToolResult: return "tool_result";
    case EventKind::TaskStatus: return "task";
    case EventKind::Question: return "question";
    case EventKind::TurnEnd: return "turn_end";
    case EventKind::Notice: return "notice";
    case EventKind::QueueAdd: return "queue_add";
    case EventKind::QueueTake: return "queue_take";
    case EventKind::Chart: return "chart";
    case EventKind::Image: return "image";
    case EventKind::Peer: return "peer";
    case EventKind::Todo: return "todo";
  }
  return "meta";
}

const char* status_name(LiveSession::Status s) {
  switch (s) {
    case LiveSession::Status::Working: return "working";
    case LiveSession::Status::Idle: return "idle";
    case LiveSession::Status::Waiting: return "waiting";
    case LiveSession::Status::Exited: return "exited";
  }
  return "idle";
}

// A chip choice a client can carry out; the rest need the agent's own screen
// (its picker) or the terminal's clipboard.
bool remote_choice(const ChipChoice& c) {
  return c.enabled && (c.action.starts_with("chipset:") || c.action.starts_with("chipsteps:") ||
                       c.action.starts_with("chipmode:"));
}

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

// This daemon process, for `hello`. One updated in place keeps its pid but
// gives its agents new keys, so the time it began is part of the name.
const std::string& run_name() {
  static const std::string name =
      std::to_string(getpid()) + "-" +
      std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
  return name;
}

// How often the todos a client follows are read again, for what others wrote.
constexpr int64_t kTodosMs = 1000;
// The longest todo a client may add, in bytes: it is a line in a list.
constexpr size_t kMaxTodo = 4000;

// A task's line as a client names it back: a hash (FNV-1a), since the line
// itself may hold bytes that JSON cannot carry unchanged.
uint64_t mark_of(const notes::Task& t) {
  uint64_t h = 14695981039346656037ull;
  for (const char c : t.raw) h = (h ^ uint8_t(c)) * 1099511628211ull;
  return h;
}
std::string mark_text(const notes::Task& t) {
  char buf[17];
  snprintf(buf, sizeof buf, "%016llx", (unsigned long long)mark_of(t));
  return buf;
}

std::string text_of(const js::Value& v) {
  std::string s;
  if (v.is_string()) js::unescape_append(v.body(), s);
  return s;
}

}  // namespace

Client::Client(Workspace& ws) : ws_(ws) {}
Client::~Client() = default;

void Client::receive(std::string_view message) {
  std::string type, path, rid, agent, cwd, id, text;
  uint64_t key = 0;
  int index = -1, cols = 0, max_w = 0, max_h = 0;
  std::string tool, note, file, item, action, title, field, mark;
  std::optional<std::string> section;
  int line = -1;
  bool panel_open = false, on = false;
  uint64_t at = 0, off = 0, len = 0;
  std::string_view chosen, items;
  double em = 0, scale = 1;
  std::vector<std::string_view> images;
  bool fork = false;
  bool object = false;
  js::scan_object(message, [&](std::string_view k, const js::Value& v) {
    object = true;
    if (k == "type") type = text_of(v);
    else if (k == "path") path = text_of(v);
    else if (k == "rid") rid = v.is_string() ? text_of(v) : std::string(v.raw);
    else if (k == "agent") agent = text_of(v);
    else if (k == "cwd") cwd = text_of(v);
    else if (k == "id") id = text_of(v);
    else if (k == "text") text = text_of(v);
    else if (k == "item") item = text_of(v);
    else if (k == "action") action = text_of(v);
    else if (k == "open") panel_open = v.is_true();
    else if (k == "on") on = v.is_true();
    else if (k == "title") title = text_of(v);
    else if (k == "field") field = text_of(v);
    else if (k == "key") key = std::strtoull(std::string(v.is_string() ? v.body() : v.raw).c_str(), nullptr, 10);
    else if (k == "fork") fork = v.is_true();
    else if (k == "index" && v.type == js::Type::Number) index = std::atoi(std::string(v.raw).c_str());
    else if (k == "cols" && v.type == js::Type::Number) cols = std::atoi(std::string(v.raw).c_str());
    else if ((k == "max_w" || k == "max_h") && v.type == js::Type::Number)
      (k == "max_w" ? max_w : max_h) = std::clamp(std::atoi(std::string(v.raw).c_str()), 0, kMaxPreview);
    else if ((k == "em" || k == "scale") && v.type == js::Type::Number)
      (k == "em" ? em : scale) = std::atof(std::string(v.raw).c_str());
    else if (k == "items" && v.is_array()) items = v.raw;
    else if (k == "file") file = text_of(v);
    else if (k == "at" || k == "off" || k == "len")
      (k == "at" ? at : k == "off" ? off : len) = std::strtoull(std::string(v.raw).c_str(), nullptr, 10);
    else if (k == "note") note = text_of(v);
    else if (k == "section" && v.is_string()) section = text_of(v);
    else if (k == "mark") mark = text_of(v);
    else if (k == "line" && v.type == js::Type::Number) line = std::atoi(std::string(v.raw).c_str());
    else if (k == "tool") tool = text_of(v);
    else if (k == "chosen" && v.is_array()) chosen = v.raw;
    else if (k == "images" && v.is_array())
      js::scan_array(v.raw, [&](const js::Value& e) {
        images.push_back(e.is_string() ? e.body() : std::string_view{});
        return true;
      });
    return true;
  });
  if (!object) return error("a message is a JSON object");
  if (type == "ping") {
    emit(queued_, R"({"type":"pong"})");
    return;
  }
  if (type == "open") return open_chat(path);
  if (type == "older") return older(path);
  if (type == "close") {
    chats_.erase(path);
    std::erase_if(pending_pictures_, [&](const PendingPicture& p) { return p.ask.path == path; });
    return;
  }
  if (type == "image") return image(Picture{path, {}, at, off, len, max_w, max_h});
  if (type == "file_image") return file_image(Picture{path, file, 0, 0, 0, max_w, max_h});
  if (type == "diagram") return diagram(id, text, cols);
  if (type == "math") return math(id, items, float(std::clamp(em, 4.0, 200.0)), float(std::clamp(scale, 0.5, 4.0)));
  if (type == "start") return start(rid, agent, cwd);
  if (type == "resume") return resume(rid, agent, id, fork);
  if (type == "stop") return stop(rid, key);
  if (type == "rename") return rename(rid, agent, id, title);
  if (type == "archive") return archive(rid, agent, id, on);
  if (type == "send") return send(rid, key, text, images, id);
  if (type == "answer_permission") return answer_permission(rid, key, index, note);
  if (type == "answer") return answer_question(rid, key, tool, chosen);
  if (type == "interrupt") return interrupt(rid, key);
  if (type == "btw") return btw(rid, key, text, action);
  if (type == "todos") return follow_todos(path, panel_open);
  if (type == "todo_add") return todo_add(rid, path, text, section);
  if (type == "todo_done") return todo_done(rid, path, line, mark, on);
  if (type == "chip_choices") return send_chip_choices(rid, key, field);
  if (type == "chip_set") return set_chip(rid, key, field, id);
  if (type == "work") {
    auto it = chats_.find(path);
    if (it == chats_.end()) return error("not open: " + path);
    it->second.work_selected = item;
    it->second.work_open = panel_open;
    it->second.work_sent.clear();
    return;
  }
  error("unknown message type: " + type);
}

void Client::poll(std::vector<std::string>& out) {
  if (!hello_) {
    hello_ = true;
    std::string m;
    jw::Writer w(m);
    w.begin_object().field("type", "hello").field("protocol", kProtocol).field("run", run_name());
    // The agents a client can start, as menus name them.
    w.key("adapters").begin_array();
    for (const Adapter* a : all_adapters()) {
      w.begin_object().field("id", a->id()).field("name", a->name());
      SessionState seeded;
      a->seed_state(seeded);
      w.key("chips").begin_array();
      for (const auto& f : seeded.fields) w.begin_object().field("key", f.key).field("label", f.label).end_object();
      w.end_array().end_object();
    }
    w.end_array().end_object();
    emit(out, std::move(m));
  }
  if (ws_.store().version() != store_seen_) send_folders(out);
  std::erase_if(pending_choices_, [&](const auto& entry) {
    const auto& [key, choice] = entry;
    LiveSession* s = session(key);
    if (s && !s->exited() && s->answer_sending()) return false;
    if (!s || s->exited() || s->command_failed() || s->answer_failed()) {
      result(choice.rid, false, "Setting unconfirmed. Check the agent terminal.");
    } else {
      if (auto it = chats_.find(s->transcript()); it != chats_.end() && !choice.field.empty())
        it->second.conv->state().set(choice.field, choice.field, choice.value);
      result(choice.rid, true, {}, key);
    }
    return true;
  });
  std::erase_if(pending_maths_, [&](const PendingMath& p) {
    if (!p.sheet->done.load(std::memory_order_acquire)) return false;
    send_math(p.id, *p.sheet);
    return true;
  });
  // Pictures made smaller since. Where none could be, the original goes.
  std::vector<PendingPicture> made;
  for (size_t i = 0; i < pending_pictures_.size();) {
    if (!pending_pictures_[i].made->done.load(std::memory_order_acquire)) { i++; continue; }
    made.push_back(std::move(pending_pictures_[i]));
    pending_pictures_.erase(pending_pictures_.begin() + long(i));
  }
  for (const PendingPicture& p : made) {
    if (!p.made->data.empty()) send_picture(p.ask, p.made->media, p.made->data, p.made.get());
    else if (p.ask.file.empty()) image(p.ask, p.made.get());
    else file_image(p.ask, p.made.get());
  }
  for (const auto& s : ws_.live())
    if (!s->transcript().empty() && chats_.contains(s->transcript())) s->mark_viewed();
  send_agents(out);
  for (auto& m : queued_) out.push_back(std::move(m));
  queued_.clear();
  send_todos(out);
  for (auto& [path, chat] : chats_) {
    Conversation& conv = *chat.conv;
    if (conv.refresh()) {
      if (conv.take_rewound()) {
        // The agent dropped turns already sent: the tail again, without them.
        fill_tail(conv);
        send_tail(path, chat, out);
      } else {
        const size_t before = conv.events().size();
        const size_t added = conv.grow_forwards();
        if (added) send_events(path, chat, before, before + added, "newer", out);
      }
    }
    send_facts(path, chat, out);
    send_work(path, chat, out);
  }
}

// ------------------------------------------------------------------- chats

const Adapter* Client::chat_adapter(const std::string& path) const {
  if (path.empty()) return nullptr;
  for (const auto& s : ws_.live())
    if (s->transcript() == path) return s->adapter();
  for (const auto& p : ws_.store().projects())
    for (const auto& s : p.sessions)
      if (s.path == path) return adapter_for(s.agent);
  return nullptr;
}

void Client::open_chat(const std::string& path) {
  const Adapter* adapter = chat_adapter(path);
  if (!adapter) return error("no chat at " + path);
  for (const auto& s : ws_.live()) {
    if (s->transcript() != path || !s->sleeping()) continue;
    ws_.continue_session(s->agent(), s->session_id(), s->cwd(), false);
    break;
  }
  Chat& chat = chats_[path];
  chat.conv = std::make_unique<Conversation>();
  chat.facts.clear();
  chat.work_sent.clear();
  Conversation& conv = *chat.conv;
  if (!conv.open(path, adapter)) {
    chats_.erase(path);
    return error("cannot read " + path);
  }
  fill_tail(conv);
  send_tail(path, chat, queued_);
  send_facts(path, chat, queued_);
}

void Client::send_tail(const std::string& path, Chat& chat, std::vector<std::string>& out) {
  const auto& ev = chat.conv->events();
  const size_t n = ev.size();
  // Where the latest part starts: a turn or a reply, at or before the last
  // kFirstEvents, and never between a call and its result, which a client
  // draws together.
  size_t cut = 0;
  for (size_t i = n > kFirstEvents ? n - kFirstEvents + 1 : 0; i-- > 1 && !cut;) {
    if (ev[i].kind != EventKind::User && ev[i].kind != EventKind::Assistant) continue;
    bool split = false;
    for (size_t r = i; r < n && !split; r++) {
      if (ev[r].kind != EventKind::ToolResult || !ev[r].tool_id) continue;
      for (size_t c = 0; c < i && !split; c++)
        split = ev[c].kind == EventKind::ToolCall && ev[c].tool_id == ev[r].tool_id;
    }
    if (!split) cut = i;
  }
  if (!cut) return send_events(path, chat, 0, n, "tail", out);
  send_events(path, chat, cut, n, "tail", out, true);
  send_events(path, chat, 0, cut, "older", out);
}

void Client::send_work(const std::string& path, Chat& chat, std::vector<std::string>& out) {
  const int64_t now = now_ms();
  if (!chat.work_sent.empty() && now - chat.work_polled_ms < 500) return;
  chat.work_polled_ms = now;
  const LiveSession* live = nullptr;
  for (const auto& s : ws_.live()) if (s->transcript() == path) { live = s.get(); break; }
  chat.work.refresh(*chat.conv, live, ws_, chat.work_sent.empty());
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "work_state").field("path", path)
      .field("supports_btw", chat.work.supports_btw()).key("items").begin_array();
  for (const auto& i : chat.work.items())
    w.begin_object().field("id", i.id).field("kind", i.kind).field("title", i.title)
        .field("status", i.status).field("at", i.at).field("info", i.info)
        .field("path", i.path).field("key", i.key).end_object();
  w.end_array().field("selected", chat.work_selected);
  if (chat.work_open) if (const WorkItem* i = chat.work.find(chat.work_selected))
    w.field("output", chat.work.detail(*i, *chat.conv));
  w.end_object();
  if (m == chat.work_sent) return;
  chat.work_sent = m;
  emit(out, std::move(m));
}

void Client::btw(std::string_view rid, uint64_t key, const std::string& text, const std::string& action) {
  LiveSession* s = session(key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  if (!text.empty()) {
    const std::string error = ws_.ask_side_question(*s, text);
    return result(rid, error.empty(), error, key);
  }
  if (action != "clear") return result(rid, false, "unknown side question action");
  if (!Workspace::side_thread(*s) || s->session_id().empty()) return result(rid, false, "this chat has no side thread");
  ws_.side_threads().clear(s->agent(), s->session_id());
  result(rid, true, {}, key);
}

bool Client::preview_first(const Picture& p, std::string_view data, bool base64,
                           std::shared_ptr<const Preview>& made) {
  if (!make_preview_ || p.max_w <= 0 || p.max_h <= 0) return false;
  made = make_preview_(data, base64, p.max_w, p.max_h);
  if (!made || made->done.load(std::memory_order_acquire)) return false;
  pending_pictures_.push_back(PendingPicture{p, std::move(made)});
  return true;
}

void Client::send_picture(const Picture& p, std::string_view media, std::string_view data, const Preview* made) {
  const bool preview = made && !made->data.empty();
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", p.file.empty() ? "image" : "file_image").field("path", p.path);
  if (p.file.empty()) w.field("at", p.at).field("off", p.off);
  else w.field("file", p.file);
  if (made && made->w > 0) w.field("w", made->w).field("h", made->h);
  if (preview) w.field("preview", true);
  w.field("media", preview ? std::string_view(made->media) : media);
  w.field("data", preview ? std::string_view(made->data) : data).end_object();
  emit(queued_, std::move(m));
}

// A picture a chat holds, sent when the page asks: found in the line at byte
// `at`, as the images of that line list it, never by a client's own offsets.
void Client::image(const Picture& p, const Preview* made) {
  auto it = chats_.find(p.path);
  if (it == chats_.end()) return error("not open: " + p.path);
  const Conversation& conv = *it->second.conv;
  const size_t n = conv.file().line_count();
  size_t i = n ? conv.file().line_at_byte(size_t(p.at)) : 0;
  if (i < n && conv.file().line_offset(i) != p.at && i > 0 && conv.file().line_offset(i - 1) == p.at) i--;
  if (i >= n || conv.file().line_offset(i) != p.at) return;
  const std::string_view line = conv.file().line(i);
  for (const LineImage& im : line_images(line)) {
    if (im.at != p.off || im.len != p.len || im.at + im.len > line.size()) continue;
    std::string_view data = line.substr(im.at, im.len);
    // A picture kept in a file of its own goes as its base64, like any other.
    std::string kept;
    if (data.starts_with("blob:")) {
      std::string bytes;
      if (!conv.adapter() || !conv.adapter()->image_blob(data, bytes)) return;
      kept.reserve(bytes.size() * 4 / 3 + 4);
      base64_append(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), kept);
      if (!kept.empty()) data = kept;
    }
    std::shared_ptr<const Preview> ready;
    if (!made) {
      if (preview_first(p, data, true, ready)) return;
      made = ready.get();
    }
    return send_picture(p, im.media, data, made);
  }
}

// Lay out a ```mermaid block on the terminal's grid. Try the page width
// first, then a wider drawing the browser can scroll sideways.
void Client::diagram(const std::string& id, std::string_view src, int cols) {
  constexpr size_t kMaxSource = 64u << 10;
  constexpr int kNarrowest = 20, kWidest = 160;
  cols = std::clamp(cols, kNarrowest, kWidest);
  DiagramRows rows;
  const auto draw = [&](int width) {
    rows.clear();
    return draw_diagram_(src, width, rows);
  };
  const bool drawn = draw_diagram_ && src.size() <= kMaxSource && (draw(cols) || (cols < kWidest && draw(kWidest)));
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "diagram").field("id", id);
  if (!drawn) {
    w.field("error", "not drawn").end_object();
  } else {
    w.key("rows").begin_array();
    for (const auto& row : rows) {
      w.begin_array();
      for (const DiagramRun& run : row) {
        std::string ink(1, run.ink);
        if (!run.role.empty()) ink += ' ', ink += run.role;
        w.begin_array().str(run.text).str(ink);
        // A browser can't infer the cell count of wide or joined glyphs
        // from the string length. Lines and boxes are one cell per symbol.
        if (run.ink == 't' || run.ink == 'h') {
          const int cells = text::str_width(run.text);
          if (cells != int(run.text.size())) w.num(cells);
        }
        w.end_array();
      }
      w.end_array();
    }
    w.end_array().end_object();
  }
  emit(queued_, std::move(m));
}

// Equations, set as the terminal sets them: answered once they are all drawn.
void Client::math(const std::string& id, std::string_view items, float em, float scale) {
  std::vector<MathSource> ask;
  js::scan_array(items, [&](const js::Value& item) {
    MathSource& src = ask.emplace_back();
    js::scan_object(item.raw, [&](std::string_view k, const js::Value& v) {
      if (k == "tex") src.tex = text_of(v);
      else if (k == "display") src.display = v.is_true();
      return true;
    });
    return ask.size() < kMaxMath;
  });
  if (draw_math_) {
    pending_maths_.push_back({id, draw_math_(std::move(ask), em, scale)});
  } else {
    MathSheet none;
    none.items.resize(ask.size());
    send_math(id, none);
  }
}

void Client::send_math(const std::string& id, const MathSheet& sheet) {
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "math").field("id", id).key("items").begin_array();
  for (const MathPicture& p : sheet.items) {
    w.begin_object();
    if (p.data.empty()) w.field("error", "not drawn");
    else w.field("w", p.w).field("h", p.h).field("depth", p.depth).field("data", p.data);
    w.end_object();
  }
  w.end_array().end_object();
  emit(queued_, std::move(m));
}

// A picture file an assistant's markdown points at: only a real image of a
// sensible size, by its bytes and not its name.
void Client::file_image(const Picture& p, const Preview* made) {
  const std::string& file = p.file;
  const auto fail = [&](const char* why) {
    std::string m;
    jw::Writer w(m);
    w.begin_object().field("type", "file_image").field("path", p.path).field("file", file);
    w.field("error", why).end_object();
    emit(queued_, std::move(m));
  };
  if (!chats_.count(p.path)) return error("not open: " + p.path);
  if (file.empty() || file[0] != '/' || file.find("/../") != std::string::npos || file.ends_with("/..")) return fail("not a path");
  constexpr size_t kMax = 12u << 20;
  FILE* f = fopen(file.c_str(), "rb");
  if (!f) return fail("cannot read it");
  std::string bytes;
  char buf[65536];
  size_t got;
  while ((got = fread(buf, 1, sizeof buf, f)) > 0 && bytes.size() <= kMax) bytes.append(buf, got);
  fclose(f);
  if (bytes.size() > kMax) return fail("too large");
  const std::string_view b = bytes;
  const char* media = b.starts_with("\x89PNG") ? "image/png" : b.starts_with("\xFF\xD8\xFF") ? "image/jpeg"
                      : b.starts_with("GIF8") ? "image/gif"
                      : b.size() > 12 && b.substr(0, 4) == "RIFF" && b.substr(8, 4) == "WEBP" ? "image/webp" : nullptr;
  if (!media) return fail("not an image");
  std::shared_ptr<const Preview> ready;
  if (!made) {
    if (preview_first(p, bytes, false, ready)) return;
    made = ready.get();
  }
  // Made already: its original is not wanted.
  if (made && !made->data.empty()) return send_picture(p, media, {}, made);
  std::string data;
  base64_append(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), data);
  send_picture(p, media, data, made);
}

void Client::older(const std::string& path) {
  auto it = chats_.find(path);
  if (it == chats_.end()) return error("not open: " + path);
  Conversation& conv = *it->second.conv;
  const size_t added = conv.grow_backwards(kChunkLines);
  conv.replay_facts();
  send_events(path, it->second, 0, added, "older", queued_);
}

void Client::send_events(const std::string& path, Chat& chat, size_t from, size_t to,
                         std::string_view where, std::vector<std::string>& out, bool more) {
  const Conversation& conv = *chat.conv;
  const Arena& arena = conv.arena();
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "chat").field("path", path).field("where", where);
  w.field("start", !more && conv.parsed_from() == 0 && conv.file().complete());
  if (more) w.field("more", true);
  w.key("events").begin_array();
  for (size_t i = from; i < to; i++) {
    const Event& e = conv.events()[i];
    w.begin_object().field("k", kind_name(e.kind));
    w.field("at", uint64_t(conv.file().line_offset(e.src_line)));
    if (!e.text.empty()) w.field("text", arena.view(e.text));
    if (!e.name.empty()) w.field("name", arena.view(e.name));
    if (!e.summary.empty()) w.field("summary", arena.view(e.summary));
    if (!e.detail.empty()) w.field("detail", arena.view(e.detail));
    if (e.tool_id) w.key("tool").id(e.tool_id);
    if (!e.ok) w.field("ok", false);
    w.end_object();
  }
  w.end_array().end_object();
  emit(out, std::move(m));
}

void Client::send_facts(const std::string& path, Chat& chat, std::vector<std::string>& out) {
  const Conversation& conv = *chat.conv;
  SessionState st = conv.state();
  for (const auto& s : ws_.live())
    if (s->transcript() == path && !s->exited()) {
      s->driver().observe_screen(s->vt(), st);
      break;
    }
  std::string f;
  jw::Writer w(f);
  w.key("state").begin_object();
  for (const auto& field : st.fields) w.field(field.key, field.value);
  w.end_object();
  w.key("waiting").begin_array();
  if (conv.at_tail())
    for (uint64_t id : conv.pending_questions()) w.id(id);
  w.end_array();
  w.key("optional").begin_array();
  for (const auto& a : conv.async_questions())
    if (a.status == Conversation::AsyncStatus::Open) w.id(a.id);
  w.end_array();
  w.key("running").begin_array();
  if (conv.at_tail())
    for (uint64_t id : conv.pending_tools()) w.id(id);
  w.end_array();
  w.key("held").begin_array();
  for (const Str& s : conv.agent_queue()) w.str(conv.arena().view(s));
  w.end_array();
  if (f == chat.facts) return;
  chat.facts = f;
  std::string m;
  jw::Writer(m).begin_object().field("type", "chat_state").field("path", path);
  m += ',';
  m += f;
  m += '}';
  emit(out, std::move(m));
}

// ------------------------------------------------------------ the listings

void Client::send_folders(std::vector<std::string>& out) {
  const Store& store = ws_.store();
  store_seen_ = store.version();
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "folders").key("folders").begin_array();
  for (const Project& p : store.projects()) {
    w.begin_object().field("path", p.path).field("name", p.name);
    w.key("subs").begin_array();
    for (const SubProject& sp : p.subs) w.begin_object().field("name", sp.name).field("path", sp.path).end_object();
    w.end_array();
    w.key("chats").begin_array();
    for (const SessionRef& s : p.sessions) {
      const std::string* name = store.custom_name(s.agent, s.id);
      w.begin_object()
          .field("agent", s.agent)
          .field("id", s.id)
          .field("path", s.path)
          .field("title", name ? *name : s.title)
          .field("cwd", s.cwd)
          .field("mtime", s.mtime)
          .field("bytes", s.bytes)
          .field("sub", s.sub)
          .field("archived", store.archived(s.agent, s.id));
      // A subagent's run: not a chat of the list's, but it opens from its session.
      if (!s.parent.empty()) w.field("parent", s.parent);
      w.end_object();
    }
    w.end_array().end_object();
  }
  w.end_array().end_object();
  emit(out, std::move(m));
}

void Client::send_agents(std::vector<std::string>& out) {
  // What could have changed: the set of sessions, or any one of them.
  uint64_t seen = ws_.sessions_version();
  for (const auto& s : ws_.live()) seen = seen * 1000003 + s->generation();
  seen = seen * 1000003 + ws_.git().version();
  seen = seen * 1000003 + ws_.store().version();  // a rename, an archive mark
  if (seen == agents_seen_ && !agents_sent_.empty()) return;
  agents_seen_ = seen;
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "agents").key("agents").begin_array();
  for (const auto& s : ws_.live()) {
    w.begin_object()
        .field("key", s->serial())
        .field("agent", s->agent())
        .field("title", ws_.title_of(*s))
        .field("cwd", s->cwd())
        .field("session_id", s->session_id())
        .field("transcript", s->transcript())
        .field("status", status_name(s->status()))
        .field("waiting_for_ram", s->launch_held())
        .field("sleeping", s->sleeping())
        .field("used_at", s->used_at())
        .field("archived", ws_.store().archived(s->agent(), s->session_id()));
    w.key("background").begin_array();
    if (!s->exited()) for (const BackgroundTask& t : s->background()) {
      w.begin_object()
          .field("id", t.id)
          .field("kind", t.kind)
          .field("what", t.what)
          .field("at", t.offset)
          .field("started_ms", t.started_ms)
          .field("expires_ms", t.expires_ms)
          .field("last_event", t.last_event)
          .field("last_event_ms", t.last_event_ms)
          .field("events", t.events);
      if (t.fraction >= 0) w.field("percent", int(std::clamp(t.fraction, 0.0, 1.0) * 100 + 0.5));
      if (t.done >= 0) w.field("done", t.done);
      if (t.total >= 0) w.field("total", t.total);
      if (t.eta_s >= 0) w.field("eta_s", t.eta_s);
      w.end_object();
    }
    w.end_array();
    // Where it has been working, newest first, one entry per work tree: the
    // repository, the branch checked out there, and whether it is a linked
    // work tree rather than the main checkout.
    w.key("places").begin_array();
    for (const Workspace::WorkPlace& pl : ws_.places(*s))
      w.begin_object()
          .field("dir", pl.dir)
          .field("top", pl.top)
          .field("repo", pl.repo)
          .field("branch", pl.branch)
          .field("head", pl.head)
          .field("worktree", pl.worktree)
          .field("changed", int64_t(pl.changed))
          .end_object();
    w.end_array();
    // A dialog the agent is waiting on, read off its screen: the same one the
    // terminal's panel shows.
    PermissionPrompt prompt;
    if (s->needs_input() && s->driver().permission_prompt(s->vt(), prompt)) {
      w.key("permission").begin_object();
      w.key("title").begin_array();
      for (const auto& t : prompt.title) w.str(t);
      w.end_array().field("question", prompt.question);
      if (prompt.plan) {
        std::string_view plan;
        if (const auto it = chats_.find(s->transcript()); it != chats_.end())
          plan = it->second.conv->pending_plan();
        if (plan.empty()) plan = prompt.plan_text;
        if (!plan.empty()) w.field("plan_text", plan);
      }
      w.key("options").begin_array();
      for (const auto& o : prompt.options) w.str(o);
      w.end_array().key("details").begin_array();
      for (const auto& d : prompt.details) w.str(d);
      w.end_array().key("disabled").begin_array();
      for (size_t i = 0; i < prompt.options.size(); i++) w.boolean(i < prompt.disabled.size() && prompt.disabled[i]);
      w.end_array().field("cursor", int64_t(prompt.cursor)).field("amend", prompt.amend).field("plan", prompt.plan);
      w.end_object();
    }
    w.key("queued").begin_array();
    for (const auto& parts : s->queued()) {
      std::string text;
      for (const auto& part : parts) text += part.text;
      w.str(text);
    }
    w.end_array().end_object();
  }
  w.end_array().end_object();
  if (m == agents_sent_) return;
  agents_sent_ = m;
  emit(out, std::move(m));
}

// ---------------------------------------------------------------- commands

LiveSession* Client::session(uint64_t key) const {
  for (const auto& s : ws_.live())
    if (s->serial() == key) return s.get();
  return nullptr;
}

bool Client::tracked_dir(const std::string& dir) const {
  for (const auto& f : ws_.store().folders())
    if (dir == f || dir.starts_with(f + "/")) return true;
  for (const Project& p : ws_.store().projects())
    for (const SubProject& sp : p.subs)
      if (dir == sp.path || dir.starts_with(sp.path + "/")) return true;
  return false;
}

bool Client::listed_dir(const std::string& dir) const {
  for (const Project& p : ws_.store().projects()) {
    if (dir == p.path) return true;
    for (const SubProject& sp : p.subs)
      if (dir == sp.path) return true;
  }
  return false;
}

// ------------------------------------------------------------------- todos

void Client::follow_todos(const std::string& path, bool on) {
  if (!on) {
    todos_.erase(path);
    return;
  }
  if (!listed_dir(path)) return error("not a tracked folder: " + path);
  todos_[path].clear();
  todos_polled_ms_ = 0;
}

void Client::send_todos(std::vector<std::string>& out) {
  if (todos_.empty()) return;
  const int64_t now = now_ms();
  if (todos_polled_ms_ && now - todos_polled_ms_ < kTodosMs) return;
  todos_polled_ms_ = now;
  std::erase_if(todos_, [&](const auto& t) { return !listed_dir(t.first); });
  for (auto& [path, sent] : todos_) {
    std::string m;
    jw::Writer w(m);
    w.begin_object().field("type", "todos").field("path", path).key("tasks").begin_array();
    for (const notes::Task& t : notes::read(path, false).tasks)
      w.begin_object()
          .field("line", int64_t(t.line))
          .field("mark", mark_text(t))
          .field("text", t.text)
          .field("section", t.section)
          .field("indent", int64_t(t.indent))
          .field("done", t.done)
          .end_object();
    w.end_array().end_object();
    if (m == sent) continue;
    sent = m;
    emit(out, std::move(m));
  }
}

void Client::todo_add(std::string_view rid, const std::string& path, const std::string& text,
                      const std::optional<std::string>& section) {
  if (!listed_dir(path)) return result(rid, false, "not a tracked folder: " + path);
  if (text.size() > kMaxTodo) return result(rid, false, "too long for a todo");
  const std::string error = notes::add_task(notes::home_of(path), text, section);
  todos_polled_ms_ = 0;
  result(rid, error.empty(), error);
}

void Client::todo_done(std::string_view rid, const std::string& path, int line, const std::string& mark, bool on) {
  if (!listed_dir(path)) return result(rid, false, "not a tracked folder: " + path);
  todos_polled_ms_ = 0;
  const notes::Folder f = notes::read(path, false);
  for (const notes::Task& t : f.tasks) {
    if (t.line != line || mark_text(t) != mark) continue;
    const std::string error = notes::set_done(notes::todo_path(f.home), t, on);
    return result(rid, error.empty(), error);
  }
  result(rid, false, "the list changed under you; look again");
}

// ---------------------------------------------------------------- starting

void Client::start(std::string_view rid, const std::string& agent, const std::string& cwd) {
  // Only agents mico knows, only in folders the user tracks: a client asks
  // for an agent, never for a command line.
  if (!adapter_for(agent)) return result(rid, false, "no adapter for " + agent);
  if (!tracked_dir(cwd)) return result(rid, false, "not a tracked folder: " + cwd);
  const Workspace::Started r = ws_.start_agent(agent, cwd);
  if (!r.session) return result(rid, false, r.error);
  result(rid, true, {}, r.session->serial());
}

void Client::resume(std::string_view rid, const std::string& agent, const std::string& id, bool fork) {
  const SessionRef* ref = nullptr;
  for (const auto& p : ws_.store().projects())
    for (const auto& s : p.sessions)
      if (s.agent == agent && s.id == id) ref = &s;
  if (!ref) return result(rid, false, "no stored chat " + agent + " " + id);
  const Workspace::Started r = ws_.continue_session(agent, id, ref->cwd, fork);
  if (!r.session) return result(rid, false, r.error.empty() ? "cannot continue it" : r.error);
  result(rid, true, {}, r.session->serial());
}

void Client::stop(std::string_view rid, uint64_t key) {
  LiveSession* s = session(key);
  if (!s) return result(rid, false, "no agent " + std::to_string(key));
  ws_.close(s);
  result(rid, true, {}, key);
}

bool Client::known_chat(const std::string& agent, const std::string& id) const {
  if (agent.empty() || id.empty()) return false;
  for (const auto& p : ws_.store().projects())
    for (const auto& s : p.sessions)
      if (s.agent == agent && s.id == id) return true;
  for (const auto& s : ws_.live())
    if (s->agent() == agent && s->session_id() == id) return true;
  return false;
}

void Client::rename(std::string_view rid, const std::string& agent, const std::string& id,
                    const std::string& title) {
  if (!known_chat(agent, id)) return result(rid, false, "no chat " + agent + " " + id);
  // One line, as a row shows it; a blank name is no name.
  ws_.store().set_custom_name(agent, id, text::oneline(title, 0));
  result(rid, true);
}

void Client::archive(std::string_view rid, const std::string& agent, const std::string& id, bool on) {
  if (!known_chat(agent, id)) return result(rid, false, "no chat " + agent + " " + id);
  if (on) {
    // As the chat list does it: an archived chat is put away, so its agent
    // is stopped; the chat is in its transcript and resuming brings it back.
    // Not mid-turn, though: stopping it there would throw the turn away.
    for (const auto& s : ws_.live()) {
      if (s->agent() != agent || s->session_id() != id || s->exited()) continue;
      if (s->busy()) return result(rid, false, "the agent is still working: wait, or stop it first");
      ws_.close(s.get());
    }
  }
  ws_.store().set_archived(agent, id, on);
  result(rid, true);
}

void Client::send(std::string_view rid, uint64_t key, const std::string& text,
                  const std::vector<std::string_view>& images, const std::string& id) {
  LiveSession* s = session(key);
  if (s && s->took(id)) return result(rid, true, {}, key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  if (s->launch_held()) return result(rid, false, "Waiting for RAM before launching this agent", 0, true);
  if (text.empty() && images.empty()) return result(rid, false, "nothing to send");
  if (images.size() > kMaxImages) return result(rid, false, "at most " + std::to_string(kMaxImages) + " images a message");
  if (s->message_sending()) return result(rid, false, "the agent is not ready", 0, true);
  // Each picture is saved where a pasted one is, and goes to the agent the way
  // the terminal sends one: its path pasted on its own, ahead of the text.
  std::vector<MessagePart> parts;
  std::string bytes;
  for (std::string_view b64 : images) {
    std::string path;
    if (base64_decode(b64, bytes)) path = clip::save_image(bytes);
    if (path.empty()) return result(rid, false, "not a PNG, JPEG, GIF or WebP image");
    parts.push_back(MessagePart{true, std::move(path)});
  }
  if (!text.empty()) parts.push_back(MessagePart{false, text});
  BtwPanel panel;
  const bool side = s->driver().side_panel(s->vt(), panel);
  if (!s->send_parts(parts, side ? "\x1b" : "")) return result(rid, false, "the agent is not ready", 0, true);
  s->take(id);
  result(rid, true, {}, key);
}

void Client::answer_permission(std::string_view rid, uint64_t key, int index, const std::string& note) {
  LiveSession* s = session(key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  PermissionPrompt prompt;
  if (!s->needs_input() || !s->driver().permission_prompt(s->vt(), prompt))
    return result(rid, false, "the agent shows no permission dialog now");
  if (s->answer_sending()) return result(rid, false, "still answering the last one");
  PermissionAnswer answer;
  if (!permission_answer(prompt, index, note, answer)) return result(rid, false, "that choice is not available");
  if (!s->send_answer(answer.steps)) return result(rid, false, "could not answer");
  if (!answer.after.empty()) s->send_after_answer(std::move(answer.after));
  result(rid, true, {}, key);
}

void Client::answer_question(std::string_view rid, uint64_t key, const std::string& tool, std::string_view chosen) {
  LiveSession* s = session(key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  const uint64_t id = std::strtoull(tool.c_str(), nullptr, 16);
  // The card is read from the chat the client has open: the question as the
  // agent asked it, never as the client says it was.
  const auto it = chats_.find(s->transcript());
  if (it == chats_.end() || !id) return result(rid, false, "open the chat first");
  const Conversation& conv = *it->second.conv;
  const auto& waiting = conv.pending_questions();
  if (!conv.at_tail() || std::find(waiting.begin(), waiting.end(), id) == waiting.end())
    return result(rid, false, "that question is not waiting for an answer");
  QuestionCard card;
  bool found = false;
  const auto& events = conv.events();
  for (size_t i = events.size(); i-- > 0 && !found;)
    if (events[i].kind == EventKind::Question && events[i].tool_id == id) {
      card.tool_id = id;
      parse_question_card(conv.arena().view(events[i].detail), card);
      found = true;
    }
  if (!found || card.questions.empty()) return result(rid, false, "no such question");
  if (card.async) return result(rid, false, "that one is answered with a message");
  if (card.terminal) return result(rid, false, "that one is answered in the agent's terminal");
  if (s->answer_sending()) return result(rid, false, "still answering the last one");

  // Per question, the options picked: a flag for each.
  std::vector<std::vector<uint8_t>> picked;
  for (const auto& q : card.questions) picked.emplace_back(q.options.size(), uint8_t(0));
  size_t qi = 0;
  js::scan_array(chosen, [&](const js::Value& row) {
    if (qi < picked.size() && row.is_array())
      js::scan_array(row.raw, [&](const js::Value& n) {
        const int at = n.type == js::Type::Number ? std::atoi(std::string(n.raw).c_str()) : -1;
        if (at >= 0 && size_t(at) < picked[qi].size()) picked[qi][size_t(at)] = 1;
        return true;
      });
    qi++;
    return true;
  });
  std::vector<bool> multi;
  std::vector<int> recommended, options;
  for (size_t i = 0; i < card.questions.size(); i++) {
    const auto& q = card.questions[i];
    const size_t n = std::count(picked[i].begin(), picked[i].end(), uint8_t(1));
    // A form's checkboxes may all be left empty, as in omp's own dialog.
    if ((n == 0 && !(card.form && q.multi)) || (!q.multi && n > 1))
      return result(rid, false, "choose an option for each question");
    multi.push_back(q.multi);
    recommended.push_back(q.recommended);
    options.push_back(int(q.options.size()));
  }
  const auto steps = card.form ? form_answer_steps(card, picked)
                               : question_answer_steps(s->driver(), multi, recommended, options, picked);
  if (s->driver().menu_keys().paced) {
    if (!s->send_answer(steps)) return result(rid, false, "could not send the answer");
  } else {
    s->note_user_input();
    for (const auto& step : steps) s->pty().write(step);
  }
  result(rid, true, {}, key);
}

void Client::interrupt(std::string_view rid, uint64_t key) {
  LiveSession* s = session(key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  s->pty().write("\x1b");
  result(rid, true, {}, key);
}

SessionState Client::state_of(const LiveSession& s) const {
  SessionState st;
  if (const auto it = chats_.find(s.transcript()); !s.transcript().empty() && it != chats_.end())
    st = it->second.conv->state();
  if (st.empty() && s.adapter()) s.adapter()->seed_state(st);
  if (!s.exited()) s.driver().observe_screen(s.vt(), st);
  return st;
}

void Client::send_chip_choices(std::string_view rid, uint64_t key, const std::string& field) {
  LiveSession* s = session(key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  std::string title;
  const auto choices = chip_choices(state_of(*s), field, true, s->agent(), nullptr, &title);
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "chip_choices").field("rid", rid).field("key", key).field("field", field);
  w.field("title", title);
  w.key("choices").begin_array();
  for (const auto& c : choices) {
    if (!remote_choice(c)) continue;
    w.begin_object().field("label", c.label);
    if (!c.detail.empty()) w.field("detail", c.detail);
    if (!c.hint.empty()) w.field("hint", c.hint);
    w.field("id", c.action).field("checked", c.checked).end_object();
  }
  w.end_array().end_object();
  emit(queued_, std::move(m));
}

void Client::set_chip(std::string_view rid, uint64_t key, const std::string& field, const std::string& id) {
  LiveSession* s = session(key);
  if (!s || s->exited()) return result(rid, false, "no running agent " + std::to_string(key));
  if (pending_choices_.contains(key) || s->startup_prompt())
    return result(rid, false, "The agent is waiting for input.");
  // Only a choice mico offers now: the client names one, it never writes keys.
  const auto choices = chip_choices(state_of(*s), field, true, s->agent());
  if (std::none_of(choices.begin(), choices.end(),
                   [&](const ChipChoice& c) { return c.action == id && remote_choice(c); }))
    return result(rid, false, "that choice is not offered now");
  std::string k, v;
  switch (apply_chip_choice(*s, id, &k, &v)) {
    case ChipApplied::Done: break;
    case ChipApplied::Busy: return result(rid, false, "the agent is busy; try again in a moment");
    case ChipApplied::Unsupported: return result(rid, false, "that choice is set in the agent's own terminal");
  }
  if (s->answer_sending()) {
    pending_choices_[key] = {std::string(rid), k, v};
    return;
  }
  if (const auto it = chats_.find(s->transcript()); !k.empty() && !s->transcript().empty() && it != chats_.end())
    it->second.conv->state().set(k, k, v);
  result(rid, true, {}, key);
}

void Client::result(std::string_view rid, bool ok, std::string_view error, uint64_t key, bool retry) {
  std::string m;
  jw::Writer w(m);
  w.begin_object().field("type", "result").field("rid", rid).field("ok", ok);
  if (!error.empty()) w.field("error", error);
  if (key) w.field("key", key);
  if (retry) w.field("retry", true);
  w.end_object();
  emit(queued_, std::move(m));
}

void Client::error(std::string_view message) {
  std::string m;
  jw::Writer(m).begin_object().field("type", "error").field("message", message).end_object();
  emit(queued_, std::move(m));
}

}  // namespace mico::api
