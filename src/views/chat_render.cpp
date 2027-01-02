#include "views/chat_render.h"

#include "core/settings.h"
#include "base/json.h"
#include "base/progress.h"
#include "base/time.h"

#include <sys/stat.h>
#include <ctime>
#include "core/activity.h"
#include "core/search.h"
#include "core/clipboard.h"
#include "core/images.h"
#include "math/math.h"
#include "math/picture.h"
#include "views/code.h"
#include "views/markdown_style.h"
#include "views/json_view.h"
#include "views/notebook.h"
#include "term/links.h"
#include "views/views.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace mico {
namespace {

// Lines parsed per backward step. Big enough that scrolling does not stutter,
// small enough that opening a 200 MB rollout stays instant.
constexpr size_t kChunkLines = 512;
// A tool's output can be enormous; cap what one contributes so one
// pathological tool result cannot cost a second of layout.
constexpr size_t kMaxRowsPerEvent = 200;
// A message — a prompt, a reply, thinking, an agent's message opened — is
// shown whole, however long: it is the conversation.
constexpr size_t kWholeMessage = size_t(-1);
constexpr size_t kCollapsedResultRows = 3;
// Rows of the thinking an open turn is still writing, before it folds into
// its answer: a preview while waiting, never the whole wall of text.
constexpr size_t kThinkingPreviewRows = 6;
// Tasks a list shows under its call before the call is opened, and under
// the chat while it is worked on.
constexpr size_t kCollapsedTodoTasks = 10;
constexpr size_t kLiveTodoTasks = 8;
// An agent's message to another, before it is opened.
constexpr size_t kCollapsedPeerRows = 8;
// Ceiling on retained transcript text. Scrolling back through a 200 MB rollout
// used to keep every byte it had walked past.
constexpr size_t kArenaBudget = 32u << 20;

// When a transcript record was written, in unix milliseconds; 0 for one that
// carries no timestamp. Claude, Codex and Pi all put it at the top level.
int64_t record_time_ms(std::string_view raw) {
  int64_t at = 0;
  js::scan_object(raw, [&](std::string_view k, const js::Value& v) {
    if (k != "timestamp") return true;
    if (v.is_string()) at = parse_time(v.body());
    return false;
  });
  return at;
}

Style base_style(int rs, const Theme& th) {
  switch (rs) {
    case 1: return Style{th.user, th.panel};
    case 2: return Style{th.assistant, th.panel};
    case 3: return Style{th.thinking, th.panel, attr::kItalic};
    case 4: return Style{th.tool, th.panel};
    case 5: return Style{th.dim, th.panel};
    case 6: return Style{th.err, th.panel};
    case 7: return Style{th.dim, th.panel, attr::kItalic};
    case 8: return Style{th.accent, th.panel, attr::kBold};   // question header
    case 9: return Style{th.text, th.panel};                  // question text
    case 10: return Style{th.text, th.panel};                 // option label
    case 11: return Style{th.accent, th.panel, attr::kBold};  // submit row
    case 12: return Style{th.dim, th.panel, attr::kItalic};   // hint
    case 13: return Style{th.dim, th.panel};                  // work: said between steps
    case 14: return Style{th.dim, th.panel};                  // a folded turn's steps
    default: return Style{th.text, th.panel};
  }
}

// Counts source lines remaining after `consumed` bytes, for the "… N more"
// marker. memchr, not a parse.
size_t count_lines(std::string_view s, size_t from) {
  size_t n = 0;
  while (from < s.size()) {
    const void* p = memchr(s.data() + from, '\n', s.size() - from);
    if (!p) return n + 1;
    from = size_t(static_cast<const char*>(p) - s.data()) + 1;
    n++;
  }
  return n;
}

// Appends `s` with whitespace runs collapsed, stopping at `max_cols` display
// columns. Used for the one-line preview beside a tool name.
void put_oneline(Arena& a, std::string_view s, int max_cols) {
  int w = 0;
  bool pending_space = false, started = false;
  size_t i = 0;
  while (i < s.size() && w < max_cols) {
    // A run of printable ASCII goes over in one append, not one per byte.
    if (const unsigned char b = uint8_t(s[i]); b > 0x20 && b < 0x7F) {
      if (pending_space) { a.put(" "); w++; pending_space = false; }
      size_t j = i;
      const size_t room = size_t(std::max(0, max_cols - w));
      while (j < s.size() && j - i < room && uint8_t(s[j]) > 0x20 && uint8_t(s[j]) < 0x7F) j++;
      if (j == i) break;  // the space above used the last column
      a.put(s.substr(i, j - i));
      w += int(j - i);
      started = true;
      i = j;
      continue;
    }
    size_t start = i;
    char32_t cp = text::decode(s, i);
    if (cp == U'\n' || cp == U'\r' || cp == U' ' || cp == U'\t') {
      pending_space = started;
      continue;
    }
    if (cp < 0x20) continue;
    if (pending_space) { a.put(" "); w++; pending_space = false; }
    int cw;
    i = text::glyph_end(s, start, &cw);
    if (w + cw > max_cols) break;
    a.put(s.substr(start, i - start));
    w += cw;
    started = true;
  }
}


// The path in a file picture's key, "file:<path>:<mtime>:<size>".
std::string file_path_of(std::string_view key) {
  key.remove_prefix(5);
  for (int i = 0; i < 2 && key.rfind(':') != std::string_view::npos; i++) key = key.substr(0, key.rfind(':'));
  return std::string(key);
}

// A picture onto the clipboard as it came (a PNG, a JPEG or a GIF); one in
// another format, or anything drawn here, as a PNG.
bool copy_picture(const math::Image& im) {
  if (!im.encoded) return clip::copy_image(math::png(im, math::config().fg), "image/png");
  const std::string_view bytes = *im.encoded;
  if (bytes.starts_with("\x89PNG")) return clip::copy_image(bytes, "image/png");
  if (bytes.starts_with("\xFF\xD8")) return clip::copy_image(bytes, "image/jpeg");
  if (bytes.starts_with("GIF8")) return clip::copy_image(bytes, "image/gif");
  return math::pixels(im) && clip::copy_image(math::png(im, 0), "image/png");
}

}  // namespace

std::string_view ChatRenderer::seg_text(const md::Seg& s) const {
  if (s.len == 0) return {};
  return (s.off & kScratch) ? scratch_.view(Str{s.off & ~kScratch, s.len})
                            : conv_.arena().view(Str{s.off, s.len});
}

bool ChatRenderer::expanded(uint64_t id) const {
  return id != 0 && std::binary_search(expanded_.begin(), expanded_.end(), id);
}

void ChatRenderer::toggle(uint64_t id) {
  if (id == 0) return;
  auto it = std::lower_bound(expanded_.begin(), expanded_.end(), id);
  const bool opening = !(it != expanded_.end() && *it == id);
  if (!opening) expanded_.erase(it);
  else expanded_.insert(it, id);
  expand_gen_++;
  if (opening && (id & kFoldBit))
    for (size_t i = 0; i < conv_.events().size(); i++)
      if (fold_of_[i] == id && conv_.events()[i].bare) {
        reload_ = true;
        break;
      }
}

void ChatRenderer::reset() {
  selection_view_ = {};
  activity_tool_ = 0;
  roles_.clear();
  fold_of_.clear();
  open_from_ = 0;
  conv_.clear();
  expanded_.clear();
  scroll_ = 0;
  sent_.clear();
  qstate_.clear();
  relayout_ = false;
  cards_seen_ = conv_.cards_gen();
  answer_ready_ = false;
  // Matches belong to a file; the query stays lit across files.
  find_done_ = false;
  find_lines_.clear();
  find_tools_.clear();
  find_cur_ = -1;
  find_line_ = UINT32_MAX;
  pending_find_ = pending_user_ = 0;
  invalidate_rows();
}

void ChatRenderer::check_chart_files() {
  if (chart_files_.empty()) return;
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t now = int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  if (now - chart_check_ms_ < 1000) return;
  chart_check_ms_ = now;
  for (const auto& [path, seen] : chart_files_) {
    struct stat st{};
    const int64_t mtime = stat(path.c_str(), &st) == 0
                              ? int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec
                              : 0;
    if (mtime != seen) {
      invalidate_rows();  // relaid out on this frame, charts re-read
      return;
    }
  }
}

void ChatRenderer::invalidate_rows() {
  draft_rows_ = 0;
  unlinked_w_ = -1;
  chart_files_.clear();  // the layout that follows records them again
  rows_.clear();
  segs_.clear();
  scratch_.clear();
  cards_.clear();  // re-parsed as each Question is laid out again
  runs_.clear();
  awaiting_runs_.clear();
  rows_from_event_ = rows_to_event_ = conv_.events().size();
}

ChatRenderer::ChatRenderer() {
  conv_.on_shift = [this](size_t n) { shift_rows(n); };
}

bool ChatRenderer::open(const std::string& path, const Adapter* adapter) {
  if (path == conv_.path() && conv_.is_open()) return true;
  reset();
  if (!conv_.open(path, adapter)) return false;
  invalidate_rows();
  return true;
}

void ChatRenderer::poll_growth() {
  if (!conv_.is_open() || !conv_.adapter()) return;
  if (!conv_.refresh()) return;
  if (conv_.take_rewound()) {
    // The agent dropped turns already on screen: read the tail again
    // without them.
    reanchor(conv_.file().line_count());
    grow_backwards();
    return;
  }
  grow_forwards();
}

void ChatRenderer::grow_forwards(size_t max_lines) {
  const size_t lists = conv_.todo_count();
  conv_.grow_forwards(max_lines);
  // A task list is drawn under its call, which may be laid out already.
  if (conv_.todo_count() != lists) relayout_ = true;
  prune_answers();
  sync_cards();
  classify(0);
}

void ChatRenderer::grow_backwards() {
  if (!conv_.adapter()) return;
  // Scrolling back fills the arena up to its budget. Growing there by doubling
  // copies the whole window at each step and overshoots to twice the budget;
  // one reservation does neither. Capped at the file's size, which bounds the
  // text it can yield, so a short chat does not reserve for a long one.
  conv_.arena().reserve(std::min<size_t>(kArenaBudget + (kArenaBudget >> 3), conv_.file().size_bytes()));
  const size_t from = conv_.parsed_from();
  size_t mark = 0;
  const size_t added = conv_.grow_backwards(kChunkLines, &mark);
  if (added == 0 && conv_.parsed_from() == from) return;  // nothing older to read
  classify(added);
  if (rows_density_ != Density::Full) strip_folded(added, mark);
  // Prepending history must replay activity in transcript order. A result
  // already in the newer window must resolve its newly loaded older call.
  conv_.replay_facts();
  prune_answers();
}

void ChatRenderer::prune_answers() {
  std::erase_if(sent_, [&](uint64_t id) { return !conv_.question_open(id); });
  std::erase_if(qstate_, [&](const QStateSlot& slot) { return !conv_.question_open(slot.id); });
}

void ChatRenderer::sync_cards() {
  if (conv_.cards_gen() == cards_seen_) return;
  cards_seen_ = conv_.cards_gen();
  relayout_ = true;
}

void ChatRenderer::shift_rows(size_t count) {
  for (auto& r : rows_) r.src_line += uint32_t(count);
  cur_line_ += uint32_t(count);
  // Where a zoom will put the view back is a line too: it moves with them.
  if (zoom_back_.line != UINT32_MAX) zoom_back_.line += uint32_t(count);
  if (restoring_ != UINT32_MAX) restoring_ += uint32_t(count);
  menu_line_ += uint32_t(count);
}

void ChatRenderer::reanchor(size_t line) {
  roles_.clear();
  fold_of_.clear();
  open_from_ = 0;
  conv_.reanchor(line);
  sent_.clear();
  qstate_.clear();
  relayout_ = false;
  cards_seen_ = conv_.cards_gen();
  answer_ready_ = false;
  invalidate_rows();
  scroll_ = 0;
}

bool ChatRenderer::laid_out(size_t i, const Filters& f) const {
  return visible(i, f) || (folding(f) && (roles_[i] & kFoldHead));
}

bool ChatRenderer::visible(size_t i, const Filters& f) const {
  const Event& e = conv_.events()[i];
  // Pictures are their own setting: on, they show at every density, even
  // among a folded turn's steps.
  if (e.kind == EventKind::Image && render_settings().pictures() != Pictures::Off) return true;
  if (folded_away(i, f)) return false;
  switch (e.kind) {
    case EventKind::User:
    case EventKind::Assistant:
      return conv_.arena().view(e.text).find_first_not_of(" \t\r\n") != std::string_view::npos;
    case EventKind::TurnEnd: return false;
    case EventKind::QueueAdd:
    case EventKind::QueueTake: return false;
    case EventKind::Meta: return f.show_meta();
    case EventKind::Thinking:
      // Full shows all of it. Normal previews an open turn's thinking while
      // the agent works and, once the answer lands, folds it with the rest of
      // the turn; opening the fold shows it whole.
      if (f.show_thinking()) return true;
      if (f.density != Density::Normal) return false;
      if (roles_[i] & kFolded) return fold_of_[i] && expanded(fold_of_[i]);
      return true;
    case EventKind::ToolCall: return f.show_tools() && (!activity_tool_ || e.tool_id != activity_tool_);
    case EventKind::TaskStatus: return f.show_tools() || !e.ok;
    case EventKind::Question: return true;
    // What passes between agents is their work: Minimal keeps the conversation.
    case EventKind::Peer: return f.show_tools();
    // A tool's image (a screenshot) shows with tool calls; the user's always.
    case EventKind::Image: return !e.tool_id || f.show_tools();
    // The task list as a call left it: a step like the call it is under.
    case EventKind::Todo: return f.show_tools();
    case EventKind::ToolResult:
      // An optional question's result is only codex's receipt; the answer
      // arrives later as a message and is drawn on the card.
      if (async_slot(e.tool_id)) return false;
      // A task list's call is answered by the list, drawn under it; what the
      // tool said back only repeats it in words. A failure still shows.
      if (e.ok && conv_.todo_tool(e.tool_id)) return false;
      // A chart that was drawn needs no "drawn" under it; one that could not
      // be still shows why.
      if (e.ok && std::find(conv_.chart_tools().begin(), conv_.chart_tools().end(), e.tool_id) != conv_.chart_tools().end())
        return false;
      // A question's answer is part of the card, so it shows whatever the
      // density filters say — unless the card already folded it in.
      if (std::find(conv_.questions().begin(), conv_.questions().end(), e.tool_id) !=
          conv_.questions().end()) {
        std::vector<std::string> answers;
        return !conv_.question_answers(e.tool_id, answers);
      }
      return f.show_tools() && (f.show_results() || expanded(e.tool_id));
    default: return true;
  }
}

// Moves the markdown output in mdlines_/segs_ into rows_.
void ChatRenderer::flush_lines(RowStyle base, int extra_indent, uint64_t tool_id,
                               Gutter gutter) {
  for (const auto& L : mdlines_) {
    rows_.push_back(Row{tool_id, L.seg_first, cur_line_, L.seg_count,
                        uint8_t(L.indent + extra_indent), base, gutter});
    rows_.back().code = L.flags & md::kCodeRow;
    rows_.back().tint = (L.flags & md::kAddRow) ? 1 : (L.flags & md::kDelRow) ? 2 : 0;
    if (mdline_nodes_.size() == mdlines_.size()) rows_.back().node = mdline_nodes_[size_t(&L - mdlines_.data())];
  }
  mdline_nodes_.clear();
}

void ChatRenderer::emit_text(Str text, RowStyle base, int indent, int w, size_t cap,
                             uint64_t tool_id, bool markdown, bool diff, Gutter gutter) {
  std::string_view body = conv_.arena().view(text);
  if (base == RowStyle::User) {
    // Drop leading blank lines without stripping indentation from the first
    // content line or changing any spacing inside the message.
    size_t start = 0;
    while (start < body.size()) {
      const size_t end = body.find('\n', start);
      if (end == std::string_view::npos ||
          body.substr(start, end - start).find_first_not_of(" \t\r") != std::string_view::npos) break;
      start = end + 1;
    }
    body.remove_prefix(start);
    text.off += uint32_t(start);
    text.len -= uint32_t(start);
  }
  if (body.empty()) return;

  mdlines_.clear();
  md::Out out{cap, &scratch_, &segs_, &mdlines_, &spans_, &inline_, &md_work_};
  chart_env_.watched = &chart_files_;
  out.charts = &chart_env_;
  const int cols = std::max(4, w - indent);

  if (diff) md::render_diff(body, text.off, false, cols, out, output_lang_);
  else if (markdown) md::render(body, text.off, false, cols, out);
  else {
    // Tool output is not prose: no block structure, no inline markup; its
    // colours, links and (for a file's contents) its language are kept.
    // A JSON result is laid out and coloured: an outline while the result
    // is collapsed, the whole of it indented once expanded.
    std::string pretty;
    // A notebook the agent read is shown as one: cells, outputs, plots.
    if (base == RowStyle::Result && render_settings().notebooks() == Notebooks::Cells &&
        ((notebook::is_claude_read(body) && notebook::from_claude(conv_.file().line(cur_line_), pretty)) ||
         (body.size() < (16u << 20) && body.find("\"nbformat\"") != std::string_view::npos &&
          notebook::from_ipynb(body, pretty)))) {
      if (tool_id) notebook_tools_.insert(tool_id);
      const Str s = scratch_.add(pretty);
      md::render(pretty, s.off, true, cols, out);
    } else if (json_view::Folding fold;
               render_settings().json() == JsonResults::Laid && !output_lang_ && body.size() < (8u << 20) &&
               json_view::pretty(body, cap <= kCollapsedResultRows, pretty,
                                 cap > kCollapsedResultRows && tool_id ? &fold : nullptr)) {
      if (cap > kCollapsedResultRows && tool_id)
        if (const auto it = json_flips_.find(tool_id); it != json_flips_.end()) {
          // Laid out again with the reader's own choices.
          fold.flipped = &it->second;
          json_view::pretty(body, false, pretty, &fold);
        }
      const Str s = scratch_.add(pretty);
      static const code::Lang* const json = code::lang_of("json");
      // The rows point into scratch; the text is read from the local copy,
      // which stays put while scratch grows.
      md::render_output(pretty, s.off, true, cols, out, json, true);
      if (!fold.line_nodes.empty()) {
        // Which line each row shows, from where its text starts.
        std::vector<uint32_t> starts{0};
        for (uint32_t i = 0; i < pretty.size(); i++)
          if (pretty[i] == '\n') starts.push_back(i + 1);
        mdline_nodes_.assign(mdlines_.size(), 0);
        for (size_t k = 0; k < mdlines_.size(); k++) {
          const md::Line& L = mdlines_[k];
          if (!L.seg_count) continue;
          const uint32_t at = (segs_[L.seg_first].off & ~kScratch) - s.off;
          const size_t line = size_t(std::upper_bound(starts.begin(), starts.end(), at) - starts.begin()) - 1;
          if (line < fold.line_nodes.size()) mdline_nodes_[k] = fold.line_nodes[line];
        }
      }
    } else {
      md::render_output(body, text.off, false, cols, out, output_lang_);
    }
  }

  flush_lines(base, indent, tool_id, gutter);

  if (mdlines_.size() >= cap) {
    // Report what is left in source lines, which is what a reader expects to
    // see when they expand it.
    size_t shown_bytes = 0;
    if (!segs_.empty()) {
      const md::Seg& last = segs_.back();
      if (!(last.off & kScratch) && last.off >= text.off)
        shown_bytes = size_t(last.off - text.off) + last.len;
    }
    size_t more = count_lines(body, std::min(shown_bytes, body.size()));
    if (more > 0) {
      char buf[48];
      int n = snprintf(buf, sizeof buf, "\xE2\x80\xA6 %zu more lines", more);
      Str m = scratch_.add(std::string_view(buf, size_t(n)));
      segs_.push_back(md::Seg{m.off | kScratch, m.len, md::Ink::Text});
      rows_.push_back(Row{tool_id, uint32_t(segs_.size() - 1), cur_line_, 1,
                          uint8_t(indent), RowStyle::Dim, gutter});
    }
  }
}

// The language of a tool result that is a file's contents: what its call
// read (Read's path), or what a shell command printed (cat, head, tail, sed
// -n on one file). Null for anything else.
const code::Lang* ChatRenderer::result_lang(size_t index) const {
  // Coloured only when code colours reach beyond fenced blocks.
  if (render_settings().code_colours() != CodeColours::Everywhere) return nullptr;
  const Event& r = conv_.events()[index];
  for (size_t k = index; k-- > 0 && index - k < 400;) {
    const Event& c = conv_.events()[k];
    if (c.kind != EventKind::ToolCall || c.tool_id != r.tool_id) continue;
    const std::string_view name = conv_.arena().view(c.name);
    std::string_view arg = conv_.arena().view(c.summary);
    std::string_view path;
    // omp's edit result is a diff of the file its summary names.
    if (name == "Read" || name == "read" || name == "view" || name == "read_file" ||
        (name == "edit" && !r.detail.empty())) {
      path = arg;
    } else {
      // A shell command that only prints one file.
      for (std::string_view tool : {"cat ", "head ", "tail ", "sed -n ", "bat ", "less "}) {
        if (!arg.starts_with(tool)) continue;
        if (arg.find_first_of("|;&><") != std::string_view::npos) break;
        const size_t sp = arg.rfind(' ');
        path = arg.substr(sp + 1);
        break;
      }
    }
    const size_t dot = path.rfind('.');
    if (dot == std::string_view::npos || path.find('/', dot) != std::string_view::npos) return nullptr;
    return code::lang_of(path.substr(dot + 1));
  }
  return nullptr;
}

// An image from the transcript, read out of its line now: a picture where
// the terminal shows them, a line saying there is one where it does not.
void ChatRenderer::layout_image(const Event& e, int w) {
  const bool tool = e.tool_id != 0;
  const int indent = tool ? 4 : 2;
  const std::string_view line = conv_.file().line(e.src_line);
  LineImage where;
  const bool found = from_string(conv_.arena().view(e.summary), &where) && where.at + where.len <= line.size();
  const std::string& media = where.media;
  const std::string_view b64 = found ? line.substr(where.at, where.len) : std::string_view();
  const math::Image* im = nullptr;
  mdlines_.clear();
  md::Out out{kMaxRowsPerEvent, &scratch_, &segs_, &mdlines_, &spans_, &inline_, &md_work_};
  if (render_settings().pictures() != Pictures::Off && found) {
    // Named by the data itself, so the same screenshot twice is drawn once,
    // and a window shifted by older history still finds it.
    const std::string key = "tx:" + std::to_string(b64.size()) + ":" +
                            std::string(b64.substr(0, 40)) + std::string(b64.substr(b64.size() - std::min<size_t>(40, b64.size())));
    const bool zoom = chart_env_.zoomed(key);
    // Some agents keep the picture in a file of its own and name it where the
    // base64 would be; the file is read when the picture is drawn.
    const Adapter* adapter = conv_.adapter();
    const bool blob = b64.starts_with("blob:");
    im = math::picture(key,
                       [b64, adapter, blob, ref = std::string(blob ? b64 : std::string_view())](std::string& bytes) {
                         return blob ? adapter && adapter->image_blob(ref, bytes) : math::base64_decode(b64, bytes);
                       },
                       std::max(4, w - indent - 3), zoom ? chart_env_.zoom_rows : render_settings().picture_rows(),
                       "[image]", zoom);
  }
  if (im) {
    md::picture_rows(*im, 0, out);
  } else {
    const Str t = scratch_.add("\xE2\x96\xA3 image" + (media.empty() ? std::string() : " (" + media + ")"));
    segs_.push_back(md::Seg{t.off | kScratch, t.len, md::Ink::Text});
    mdlines_.push_back(md::Line{uint32_t(segs_.size() - 1), 1, 0});
  }
  flush_lines(tool ? RowStyle::Dim : RowStyle::Assistant, indent, 0, Gutter::None);
}

bool ChatRenderer::spawns_agents(const Event& e) const {
  if (e.kind != EventKind::ToolCall || !conv_.adapter()) return false;
  const std::string_view name = conv_.arena().view(e.name);
  // omp's hub runs services, not agents.
  return name != "hub" && classify_tool(name, conv_.arena().view(e.summary), nullptr, nullptr) == ToolKind::Agent;
}

// One row per subagent: its name, then the agent it runs as. The mark before
// it is drawn with the frame, a spinner while it runs.
void ChatRenderer::layout_runs(const Event& e) {
  thread_local std::vector<SubagentRun> found;
  found.clear();
  conv_.adapter()->call_subagents(conv_.path(), conv_.file().line(e.src_line), e.tool_id, found);
  if (found.empty()) {
    if (tool_pending(e.tool_id)) awaiting_runs_.push_back(e.tool_id);
    return;
  }
  const std::string_view said = conv_.arena().view(e.summary);
  for (SubagentRun& r : found) {
    if (runs_.size() >= 0xFFFF) break;
    // Named by what the call already says (Claude's description), it goes by
    // the agent it runs as.
    const bool repeats = r.name == said && !r.kind.empty();
    const Str name = scratch_.add(repeats ? r.kind : r.name);
    const uint32_t first = uint32_t(segs_.size());
    segs_.push_back(md::Seg{name.off | kScratch, name.len, md::Ink::Link});
    uint16_t count = 1;
    if (!repeats && !r.kind.empty() && r.kind != r.name) {
      const Str kind = scratch_.add("  " + r.kind);
      segs_.push_back(md::Seg{kind.off | kScratch, kind.len, md::Ink::Text});
      count++;
    }
    runs_.push_back(std::move(r));
    Row row{e.tool_id, first, cur_line_, count, 4, RowStyle::Dim, Gutter::None};
    row.run = uint16_t(runs_.size());
    rows_.push_back(row);
  }
}

void ChatRenderer::layout_event(size_t index, int w, const Filters& f) {
  const Event& e = conv_.events()[index];
  cur_line_ = e.src_line;
  auto gap = [&] { rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None}); };

  // A finished turn's steps start with the line they fold into.
  if (folding(f) && (roles_[index] & kFoldHead)) {
    layout_fold(index, w);
    if (!visible(index, f)) return;
  }

  switch (e.kind) {
    // No "You" / agent name above a turn: the user's gutter bar and tint
    // already say who is speaking, and the label cost a row per turn.
    case EventKind::User:
      gap();
      // Indented behind a gutter bar, the way a quoted block reads: the turn
      // has a visible left edge for its whole height, however long it is.
      emit_text(e.text, RowStyle::User, 2, w, kWholeMessage, 0, true, false, Gutter::User);
      break;

    // The answer has an edge to find it by; what the agent said on the way
    // there is quieter.
    case EventKind::Assistant:
      gap();
      if (roles_[index] & kAnswer)
        emit_text(e.text, RowStyle::Assistant, 1, w, kWholeMessage, 0, true, false, Gutter::Answer);
      else
        emit_text(e.text, (roles_[index] & kWork) ? RowStyle::Work : RowStyle::Assistant, 0, w, kWholeMessage,
                  0, true, false);
      break;

    case EventKind::Thinking: {
      const bool whole = f.show_thinking() || (fold_of_[index] && expanded(fold_of_[index]));
      emit_text(e.text, RowStyle::Thinking, 2, w, whole ? kWholeMessage : kThinkingPreviewRows, 0, true, false);
      break;
    }

    case EventKind::Image:
      if (e.tool_id && notebook_tools_.count(e.tool_id)) break;
      layout_image(e, w);
      break;

    // mico's plot tool: the call is the chart, drawn like one in a message.
    case EventKind::Chart:
      gap();
      emit_text(e.text, RowStyle::Assistant, 0, w, kMaxRowsPerEvent, 0, true, false);
      break;

    case EventKind::ToolCall: {
      const bool open = expanded(e.tool_id);
      // The bullet/spinner is drawn at render time (it depends on whether the
      // call is still executing), so the text starts past it.
      uint32_t off = scratch_.open();
      scratch_.put(conv_.arena().view(e.name));
      if (!e.summary.empty()) {
        scratch_.put("  ");
        put_oneline(scratch_, conv_.arena().view(e.summary), std::max(4, w - 2));
      }
      emit_scratch(scratch_.close(off), RowStyle::Tool, 2, e.tool_id, 0, 0xFF);

      // Opened, a task list's call shows the whole list, not its arguments.
      if (open && conv_.arena().view(e.name) == "ExitPlanMode" && !e.summary.empty()) {
        if (aside_q_.empty() || !conv_.tool_pending(e.tool_id))
          emit_text(e.summary, RowStyle::Assistant, 2, w, kWholeMessage, e.tool_id, true, false);
      } else if (open && !e.summary.empty() && !conv_.todo_tool(e.tool_id)) {
        // An expanded Edit or apply_patch is a diff; show it as one, in the
        // language of the file it edits.
        const bool diff = !e.detail.empty();
        {
          const std::string_view path = conv_.arena().view(e.summary);
          const size_t dot = path.rfind('.');
          output_lang_ = dot != std::string_view::npos && path.find('/', dot) == std::string_view::npos &&
                                 render_settings().code_colours() == CodeColours::Everywhere
                             ? code::lang_of(path.substr(dot + 1))
                             : nullptr;
        }
        emit_text(diff ? e.detail : e.summary, RowStyle::Dim, 4, w, kMaxRowsPerEvent,
                  e.tool_id, false, diff);
        output_lang_ = nullptr;
      }
      // The list this call set goes under it, whichever of the calls made
      // with it the answer came after.
      if (const size_t list = call_todo(index); list != SIZE_MAX) layout_todo(list, w);
      if (spawns_agents(e)) layout_runs(e);
      break;
    }

    case EventKind::Question:
      layout_question(e, w);
      break;

    // A task list is drawn under the call that set it, wherever in the
    // transcript the list itself came: here only when that call is not
    // there to draw it (out of the window, or the user's own edit).
    case EventKind::Todo:
      if (todo_call(index, f) == SIZE_MAX) layout_todo(index, w);
      break;

    case EventKind::Notice: {
      if (!e.ok) {
        gap();
        const uint64_t id = kWarningBit | uint64_t(conv_.file().line_offset(e.src_line));
        emit_text(e.text, RowStyle::ResultErr, 2, w, 3, id, true, false);
        if (expanded(id)) emit_text(e.detail, RowStyle::Dim, 4, w, kMaxRowsPerEvent, id, true, false);
        break;
      }
      // A divider rather than a message: it marks a break in the conversation.
      gap();
      uint32_t off = scratch_.open();
      scratch_.put("\xE2\x94\x80\xE2\x94\x80 ");  // ──
      put_oneline(scratch_, conv_.arena().view(e.text), std::max(4, w - 8));
      scratch_.put(" \xE2\x94\x80\xE2\x94\x80");
      emit_scratch(scratch_.close(off), RowStyle::Dim, 0, 0, 0, 0xFF);
      break;
    }

    // Another agent's message: who sent it, to whom, then what it says,
    // quieter than a turn of yours and set in behind a plain rule.
    // A long one opens like a tool's output, by its line in the file.
    case EventKind::Peer: {
      gap();
      const uint64_t id = kPeerBit | uint64_t(conv_.file().line_offset(e.src_line));
      uint32_t off = scratch_.open();
      scratch_.put("\xE2\x9C\x89 ");  // ✉
      scratch_.put(e.name.empty() ? std::string_view("agent") : conv_.arena().view(e.name));
      if (!e.summary.empty()) {
        scratch_.put(" \xE2\x86\x92 ");  // →
        scratch_.put(conv_.arena().view(e.summary));
      }
      emit_scratch(scratch_.close(off), RowStyle::Tool, 2, id, 0, 0xFF);
      emit_text(e.text, RowStyle::Work, 4, w, expanded(id) ? kWholeMessage : kCollapsedPeerRows, id, true,
                false);
      break;
    }

    case EventKind::TaskStatus: {
      uint32_t off = scratch_.open();
      scratch_.put(e.ok ? "✓ " : "! ");
      put_oneline(scratch_, conv_.arena().view(e.text), std::max(4, w - 6));
      emit_scratch(scratch_.close(off), e.ok ? RowStyle::Dim : RowStyle::ResultErr,
                   2, e.tool_id, 0, 0xFF);
      break;
    }

    case EventKind::ToolResult: {
      const bool open = expanded(e.tool_id);
      // A result that carries what its edit did (omp's) shows that diff.
      const bool diff = !e.detail.empty();
      output_lang_ = result_lang(index);
      emit_text(diff ? e.detail : e.text, e.ok ? RowStyle::Result : RowStyle::ResultErr, 4, w,
                open ? kMaxRowsPerEvent : kCollapsedResultRows, e.tool_id, false, diff);
      output_lang_ = nullptr;
      break;
    }

    default:
      emit_text(e.text, RowStyle::Dim, 0, w, 2, 0, false, false);
      break;
  }
}

namespace {

// What of a message survives an agent drawing it: letters and digits, in
// order. Markup, bullets, box drawing and typographic punctuation come and go
// between the markdown and the screen; the words do not.
std::string reading(std::string_view s, size_t cap) {
  std::string out;
  size_t i = 0;
  while (i < s.size() && out.size() < cap) {
    const uint8_t b = uint8_t(s[i]);
    if (b < 0x80) {
      if (std::isalnum(b)) out.push_back(char(b));
      i++;
      continue;
    }
    const size_t at = i;
    const char32_t cp = text::decode(s, i);
    // Letters outside ASCII count; punctuation, arrows, shapes and box
    // drawing (U+2000 to U+2BFF) do not, nor a no-break space.
    if (cp > 0xA0 && !(cp >= 0x2000 && cp <= 0x2BFF)) out.append(s.substr(at, i - at));
    if (i == at) i++;
  }
  return out;
}

// True when `draft` reads as the start of `text`, near enough letter for
// letter: the screen may drop a code fence's language or a link's target, and
// a glyph may not survive the emulator. A match that has to skip far ahead
// for each letter is chance, not the same words.
bool reads_as(std::string_view text, std::string_view draft) {
  size_t i = 0, skipped = 0, missed = 0;
  for (const char c : draft) {
    const size_t k = text.find(c, i);
    if (k != std::string_view::npos && k - i <= 24) {
      skipped += k - i;
      i = k + 1;
    } else {
      missed++;
    }
  }
  return missed <= draft.size() / 20 + 1 && skipped <= draft.size() / 8 + 24;
}

}  // namespace

bool ChatRenderer::draft_shown() {
  if (draft_.empty()) return false;
  if (draft_checked_ && draft_events_ == conv_.events().size()) return !draft_committed_;
  draft_checked_ = true;
  draft_events_ = conv_.events().size();
  // Held by the transcript once a message of the current turn reads the same.
  const std::string d = reading(draft_, 8000);
  draft_committed_ = d.empty();
  // Nothing is being written while a call of this turn waits on its result,
  // for an agent whose message reaches the transcript with its calls: what
  // its screen shows under the chat then is its own panel (omp's task list,
  // its jobs).
  const bool whole = conv_.adapter() && conv_.adapter()->writes_whole_messages() && conv_.at_tail();
  for (size_t i = conv_.events().size(); i-- > 0 && !draft_committed_;) {
    const Event& e = conv_.events()[i];
    if (e.kind == EventKind::User) break;
    if (whole && e.kind == EventKind::ToolCall && conv_.tool_pending(e.tool_id)) draft_committed_ = true;
    // Thinking too: Claude draws a thinking block that has text in it as a
    // reply line ("● S05 is re-rendered, so…") above the tool it leads to, so
    // the screen reads it as a reply; it reaches the transcript as thinking.
    if (e.kind != EventKind::Assistant && e.kind != EventKind::Thinking) continue;
    // Either way round: the screen can hold more than the block, when rows
    // of whatever follows it were taken for its own.
    const std::string m = reading(conv_.arena().view(e.text), 12000);
    if (reads_as(m, d) || (m.size() >= 16 && reads_as(d, m))) draft_committed_ = true;
  }
  return !draft_committed_;
}

bool ChatRenderer::thinking_shown() {
  if (thinking_draft_.empty()) return false;
  if (thinking_checked_ && thinking_events_ == conv_.events().size()) return !thinking_committed_;
  thinking_checked_ = true;
  thinking_events_ = conv_.events().size();
  // Held once the transcript has the thinking the screen is showing.
  const std::string d = reading(thinking_draft_, 8000);
  thinking_committed_ = d.empty();
  for (size_t i = conv_.events().size(); i-- > 0 && !thinking_committed_;) {
    const Event& e = conv_.events()[i];
    if (e.kind == EventKind::User) break;
    if (e.kind != EventKind::Thinking) continue;
    const std::string m = reading(conv_.arena().view(e.text), 12000);
    if (reads_as(m, d) || (m.size() >= 16 && reads_as(d, m))) thinking_committed_ = true;
  }
  return !thinking_committed_;
}

void ChatRenderer::layout_unlinked(int w) {
  // Laid out once for its width: what was sent, each a user turn; the draft
  // goes under it, frame by frame, like under a transcript.
  if (w == unlinked_w_) return;
  invalidate_rows();
  unlinked_w_ = w;
  cur_line_ = 0;
  for (const std::string& m : unlinked_) {
    if (m.find_first_not_of(" \t\r\n") == std::string::npos) continue;
    rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None});
    const Str s = scratch_.add(m);
    mdlines_.clear();
    md::Out out{kWholeMessage, &scratch_, &segs_, &mdlines_, &spans_, &inline_, &md_work_};
    md::render(m, s.off, true, std::max(4, w - 2), out);
    flush_lines(RowStyle::User, 2, 0, Gutter::User);
  }
}

// --- task lists and progress ---------------------------------------------------

void ChatRenderer::emit_task(const TodoTask& t, RowStyle base, int indent, int w, uint64_t tool_id,
                             size_t max_rows) {
  // ☑ done, ◐ being done, ☐ to do, ☒ dropped. What is finished reads as
  // finished, as a markdown task does; what is being done stands out.
  const std::string_view mark = t.status == 'x'   ? "\xE2\x98\x91 "
                                : t.status == '>' ? "\xE2\x97\x90 "
                                : t.status == '-' ? "\xE2\x98\x92 "
                                                  : "\xE2\x98\x90 ";
  const md::Ink mark_ink = t.status == 'x' ? md::Ink::Added : t.status == '>' ? md::Ink::Bullet : md::Ink::Text;
  const uint8_t attr = t.closed() ? md::kAttrDim | md::kAttrStrike : t.status == '>' ? md::kAttrBold : 0;
  const int cols = std::max(4, w - indent - 2);
  std::string body = text::oneline(t.text, 1 << 20);
  thread_local std::vector<text::Span> spans;
  spans.clear();
  text::wrap_spans(body, cols, spans, max_rows + 1);
  if (spans.size() > max_rows) {
    // Too long for its rows: the last one ends in an ellipsis.
    const size_t from = spans[max_rows - 1].off;
    body = body.substr(0, from) + text::oneline(std::string_view(body).substr(from), cols);
    spans.resize(max_rows);
    spans.back().len = uint32_t(body.size() - from);
  }
  const Str m = scratch_.add(mark);
  const Str b = scratch_.add(body);
  for (size_t i = 0; i < spans.size(); i++) {
    const uint32_t first = uint32_t(segs_.size());
    if (i == 0) segs_.push_back(md::Seg{m.off | kScratch, m.len, mark_ink, uint8_t(t.status == ' ' ? md::kAttrDim : 0)});
    segs_.push_back(md::Seg{(b.off + spans[i].off) | kScratch, spans[i].len, md::Ink::Text, attr});
    rows_.push_back(Row{tool_id, first, cur_line_, uint16_t(segs_.size() - first), uint8_t(indent + (i ? 2 : 0)),
                        base, Gutter::None});
  }
}

void ChatRenderer::emit_todo(const TodoList& list, const std::vector<std::pair<int, int>>* only, int indent,
                             int w, uint64_t tool_id, size_t cap) {
  const auto note = [&](const std::string& text, int at) {
    emit_scratch(scratch_.add(text), RowStyle::Dim, at, tool_id, 0, 0xFF);
  };
  size_t shown = 0, total = 0;
  if (only) {
    total = only->size();
    for (const auto& [p, t] : *only) {
      if (shown == cap) break;
      emit_task(list.phases[size_t(p)].tasks[size_t(t)], RowStyle::Work, indent, w, tool_id, 4);
      shown++;
    }
  } else {
    total = size_t(list.total());
    const bool phased = list.phases.size() > 1;
    for (const TodoPhase& p : list.phases) {
      if (shown == cap) break;
      // A phase, and how far along it is.
      if (phased)
        note(text::oneline(p.name.empty() ? "Tasks" : p.name, std::max(4, w - indent - 10)) + " \xC2\xB7 " +
                 std::to_string(p.closed()) + "/" + std::to_string(p.tasks.size()),
             indent);
      for (const TodoTask& t : p.tasks) {
        if (shown == cap) break;
        emit_task(t, RowStyle::Work, indent + (phased ? 2 : 0), w, tool_id, 4);
        shown++;
      }
    }
  }
  if (shown < total) note("\xE2\x80\xA6 " + std::to_string(total - shown) + " more", indent);
}

// How far a list may be from its call: an agent that makes its calls
// together answers them together, the list after the last of them.
constexpr size_t kTodoReach = 256;

size_t ChatRenderer::call_todo(size_t index) const {
  const Event& call = conv_.events()[index];
  if (!conv_.todo_tool(call.tool_id)) return SIZE_MAX;
  const size_t end = std::min(conv_.events().size(), index + 1 + kTodoReach);
  for (size_t i = index + 1; i < end; i++) {
    const Event& e = conv_.events()[i];
    if (e.kind == EventKind::Todo && e.tool_id == call.tool_id) return i;
  }
  return SIZE_MAX;
}

size_t ChatRenderer::todo_call(size_t index, const Filters& f) const {
  const Event& list = conv_.events()[index];
  if (!list.tool_id) return SIZE_MAX;
  for (size_t i = index, seen = 0; i-- > 0 && seen < kTodoReach; seen++) {
    const Event& e = conv_.events()[i];
    // A call shown in the activity row has no row of its own to draw under.
    if (e.kind == EventKind::ToolCall && e.tool_id == list.tool_id) return visible(i, f) ? i : SIZE_MAX;
  }
  return SIZE_MAX;
}

// An update is drawn as what it changed — the task ticked off, the one
// started — and the whole list when its call is opened, or when the list
// itself is new.
void ChatRenderer::layout_todo(size_t index, int w) {
  const Event& e = conv_.events()[index];
  TodoList list;
  if (!todo_parse(conv_.arena().view(e.text), list)) return;
  // Set by the user in the agent's own panel: no call above to name it.
  if (!e.tool_id) emit_scratch(scratch_.add("task list edited"), RowStyle::Dim, 2, 0, 0, 0xFF);
  const bool open = e.tool_id && expanded(e.tool_id);
  thread_local std::vector<std::pair<int, int>> changed;
  const bool update = !open && todo_update(index, list, changed);
  emit_todo(list, update ? &changed : nullptr, 4, w, e.tool_id, open ? kMaxRowsPerEvent : kCollapsedTodoTasks);
}

bool ChatRenderer::todo_update(size_t index, const TodoList& list, std::vector<std::pair<int, int>>& changed) const {
  // The list before this one, when it is near: a list in use is set again
  // every few steps.
  for (size_t i = index, seen = 0; i-- > 0 && seen < 4000; seen++) {
    const Event& e = conv_.events()[i];
    if (e.kind != EventKind::Todo) continue;
    // In a turn folded away, its text with it: the list is shown whole.
    if (e.bare) return false;
    TodoList before;
    return todo_parse(conv_.arena().view(e.text), before) && todo_changes(before, list, changed);
  }
  return false;
}

// Under the chat, after the draft: what the agent has running and where its
// task list stands, each drawn by mico rather than read off the agent's own
// panel. A bar for each background task that reports progress, then the list
// with a bar of its own.
void ChatRenderer::layout_live(int w) {
  const bool todo = !live_todo_.empty();
  if (progress_tasks_.empty() && !todo) return;
  rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None});
  // A row of segments, each a piece of scratch text in its own ink.
  struct Piece {
    std::string text;
    md::Ink ink;
    uint8_t attr;
  };
  const auto row = [&](std::initializer_list<Piece> pieces, RowStyle base, int indent) {
    const uint32_t first = uint32_t(segs_.size());
    for (const Piece& p : pieces) {
      if (p.text.empty()) continue;
      const Str t = scratch_.add(p.text);
      segs_.push_back(md::Seg{t.off | kScratch, t.len, p.ink, p.attr});
    }
    rows_.push_back(Row{0, first, cur_line_, uint16_t(segs_.size() - first), uint8_t(indent), base, Gutter::None});
  };
  const int bar_w = std::clamp(w / 5, 8, 24);

  for (const BackgroundTask& t : progress_tasks_) {
    // ▶ what it is, its bar, then how far and how long is left.
    const std::string how = " " + background_progress(t, 0);
    const int room = w - 2 - 2 - bar_w - 1 - text::str_width(how);
    const std::string what = text::oneline(t.what.empty() ? t.id : t.what, std::max(8, room));
    row({{"\xE2\x96\xB6 ", md::Ink::Bullet, 0},
         {what + " ", md::Ink::Text, 0},
         {progress::bar(std::clamp(t.fraction, 0.0, 1.0), bar_w), md::Ink::Meter, 0},
         {how, md::Ink::Text, md::kAttrDim}},
        RowStyle::Assistant, 2);
  }
  if (!todo) return;

  // "Todo", the bar, the count; with phases, which one work is in.
  const int total = live_todo_.total(), closed = live_todo_.closed();
  const int at = live_todo_.active_phase();
  const TodoPhase& phase = live_todo_.phases[size_t(at)];
  std::string count = " " + std::to_string(closed) + "/" + std::to_string(total);
  if (live_todo_.phases.size() > 1)
    count += " \xC2\xB7 " + text::oneline(phase.name.empty() ? "Tasks" : phase.name, std::max(8, w - bar_w - 30)) + " " +
             std::to_string(at + 1) + "/" + std::to_string(live_todo_.phases.size());
  row({{"Todo ", md::Ink::Bold, 0},
       {progress::bar(total ? double(closed) / total : 0, bar_w), md::Ink::Meter, 0},
       {count, md::Ink::Text, md::kAttrDim}},
      RowStyle::Question, 2);

  // The phase work is in: a window around the first task still open when
  // there are more than fit, saying how many lie outside it.
  const size_t n = phase.tasks.size();
  size_t from = 0, to = n;
  if (n > kLiveTodoTasks) {
    size_t open = 0;
    while (open < n && phase.tasks[open].closed()) open++;
    from = std::min(open > 2 ? open - 2 : 0, n - kLiveTodoTasks);
    to = from + kLiveTodoTasks;
  }
  const auto more = [&](size_t count, const char* what) {
    row({{"\xE2\x80\xA6 " + std::to_string(count) + what, md::Ink::Text, md::kAttrDim}}, RowStyle::Dim, 3);
  };
  if (from > 0) more(from, " earlier");
  for (size_t i = from; i < to; i++) emit_task(phase.tasks[i], RowStyle::Assistant, 3, w, 0, 2);
  if (to < n) more(n - to, " more");
}

void ChatRenderer::layout_draft(int w, const Filters& f) {
  draft_rows_ = 0;
  // Only under the newest message: a window re-anchored further back does not
  // end where the draft goes.
  if (conv_.parsed_to() != conv_.file().line_count()) return;
  const bool thinking = f.density != Density::Minimal && thinking_shown();
  const bool draft = draft_shown();
  const bool live = !progress_tasks_.empty() || !live_todo_.empty();
  if (!thinking && !draft && !live && aside_q_.empty()) return;
  const size_t before = rows_.size();
  draft_segs_ = segs_.size();
  draft_scratch_ = scratch_.bytes();
  cur_line_ = uint32_t(conv_.parsed_to() ? conv_.parsed_to() - 1 : 0);
  if (thinking) {
    rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None});
    const Str s = scratch_.add(thinking_draft_);
    mdlines_.clear();
    md::Out out{kThinkingPreviewRows + 1, &scratch_, &segs_, &mdlines_, &spans_, &inline_, &md_work_};
    md::render(thinking_draft_, s.off, true, std::max(4, w - 2), out);
    const bool more = mdlines_.size() > kThinkingPreviewRows;
    if (more) mdlines_.resize(kThinkingPreviewRows);
    flush_lines(RowStyle::Thinking, 2, 0, Gutter::None);
    if (more) emit_scratch(scratch_.add("\xE2\x80\xA6 more thinking"), RowStyle::Dim, 2, 0, 0, 0xFF, false);
  }
  if (draft) {
    rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None});
    // The text goes into scratch, where the rows find it; the renderer reads
    // it from draft_, which the markdown pass does not grow under it.
    const Str s = scratch_.add(draft_);
    mdlines_.clear();
    md::Out out{kWholeMessage, &scratch_, &segs_, &mdlines_, &spans_, &inline_, &md_work_};
    md::render(draft_, s.off, true, std::max(4, w), out);
    // Answer or not is known only once the turn ends.
    flush_lines(RowStyle::Work, 0, 0, Gutter::None);
  }
  if (live) layout_live(w);
  if (!aside_q_.empty()) {
    // The side question reads as an aside, not a turn: headed like a question
    // card, the answer indented under it, the keys in a hint line.
    rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None});
    const std::string head = "\xE2\x97\x87 " + aside_q_;  // ◇
    std::vector<text::Span> spans;
    text::wrap_spans(head, std::max(4, w), spans, 4);
    for (const auto& sp : spans)
      emit_scratch(scratch_.add(std::string_view(head).substr(sp.off, sp.len)), RowStyle::Question, 0, 0, 0,
                   0xFF, false);
    if (!aside_a_.empty()) {
      const Str s = scratch_.add(aside_a_);
      mdlines_.clear();
      md::Out out{kWholeMessage, &scratch_, &segs_, &mdlines_, &spans_, &inline_, &md_work_};
      md::render(aside_a_, s.off, true, std::max(4, w - 2), out);
      flush_lines(RowStyle::Assistant, 2, 0, Gutter::None);
    }
    if (!aside_status_.empty())
      emit_scratch(scratch_.add(aside_status_), RowStyle::QHint, 2, 0, 0, 0xFF, false);
  }
  draft_rows_ = rows_.size() - before;
}

void ChatRenderer::drop_draft_rows() {
  if (!draft_rows_) return;
  rows_.resize(rows_.size() - draft_rows_);
  segs_.resize(draft_segs_);
  scratch_.truncate(draft_scratch_);
  draft_rows_ = 0;
}

void ChatRenderer::emit_scratch(Str s, RowStyle base, int indent, uint64_t tool_id, uint8_t q,
                                uint8_t opt, bool cont) {
  if (s.len == 0) return;
  segs_.push_back(md::Seg{s.off | kScratch, s.len, md::Ink::Text});
  rows_.push_back(Row{tool_id, uint32_t(segs_.size() - 1), cur_line_, 1, uint8_t(indent),
                      base, Gutter::None, q, opt, cont});
}

// The card itself: a header chip, the question, then one row per option. The
// cursor and check are painted at render time from the live state, so moving
// the choice never re-lays-out the transcript.
void ChatRenderer::layout_question(const Event& e, int w) {
  cur_line_ = e.src_line;
  rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None, 0, 0xFF});

  QuestionCard card;
  card.tool_id = e.tool_id;
  card.tool = std::string(conv_.arena().view(e.name));
  card.async = is_async_question_tool(card.tool);
  if (card.async) card.call_id = std::string(conv_.arena().view(e.summary));
  parse_question_card(conv_.arena().view(e.detail), card);
  if (card.questions.empty()) {
    // A payload this reader could not read still shows its preview text.
    emit_text(e.text, RowStyle::Tool, 2, w, 4, e.tool_id, false, false);
    rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None, 0, 0xFF});
    return;
  }

  // The newest unanswered card is the one answerable here; its state has to
  // exist before the first paint, or that frame draws no cursor.
  const bool live = q_interactive_ && live_question() == e.tool_id && !card.terminal &&
                    std::find(sent_.begin(), sent_.end(), e.tool_id) == sent_.end();
  const AsyncSlot* slot = card.async ? async_slot(e.tool_id) : nullptr;
  if (live) state_for(e.tool_id, card);

  // Once answered, the options have done their job. What is worth keeping in
  // the scrollback is what was asked and what was chosen, so the card folds
  // down to exactly that and the raw result beneath it is hidden.
  std::vector<std::string> answers;
  if (!live && conv_.question_answers(e.tool_id, answers)) {
    for (size_t qi = 0; qi < card.questions.size(); qi++) {
      std::string asked = "\xE2\x9D\x93 " + card.questions[qi].text;  // ❓
      std::string chose = "\xE2\x86\xB3 " + answers[qi];               // ↳
      for (std::string* s : {&asked, &chose})
        for (char& ch : *s)
          if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
      for (const auto& [line, style, indent] :
           {std::tuple{&asked, RowStyle::QText, 2}, std::tuple{&chose, RowStyle::Question, 4}}) {
        text::wrap_spans(*line, std::max(4, w - indent), spans_);
        int n = 0;
        for (const auto& sp : spans_) {
          if (n++ >= 12) break;
          Str s = scratch_.add(std::string_view(*line).substr(sp.off, sp.len));
          emit_scratch(s, style, indent, e.tool_id, uint8_t(qi), 0xFF);
        }
      }
    }
    rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None, 0, 0xFF});
    cards_.push_back(std::move(card));
    return;
  }

  // Wraps `text` over as many rows as it needs, up to `cap`. With `cont`, the
  // rows after the first are marked as continuations: an option's cursor and
  // check go on its first row only, while a click anywhere on it still counts.
  const auto emit = [&](const std::string& text, RowStyle base, int indent, int cap,
                        uint8_t q, uint8_t opt, bool first_cont = false) {
    if (text.empty()) return;
    const int cols = std::max(4, w - indent);
    text::wrap_spans(text, cols, spans_);
    int n = 0;
    for (const auto& sp : spans_) {
      if (n >= cap) break;
      Str s = scratch_.add(std::string_view(text).substr(sp.off, sp.len));
      emit_scratch(s, base, indent, e.tool_id, q, opt, first_cont || n > 0);
      n++;
    }
  };
  const auto flat = [](std::string t) {
    for (char& ch : t)
      if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    return t;
  };
  const QState* live_st = live ? qstate_of(e.tool_id) : nullptr;

  for (size_t qi = 0; qi < card.questions.size(); qi++) {
    const QuestionSpec& q = card.questions[qi];
    if (qi) rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None, 0, 0xFF});
    // A header row is clickable (to switch questions) on a live card.
    std::string header = "\xE2\x9D\x93";
    if (!q.header.empty()) header += " " + q.header;
    else if (card.async) header += " Question";
    if (card.async && qi == 0) header += "  \xC2\xB7 optional";
    emit(header, RowStyle::Question, 2, 1, uint8_t(qi), live ? 0xFD : 0xFF);
    emit(q.text, RowStyle::QText, 4, 12, uint8_t(qi), 0xFF);

    // An option that fits goes on one row, label and description together.
    // A longer one wraps: the label first, then its description on rows of
    // its own, all of them answering to a click on the option.
    const int cols = std::max(4, w - 4);
    for (size_t oi = 0; oi < q.options.size(); oi++) {
      const std::string label = flat(q.options[oi].label);
      const std::string desc = flat(q.options[oi].description);
      const std::string both = desc.empty() ? label : label + "  " + desc;
      if (text::str_width(both) <= cols) {
        emit(both, RowStyle::QOption, 4, 1, uint8_t(qi), uint8_t(oi));
        continue;
      }
      emit(label, RowStyle::QOption, 4, 12, uint8_t(qi), uint8_t(oi));
      emit(desc, RowStyle::QHint, 4, 12, uint8_t(qi), uint8_t(oi), true);
    }
    if (live_st && qi < live_st->notes.size() && !live_st->notes[qi].empty())
      emit("\xE2\x9C\x8E " + flat(live_st->notes[qi]), RowStyle::QText, 4, 12, uint8_t(qi), 0xFF);
    // codex always lets an optional question be answered freely, options or not.
    if (card.async && live) {
      uint32_t off = scratch_.open();
      scratch_.put("\xE2\x9C\x8E Answer in your own words");
      emit_scratch(scratch_.close(off), RowStyle::QOption, 4, e.tool_id, uint8_t(qi), 0xFC);
    }
  }
  // A form with a field to type in: the card says what it asks, the
  // agent's own dialog takes the answer.
  if (card.terminal && q_interactive_ && live_question() == e.tool_id)
    emit("answer it in the agent's terminal \xC2\xB7 F2", RowStyle::QHint, 2, 1, 0, 0xFF);
  if (slot && slot->status == AsyncStatus::Answered) {
    std::string reply = "\xE2\x86\xB3 ";
    reply += conv_.arena().view(slot->answer);
    for (char& ch : reply)
      if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    emit(reply, RowStyle::QText, 4, 6, 0, 0xFF);
  } else if (slot && slot->status == AsyncStatus::Skipped) {
    emit("not answered \xE2\x80\x94 the conversation moved on", RowStyle::QHint, 4, 1, 0, 0xFF);
  }
  if (live && card_needs_submit(card)) {
    uint32_t off = scratch_.open();
    scratch_.put("[ Submit ]");
    emit_scratch(scratch_.close(off), RowStyle::QSubmit, 4, e.tool_id,
                 uint8_t(card.questions.size()), 0xFE);
  }
  if (live && card.async) {
    uint32_t off = scratch_.open();
    scratch_.put("the agent keeps working \xC2\xB7 answer now, later, or just keep chatting");
    emit_scratch(scratch_.close(off), RowStyle::QHint, 2, e.tool_id, 0, 0xFF);
  }
  const bool any_multi = std::any_of(card.questions.begin(), card.questions.end(),
                                     [](const QuestionSpec& q) { return q.multi; });
  if (live && !card.async && (card.questions.size() > 1 || any_multi)) {
    uint32_t off = scratch_.open();
    if (card.questions.size() > 1)
      scratch_.put("\xE2\x86\x90/\xE2\x86\x92 question   ");  // ←/→
    scratch_.put("\xE2\x86\x91/\xE2\x86\x93 option   n note   ");  // ↑/↓
    // Tab walks the questions, then Submit: with one question it is Submit.
    if (any_multi) scratch_.put(card.questions.size() > 1 ? "enter toggle   tab next" : "enter toggle   tab submit");
    else scratch_.put("enter select");
    emit_scratch(scratch_.close(off), RowStyle::QHint, 2, e.tool_id, 0, 0xFF);
  } else if (live && !card.async) {
    uint32_t off = scratch_.open();
    scratch_.put("\xE2\x86\x91/\xE2\x86\x93 option   n note   enter select");
    emit_scratch(scratch_.close(off), RowStyle::QHint, 2, e.tool_id, 0, 0xFF);
  }
  rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None, 0, 0xFF});
  cards_.push_back(std::move(card));
}

ChatRenderer::QState* ChatRenderer::state_for(uint64_t id, const QuestionCard& card) {
  for (auto& s : qstate_)
    if (s.id == id) return &s.st;
  QState st;
  st.q = 0;
  st.cursor.resize(card.questions.size(), 0);
  st.chosen.resize(card.questions.size());
  for (size_t qi = 0; qi < card.questions.size(); qi++) {
    const QuestionSpec& q = card.questions[qi];
    const int n = int(q.options.size());
    st.cursor[qi] = std::clamp(q.recommended, 0, std::max(0, n - 1));
    st.chosen[qi].assign(size_t(std::max(0, n)), 0);
    // A form's checkboxes start as it has them.
    if (q.multi && q.checked.size() == size_t(n)) st.chosen[qi] = q.checked;
  }
  qstate_.push_back(QStateSlot{id, std::move(st)});
  return &qstate_.back().st;
}

const ChatRenderer::QState* ChatRenderer::qstate_of(uint64_t id) const {
  for (const auto& s : qstate_)
    if (s.id == id) return &s.st;
  return nullptr;
}

const ChatRenderer::QuestionCard* ChatRenderer::card(uint64_t id) const {
  for (const auto& c : cards_)
    if (c.tool_id == id) return &c;
  return nullptr;
}

bool ChatRenderer::in_flight_tool(std::string_view* name, std::string_view* summary, uint64_t* id) const {
  if (!working_ || conv_.pending_tools().empty()) return false;
  // The newest call still waiting on a result: the one executing right now.
  for (size_t i = conv_.events().size(); i-- > 0;) {
    const Event& e = conv_.events()[i];
    if (e.kind != EventKind::ToolCall || !tool_pending(e.tool_id)) continue;
    if (name) *name = conv_.arena().view(e.name);
    if (summary) *summary = conv_.arena().view(e.summary);
    if (id) *id = e.tool_id;
    return true;
  }
  return false;
}

uint64_t ChatRenderer::live_question() const {
  if (!q_interactive_ || conv_.parsed_to() != conv_.file().line_count()) return 0;
  if (!conv_.pending_questions().empty()) return conv_.pending_questions().back();
  for (auto it = conv_.async_questions().rbegin(); it != conv_.async_questions().rend(); ++it)
    if (it->status == AsyncStatus::Open) return it->id;
  return 0;
}

int ChatRenderer::cursor_stops(const QuestionCard& card, int q) const {
  if (q < 0 || q >= int(card.questions.size())) return 0;
  return int(card.questions[size_t(q)].options.size()) + (card.async ? 1 : 0);
}

bool ChatRenderer::question_live(uint64_t id) const {
  if (id == 0 || live_question() != id) return false;
  if (std::find(sent_.begin(), sent_.end(), id) != sent_.end()) return false;
  const QuestionCard* c = card(id);
  return c && !c->questions.empty() && !c->terminal;
}

bool ChatRenderer::question_active() const { return question_live(live_question()); }

bool ChatRenderer::focus_question() {
  poll_growth();
  if (!conv_.at_tail()) {
    reanchor(conv_.file().line_count());
    grow_backwards();
  }
  const uint64_t id = live_question();
  if (!id) return false;
  for (const Event& e : conv_.events()) {
    if (e.kind != EventKind::Question || e.tool_id != id) continue;
    // Input can arrive in a burst before the next paint. Prepare the card
    // now so Down/Enter answer it rather than touch the prompt draft.
    if (!card(id)) {
      QuestionCard c;
      c.tool_id = id;
      c.tool = std::string(conv_.arena().view(e.name));
      c.async = is_async_question_tool(c.tool);
      if (c.async) c.call_id = std::string(conv_.arena().view(e.summary));
      parse_question_card(conv_.arena().view(e.detail), c);
      if (c.questions.empty() || c.terminal) return false;
      cards_.push_back(std::move(c));
    }
    if (card(id)->terminal) return false;
    state_for(id, *card(id));
    go_to(conv_.file().line_offset(e.src_line));
    return true;
  }
  return false;
}

bool ChatRenderer::card_needs_submit(const QuestionCard& card) const {
  return card.questions.size() > 1 || (!card.questions.empty() && card.questions[0].multi);
}

void ChatRenderer::question_advance(QState& st, const QuestionCard& card, uint64_t id) {
  const int n = int(card.questions.size());
  if (st.q + 1 < n) { st.q++; return; }
  if (card_needs_submit(card)) { st.q = n; return; }
  commit_answer(id, card, st.chosen);
}

void ChatRenderer::commit_answer(uint64_t id, const QuestionCard& card,
                                 const std::vector<std::vector<uint8_t>>& chosen) {
  answer_.tool_id = id;
  answer_.tool = card.tool;
  answer_.card = card;
  answer_.chosen = chosen;
  answer_.free_text = false;
  answer_.free_q = 0;
  answer_.notes.clear();
  if (const QState* st = qstate_of(id)) answer_.notes = st->notes;
  answer_ready_ = true;
}

int ChatRenderer::question_note_target(std::string* header) const {
  if (!question_active()) return -1;
  const uint64_t id = live_question();
  const QuestionCard* c = card(id);
  const QState* st = qstate_of(id);
  if (!c || !st || c->async || c->questions.empty()) return -1;
  // On the Submit step the note is for the last question.
  const int qi = std::clamp(st->q, 0, int(c->questions.size()) - 1);
  if (header) {
    const QuestionSpec& q = c->questions[size_t(qi)];
    *header = !q.header.empty() ? q.header : q.text;
  }
  return qi;
}

const std::string& ChatRenderer::question_note(int qi) const {
  static const std::string none;
  const QState* st = question_active() ? qstate_of(live_question()) : nullptr;
  if (!st || qi < 0 || size_t(qi) >= st->notes.size()) return none;
  return st->notes[size_t(qi)];
}

bool ChatRenderer::set_question_note(int qi, std::string text) {
  if (!question_active()) return false;
  const uint64_t id = live_question();
  const QuestionCard* c = card(id);
  if (!c || c->async || qi < 0 || qi >= int(c->questions.size())) return false;
  QState* st = state_for(id, *c);
  if (st->notes.size() < c->questions.size()) st->notes.resize(c->questions.size());
  while (!text.empty() && std::isspace(uint8_t(text.back()))) text.pop_back();
  st->notes[size_t(qi)] = std::move(text);
  expand_gen_++;  // the note is drawn on the card
  return true;
}

bool ChatRenderer::question_free_text(uint64_t id, int qi) {
  if (!question_live(id)) return false;
  const QuestionCard* c = card(id);
  if (!c || !c->async || qi < 0 || qi >= int(c->questions.size())) return false;
  commit_answer(id, *c, {});
  answer_.free_text = true;
  answer_.free_q = qi;
  return true;
}

bool ChatRenderer::question_choose(uint64_t id, int qi, int oi, bool confirm) {
  if (!question_live(id)) return false;
  const QuestionCard* c = card(id);
  if (!c || qi < 0 || qi >= int(c->questions.size())) return false;
  const QuestionSpec& q = c->questions[qi];
  const int n = int(q.options.size());
  if (oi < 0 || oi >= n) return false;
  QState* st = state_for(id, *c);
  st->q = qi;
  st->cursor[size_t(qi)] = oi;
  if (st->chosen[qi].size() != size_t(n)) st->chosen[qi].assign(size_t(n), 0);
  if (q.multi) {
    st->chosen[qi][size_t(oi)] ^= 1;
    if (confirm) question_advance(*st, *c, id);
    return true;
  }
  // Single-select: one answer replaces the old one and moves on.
  std::fill(st->chosen[qi].begin(), st->chosen[qi].end(), 0);
  st->chosen[qi][size_t(oi)] = 1;
  question_advance(*st, *c, id);
  return true;
}

bool ChatRenderer::question_switch_to(uint64_t id, int qi) {
  const QuestionCard* c = card(id);
  if (!c) return false;
  const int steps = int(c->questions.size()) + (card_needs_submit(*c) ? 1 : 0);
  QState* st = state_for(id, *c);
  st->q = std::clamp(qi, 0, std::max(0, steps - 1));
  return true;
}

bool ChatRenderer::question_submit(uint64_t id) {
  if (!question_live(id)) return false;
  const QuestionCard* c = card(id);
  if (!c) return false;
  QState* st = state_for(id, *c);
  // Skipping directly to Submit must not silently answer a single-select
  // question with the agent's default. Focus the first unanswered question.
  for (size_t qi = 0; qi < c->questions.size(); ++qi) {
    if (!c->questions[qi].multi &&
        std::none_of(st->chosen[qi].begin(), st->chosen[qi].end(), [](uint8_t on) { return on != 0; })) {
      st->q = int(qi);
      return true;
    }
  }
  commit_answer(id, *c, st->chosen);
  return true;
}

bool ChatRenderer::question_key(const KeyEvent& k) {
  if (!question_active()) return false;
  const uint64_t id = live_question();
  const QuestionCard* c = card(id);
  if (!c) return false;
  QState* st = state_for(id, *c);
  const int nq = int(c->questions.size());
  const int steps = nq + (card_needs_submit(*c) ? 1 : 0);
  const bool on_submit = st->q >= nq;
  const QuestionSpec* q = on_submit ? nullptr : &c->questions[size_t(st->q)];
  const int stops = cursor_stops(*c, st->q);
  switch (k.key) {
    case Key::Up:
      if (stops > 0) st->cursor[size_t(st->q)] = (st->cursor[size_t(st->q)] + stops - 1) % stops;
      return true;
    case Key::Down:
      if (stops > 0) st->cursor[size_t(st->q)] = (st->cursor[size_t(st->q)] + 1) % stops;
      return true;
    case Key::Left: st->q = std::max(0, st->q - 1); return true;
    case Key::Right: st->q = std::min(steps - 1, st->q + 1); return true;
    case Key::Tab: st->q = (st->q + 1) % steps; return true;
    case Key::BackTab: st->q = (st->q + steps - 1) % steps; return true;
    case Key::Enter:
      if (on_submit) return question_submit(id);
      if (c->async && st->cursor[size_t(st->q)] >= int(q->options.size()))
        return question_free_text(id, st->q);
      // On a multi-select question Enter toggles, like Space: pressing it on an
      // option and landing on Submit with nothing chosen reads as the choice
      // being lost. Tab or → moves on once the choices are made.
      if (q->multi) return question_choose(id, st->q, st->cursor[size_t(st->q)], false);
      return question_choose(id, st->q, st->cursor[size_t(st->q)], true);
    case Key::Char: {
      // The prompt box stays the user's while an optional question waits:
      // typing "1." there starts a message, it does not pick option one.
      if (c->async) return false;
      if (k.is(' ') && q && q->multi) {
        const int oi = st->cursor[size_t(st->q)];
        if (oi < int(q->options.size())) st->chosen[size_t(st->q)][size_t(oi)] ^= 1;
        return true;
      }
      if (!k.ctrl && !k.alt && k.ch >= '1' && k.ch <= '9' && q) {
        const int oi = int(k.ch - '1');
        if (oi < int(q->options.size())) return question_choose(id, st->q, oi, false);
      }
      return false;
    }
    default: return false;
  }
}

bool ChatRenderer::take_answer(Answer& out) {
  if (!answer_ready_) return false;
  out = std::move(answer_);
  answer_ready_ = false;
  // Choosing to answer in one's own words sends nothing yet.
  if (!out.free_text) sent_.push_back(out.tool_id);
  return true;
}

void ChatRenderer::classify(size_t prepended) {
  const size_t n = conv_.events().size();
  // Claude has no commentary/final phase on its text blocks. A proposal or
  // question can precede a tool call (such as saving memory), so every reply
  // stays visible even when the turn's tool activity is folded.
  const bool keep_replies = conv_.adapter()->id() == "claude";
  const size_t appended = n - prepended - roles_.size();
  if (prepended) {
    zeros_.assign(prepended, 0);
    roles_.prepend(zeros_.data(), zeros_.data() + prepended);
    fold_zeros_.assign(prepended, 0);
    fold_of_.prepend(fold_zeros_.data(), fold_zeros_.data() + prepended);
    open_from_ += prepended;
  }
  if (appended) {
    zeros_.assign(appended, 0);
    roles_.append(zeros_.data(), zeros_.data() + appended);
    fold_zeros_.assign(appended, 0);
    fold_of_.append(fold_zeros_.data(), fold_zeros_.data() + appended);
  }
  // Events laid out already, in this numbering: a change to one is stale rows.
  const size_t laid_from = rows_from_event_ + prepended, laid_to = rows_to_event_ + prepended;
  size_t changed = SIZE_MAX;  // the last laid-out event whose role moved
  const auto set = [&](size_t i, uint8_t role, uint64_t fold) {
    if (roles_[i] == role && fold_of_[i] == fold) return;
    if (i >= laid_from && i < laid_to) changed = changed == SIZE_MAX ? i : std::max(changed, i);
    roles_[i] = role;
    fold_of_[i] = fold;
  };

  const auto blank = [&](const Event& e) {
    return conv_.arena().view(e.text).find_first_not_of(" \t\r\n") == std::string_view::npos;
  };
  const auto silent = [&](const Event& e) {
    return e.kind == EventKind::TurnEnd || e.kind == EventKind::Meta || e.kind == EventKind::QueueAdd ||
           e.kind == EventKind::QueueTake || (e.kind == EventKind::Assistant && !e.bare && blank(e));
  };
  // Where the answer of [s, e) starts: the run of text at its end, after
  // its last step. `e` when it ends on anything else.
  const auto answer_from = [&](size_t s, size_t e) {
    size_t a = e;
    for (size_t i = e; i > s; i--) {
      const Event& ev = conv_.events()[i - 1];
      if (silent(ev)) continue;
      if (ev.kind != EventKind::Assistant) break;
      a = i - 1;
    }
    return a;
  };
  // A question's answer is drawn on its card: it stays out of a fold with it.
  std::vector<uint64_t> asks;
  const auto asked = [&](const Event& ev) {
    return ev.kind == EventKind::Question ||
           (ev.kind == EventKind::ToolResult && std::find(asks.begin(), asks.end(), ev.tool_id) != asks.end());
  };
  const auto finish = [&](size_t s, size_t e, bool ended) {
    asks.clear();
    for (size_t i = s; i < e; i++)
      if (conv_.events()[i].kind == EventKind::Question) asks.push_back(conv_.events()[i].tool_id);
    const size_t a = ended ? answer_from(s, e) : e;
    const bool answered = a < e;
    size_t head = SIZE_MAX;
    uint64_t id = 0;
    if (answered)
      for (size_t i = s; i < a; i++) {
        const Event& ev = conv_.events()[i];
        // A question, a chart, a notice and agents' messages are said in
        // the open: they stay.
        if ((keep_replies && ev.kind == EventKind::Assistant) ||
            asked(ev) || ev.kind == EventKind::Chart || ev.kind == EventKind::Notice ||
            ev.kind == EventKind::Peer || spawns_agents(ev) || (ev.kind == EventKind::Image && !ev.tool_id) ||
            silent(ev))
          continue;
        head = i;
        // Named by where its first step is in the file, which outlives the window.
        id = kFoldBit | uint64_t(conv_.file().line_offset(ev.src_line));
        break;
      }
    for (size_t i = s; i < e; i++) {
      const Event& ev = conv_.events()[i];
      if (answered && i >= a) {
        set(i, ev.kind == EventKind::Assistant ? kAnswer : 0, 0);
        continue;
      }
      uint8_t role = ev.kind == EventKind::Assistant ? kWork : 0;
      const bool folds = head != SIZE_MAX && i >= head && !asked(ev) &&
                         !(keep_replies && ev.kind == EventKind::Assistant) &&
                         ev.kind != EventKind::Chart && ev.kind != EventKind::Notice && ev.kind != EventKind::Peer &&
                         !spawns_agents(ev) &&
                         !(ev.kind == EventKind::Image && !ev.tool_id) && !silent(ev);
      if (folds) role |= kFolded | (i == head ? kFoldHead : 0);
      set(i, role, folds ? id : 0);
    }
  };
  // A turn runs from a message of yours to the next, or to the end the agent
  // records. Claude records an end after its thinking as well as after the
  // text, and codex after its final message and again when the task is
  // done: an end with no text before it ends nothing. Nor does a cancelled
  // one, whose last words were not an answer.
  //
  // Only what the new events can have changed is worked out again: older
  // history changes the turns up to the first that ends inside what was
  // there before, and new events the turn that was still open.
  size_t s = prepended ? 0 : std::min(open_from_, n);
  const size_t stop_at = prepended ? prepended : SIZE_MAX;
  bool stopped = false;
  for (size_t i = s; i < n; i++) {
    const Event& ev = conv_.events()[i];
    size_t a = i;
    if (ev.kind == EventKind::User) {
      finish(s, i, false);
    } else if (ev.kind == EventKind::TurnEnd && ev.ok && (a = answer_from(s, i)) < i) {
      finish(s, i, true);
    } else {
      continue;
    }
    s = i + 1;
    if (i >= stop_at && a >= stop_at) {
      stopped = true;
      break;
    }
  }
  if (!stopped) {
    finish(s, n, false);
    open_from_ = s;
  }

  if (changed == SIZE_MAX) return;
  if (!prepended || rows_from_event_ != 0) {
    // A turn that just ended: laid out again whole, once per turn.
    relayout_ = true;
    return;
  }
  // Older history came in at the front. Only the turn it completed can have
  // changed, and its rows are the first ones: those are laid out again, not
  // the window. Scrolling back through a long chat does this at every step.
  const uint32_t line = conv_.events()[changed].src_line;
  size_t drop = 0;
  while (drop < rows_.size() && rows_[drop].src_line <= line) drop++;
  rows_.pop_front(drop);
  size_t from = changed + 1;
  while (from < laid_to && conv_.events()[from].src_line <= line) from++;
  rows_from_event_ = from - prepended;  // in the old numbering, as ensure_rows expects
}

void ChatRenderer::strip_folded(size_t count, size_t mark) {
  const auto bare = [&](size_t i) {
    const Event& e = conv_.events()[i];
    return (roles_[i] & kFolded) && !expanded(fold_of_[i]) && e.kind != EventKind::QueueAdd &&
           e.kind != EventKind::QueueTake && e.kind != EventKind::Image;  // a picture may show in a fold
  };
  size_t i = 0;
  while (i < count && !bare(i)) i++;
  if (i == count) return;
  // What stays is copied out, the batch's text dropped, and that put back.
  std::string keep;
  std::vector<std::pair<Str*, size_t>> moved;
  for (i = 0; i < count; i++) {
    Event& e = conv_.events()[i];
    const bool drop = bare(i);
    for (Str* s : {&e.text, &e.name, &e.summary, &e.detail}) {
      if (s->len == 0 || s->off < mark) continue;
      if (drop) {
        *s = Str{0, s == &e.detail ? 1u : 0u};
        continue;
      }
      moved.push_back({s, keep.size()});
      keep.append(conv_.arena().view(*s));
    }
    if (drop) e.bare = 1;
  }
  conv_.arena().truncate(mark);
  const Str at = conv_.arena().add(keep);
  for (auto& [s, off] : moved) s->off = at.off + uint32_t(off);
}

// "▸ 14 steps · 5 edits · 1 failed · 3 comments": what a folded turn did.
void ChatRenderer::layout_fold(size_t index, int w) {
  const uint64_t id = fold_of_[index];
  size_t steps = 0, edits = 0, failed = 0, comments = 0, thoughts = 0;
  for (size_t i = index; i < conv_.events().size(); i++) {
    if (roles_[i] & kAnswer) break;
    if (fold_of_[i] != id) continue;
    const Event& e = conv_.events()[i];
    if (e.kind == EventKind::ToolCall) {
      steps++;
      if (!e.detail.empty()) edits++;
    } else if ((e.kind == EventKind::ToolResult || e.kind == EventKind::TaskStatus) && !e.ok) {
      failed++;
    } else if (e.kind == EventKind::Assistant) {
      comments++;
    } else if (e.kind == EventKind::Thinking && rows_density_ == Density::Normal &&
               (e.bare || conv_.arena().view(e.text).find_first_not_of(" \t\r\n") != std::string_view::npos)) {
      thoughts++;
    }
  }
  // Only thinking: nothing to show at this density, and nothing to fold.
  if (!steps && !failed && !comments && !thoughts) return;
  std::string s = expanded(id) ? "\xE2\x96\xBE " : "\xE2\x96\xB8 ";  // ▾ ▸
  const auto part = [&](size_t v, const char* one, const char* many) {
    if (!v) return;
    if (s.size() > 4) s += " \xC2\xB7 ";
    s += std::to_string(v) + " " + (v == 1 ? one : many);
  };
  part(steps, "step", "steps");
  part(edits, "edit", "edits");
  part(failed, "failed", "failed");
  part(comments, "comment", "comments");
  if (thoughts) {
    if (s.size() > 4) s += " \xC2\xB7 ";
    s += "Thinking";
  }
  rows_.push_back(Row{0, 0, cur_line_, 0, 0, RowStyle::Gap, Gutter::None});
  uint32_t off = scratch_.open();
  put_oneline(scratch_, s, std::max(4, w - 2));
  emit_scratch(scratch_.close(off), RowStyle::Fold, 0, id, 0, 0xFF);
}

bool ChatRenderer::unfold_line(uint32_t line) {
  for (size_t i = 0; i < conv_.events().size(); i++)
    if (conv_.events()[i].src_line == line && (roles_[i] & kFolded) && !expanded(fold_of_[i])) {
      toggle(fold_of_[i]);
      if (reload_) {
        reload_ = false;
        reanchor(std::min<size_t>(size_t(line) + 40, conv_.file().line_count()));
      }
      return true;
    }
  return false;
}

void ChatRenderer::restore_anchor(uint32_t line, int into, int w, int h, const Filters& f) {
  restoring_ = line;
  size_t need = size_t(h + scroll_);
  for (int guard = 0; guard < 64; guard++) {
    ensure_rows(w, need, f);
    if (rows_.empty() || rows_[0].src_line < restoring_ || rows_.size() < need) break;
    need += size_t(h) * 4;
  }
  line = std::exchange(restoring_, UINT32_MAX);
  size_t idx = rows_.size();
  for (size_t i = 0; i < rows_.size(); i++)
    if (rows_[i].src_line >= line) {
      idx = i;
      break;
    }
  if (idx == rows_.size()) return;
  // Into the line's rows only while they are the same line.
  if (rows_[idx].src_line == line)
    for (int k = 0; k < into && idx + 1 < rows_.size() && rows_[idx + 1].src_line == line; k++) idx++;
  scroll_ = std::max(0, int(rows_.size()) - h - int(idx));
}

void ChatRenderer::layout_appended(int w, const Filters& f) {
  for (; rows_to_event_ < conv_.events().size(); rows_to_event_++) {
    if (laid_out(rows_to_event_, f)) layout_event(rows_to_event_, w, f);
  }
}

void ChatRenderer::ensure_rows(int w, size_t needed, const Filters& f) {
  if (w != rows_w_ || f.density != rows_density_ || expand_gen_ != rows_gen_ ||
      math::generation() != rows_math_gen_ || links::generation() != rows_links_gen_ ||
      render_settings_generation() != rows_settings_gen_) {
    rows_links_gen_ = links::generation();
    rows_settings_gen_ = render_settings_generation();
    rows_w_ = w;
    rows_density_ = f.density;
    rows_gen_ = expand_gen_;
    // Equations laid out as images, or as Unicode, for another terminal.
    rows_math_gen_ = math::generation();
    invalidate_rows();
  }

  // Events appended by a live transcript extend the layout at the bottom.
  layout_appended(w, f);

  // Scrolling back extends it at the top. An event is laid out onto the back of
  // rows_ (that is where layout_event writes) and then moved to the front. It
  // has to be *moved*, not rotated: std::rotate touches every row in the deque,
  // so rotating once per event makes scrolling back quadratic in window size.
  //
  // Growth stops at the memory budget rather than running to the head of the
  // file. The viewport then sits at the oldest loaded row, trim_window()
  // re-anchors there, and the next scroll continues from that point — the
  // window slides through the file instead of accumulating it.
  while (rows_.size() < needed && conv_.arena().bytes() < kArenaBudget) {
    if (rows_from_event_ == 0) {
      if (conv_.parsed_from() == 0 && conv_.file().complete()) {
        // Nothing older exists. The screen can still be short of rows after a
        // seek near the start of a file, where the opening lines carry no
        // conversation, so take material from the other direction instead of
        // leaving the view empty.
        if (conv_.parsed_to() >= conv_.file().line_count()) break;
        const size_t before_fwd = conv_.parsed_to();
        grow_forwards(kChunkLines);
        layout_appended(w, f);
        if (conv_.parsed_to() == before_fwd) break;
        continue;
      }
      size_t before = conv_.events().size();
      grow_backwards();
      size_t added = conv_.events().size() - before;
      rows_from_event_ += added;
      rows_to_event_ += added;
      // Running out of older material is decided at the top of the loop, which
      // can still fall forward instead of giving up on an empty screen.
      continue;
    }
    if (!laid_out(--rows_from_event_, f)) continue;
    const size_t at = rows_.size();
    layout_event(rows_from_event_, w, f);
    const size_t added = rows_.size() - at;
    if (added) {
      moved_.assign(rows_.begin() + long(at), rows_.end());
      rows_.resize(at);
      rows_.prepend(moved_.data(), moved_.data() + moved_.size());
    }
  }
}

// Re-anchors the window at whatever is on screen and throws the rest away. The
// viewport is unchanged afterwards: the re-seeded window ends at the line the
// viewport ended on, so scroll_ returns to zero meaning "bottom of the window".
void ChatRenderer::trim_window() {
  if (conv_.arena().bytes() < kArenaBudget || rows_.empty()) return;

  const int total = int(rows_.size());
  const int bottom = std::clamp(total - scroll_ - 1, 0, total - 1);
  const uint32_t keep_line = rows_[size_t(bottom)].src_line;

  reanchor(size_t(keep_line) + 1);
  trims_++;
  conv_.file().release_pages();
}

// ------------------------------------------------------------------ outline

uint64_t ChatRenderer::view_offset() const {
  if (!conv_.file().is_open() || conv_.file().line_count() == 0) return 0;
  const uint32_t line = viewport_line(last_h_);
  return conv_.file().line_offset(std::min<size_t>(line, conv_.file().line_count() - 1));
}

void ChatRenderer::seek_fraction(double f) {
  if (!conv_.file().is_open() || conv_.file().size_bytes() == 0) return;
  f = std::clamp(f, 0.0, 1.0);
  const size_t target = size_t(f * double(conv_.file().size_bytes()));
  conv_.index_back_to(target);
  reanchor(conv_.file().line_at_byte(target) + 1);
}

void ChatRenderer::set_find_query(std::string q) {
  if (q == find_q_) return;
  find_q_ = std::move(q);
  find_fold_ = text::fold(find_q_);
  find_done_ = false;
  find_lines_.clear();
  find_tools_.clear();
  find_cur_ = -1;
  find_line_ = UINT32_MAX;
  pending_find_ = 0;
}

void ChatRenderer::clear_find() { set_find_query({}); }

void ChatRenderer::reveal(uint64_t offset, std::string query) {
  set_find_query(std::move(query));
  pending_reveal_ = offset;
}

void ChatRenderer::compute_matches(const Filters& f) {
  conv_.index_back_to(0);
  find_lines_.clear();
  find_tools_.clear();
  Arena tmp;
  std::vector<Event> evs;
  // Thinking is visible at Normal (preview, or inside an opened fold) and Full.
  const SearchScope scope{f.density != Density::Minimal, f.show_tools(), f.show_meta()};
  const size_t n = conv_.file().line_count();
  constexpr size_t kSlab = 4096;
  for (size_t i = 0; i < n; i++) {
    if (i % kSlab == 0) conv_.file().will_read(i, std::min(n, i + kSlab));
    const std::string_view line = conv_.file().line(i);
    // The raw line first: most lines are rejected by one scan, unparsed.
    if (text::find_folded(line, find_fold_) == std::string_view::npos) continue;
    tmp.clear();
    evs.clear();
    conv_.adapter()->parse(line, tmp, evs);
    for (const Event& e : evs) {
      if (!in_scope(e.kind, scope)) continue;
      const auto has = [&](Str s) {
        return text::find_folded(tmp.view(s), find_fold_) != std::string_view::npos;
      };
      const bool shown = has(e.text) || has(e.summary) || has(e.name);
      if (!shown && !has(e.detail)) continue;
      // Hidden until its call is opened: a collapsed result, a diff, and the
      // rest of a command a collapsed call cuts to one line.
      const bool folded = (e.kind == EventKind::ToolResult && !f.show_results()) ||
                          e.kind == EventKind::ToolCall;
      find_lines_.push_back(uint32_t(i));
      find_tools_.push_back(folded ? e.tool_id : 0);
      break;
    }
  }
  find_done_ = true;
  find_upto_ = n;
}

uint32_t ChatRenderer::viewport_line(int h) const {
  if (rows_.empty()) return uint32_t(conv_.parsed_to());
  const int total = int(rows_.size());
  const int first = std::max(0, total - h - scroll_);
  return rows_[size_t(std::min(total - 1, first + h / 2))].src_line;
}

void ChatRenderer::show_line(uint32_t line, int w, int h, const Filters& f) {
  if (line < conv_.parsed_from() || line >= conv_.parsed_to())
    reanchor(std::min<size_t>(size_t(line) + 40, conv_.file().line_count()));
  // Lay out older rows until the line's first row is in, or nothing is left.
  size_t need = size_t(h);
  for (int guard = 0; guard < 64; guard++) {
    ensure_rows(w, need, f);
    // A line in a folded turn is shown by opening the fold.
    if (folding(f) && unfold_line(line)) continue;
    if (!rows_.empty() && rows_[0].src_line < line) break;
    if (rows_.size() < need) break;
    need += size_t(h) * 4;
  }
  size_t idx = rows_.size();
  for (size_t i = 0; i < rows_.size(); i++)
    if (rows_[i].src_line >= line) { idx = i; break; }
  if (idx == rows_.size()) return;
  // In a long message, the row the match is on, not the message's first.
  if (!find_fold_.empty())
    for (size_t i = idx; i < rows_.size() && rows_[i].src_line == line; i++) {
      row_text_.clear();
      for (uint16_t k = 0; k < rows_[i].seg_count; k++) row_text_ += seg_text(segs_[rows_[i].seg_first + k]);
      if (text::find_folded(row_text_, find_fold_) != std::string_view::npos) { idx = i; break; }
    }
  const int first = std::max(0, int(idx) - h / 3);
  scroll_ = std::max(0, int(rows_.size()) - h - first);
}

void ChatRenderer::resolve_moves(int w, int h, const Filters& f) {
  if (pending_reveal_ != UINT64_MAX) {
    const size_t byte = size_t(pending_reveal_);
    pending_reveal_ = UINT64_MAX;
    // Count the chat's matches now, so the bar reads "3 of 17" from the start
    // and the next step goes on from this one. Counting indexes the whole
    // file, which renumbers lines: the line is looked up only after it.
    if (!find_fold_.empty()) compute_matches(f);
    else conv_.index_back_to(byte);
    find_line_ = uint32_t(conv_.file().line_at_byte(byte));
    if (!find_fold_.empty()) {
      const auto it = std::lower_bound(find_lines_.begin(), find_lines_.end(), find_line_);
      find_cur_ = it != find_lines_.end() && *it == find_line_ ? int(it - find_lines_.begin()) : -1;
      if (find_cur_ >= 0)
        if (const uint64_t tool = find_tools_[size_t(find_cur_)]; tool && !expanded(tool)) toggle(tool);
    }
    show_line(find_line_, w, h, f);
  }
  if (pending_find_) {
    const int dir = pending_find_;
    pending_find_ = 0;
    if (!find_done_ || find_upto_ != conv_.file().line_count()) {
      const uint32_t keep = find_cur_ >= 0 ? find_lines_[size_t(find_cur_)] : UINT32_MAX;
      compute_matches(f);
      find_cur_ = -1;
      if (keep != UINT32_MAX) {
        const auto it = std::lower_bound(find_lines_.begin(), find_lines_.end(), keep);
        if (it != find_lines_.end() && *it == keep) find_cur_ = int(it - find_lines_.begin());
      }
    }
    const int n = int(find_lines_.size());
    if (n == 0) {
      find_cur_ = -1;
      find_line_ = UINT32_MAX;
    } else {
      if (find_cur_ < 0) {
        // The first step goes from what is on screen, not from either end.
        const uint32_t at = viewport_line(h);
        if (dir < 0) {
          const auto it = std::upper_bound(find_lines_.begin(), find_lines_.end(), at);
          find_cur_ = it == find_lines_.begin() ? n - 1 : int(it - find_lines_.begin()) - 1;
        } else {
          const auto it = std::upper_bound(find_lines_.begin(), find_lines_.end(), at);
          find_cur_ = it == find_lines_.end() ? 0 : int(it - find_lines_.begin());
        }
      } else {
        find_cur_ = (find_cur_ + dir + n) % n;
      }
      find_line_ = find_lines_[size_t(find_cur_)];
      const uint64_t tool = find_tools_[size_t(find_cur_)];
      if (tool && !expanded(tool)) toggle(tool);
      show_line(find_line_, w, h, f);
    }
  }
  if (pending_user_) {
    const int dir = pending_user_;
    pending_user_ = 0;
    const auto starts_user = [&](size_t i) {
      return rows_[i].gutter == Gutter::User && (i == 0 || rows_[i - 1].gutter != Gutter::User);
    };
    int first = std::max(0, int(rows_.size()) - h - scroll_);
    long target = -1;
    if (dir < 0) {
      for (int guard = 0; guard < 256 && target < 0; guard++) {
        for (long i = long(first) - 1; i >= 0; i--)
          if (starts_user(size_t(i))) { target = i; break; }
        if (target >= 0) break;
        // Nothing above: lay out older history and look again.
        const size_t before = rows_.size();
        ensure_rows(w, rows_.size() + size_t(h) * 4, f);
        if (rows_.size() == before) break;
        first += int(rows_.size() - before);
      }
      if (target < 0) target = 0;  // the top: no older message
    } else {
      // The message a previous jump put at the top sits one row down.
      for (size_t i = size_t(first) + 2; i < rows_.size(); i++)
        if (starts_user(i)) { target = long(i); break; }
    }
    if (target < 0) {
      scroll_ = 0;
    } else {
      const int top = std::max(0, int(target) - 1);  // one row of context above
      scroll_ = std::max(0, int(rows_.size()) - h - top);
    }
  }
}

void ChatRenderer::seek_from_bar(int thumb_top) {
  const int span = std::max(1, last_h_ - bar_h_);
  seek_fraction(double(std::clamp(thumb_top, 0, span)) / double(span));
}

void ChatRenderer::render(Painter& p, const Theme& th, const Filters& f) {
  last_h_ = p.height();
  selection_view_.area = p.rect();
  selection_view_.key = conv_.path();
  selection_view_.rows.clear();
  p.clear(Style{th.text, th.panel});

  const bool linked = conv_.file().is_open();
  if (!linked && unlinked_.empty()) {
    p.text(1, 0, "no transcript yet", Style{th.dim, th.panel});
    return;
  }
  if (linked && !conv_.adapter()) {
    p.text(1, 0, "no adapter for this agent — raw view only", Style{th.dim, th.panel});
    return;
  }

  // A call whose subagents had not shown yet, looked at once a second while
  // it runs: once they have, the chat is laid out again with them.
  if (linked && !awaiting_runs_.empty()) {
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - runs_checked_ms_ >= 1000) {
      runs_checked_ms_ = now;
      thread_local std::vector<SubagentRun> found;
      bool appeared = false;
      std::erase_if(awaiting_runs_, [&](uint64_t id) {
        found.clear();
        conv_.adapter()->call_subagents(conv_.path(), {}, id, found);
        appeared |= !found.empty();
        return !found.empty() || !tool_pending(id);
      });
      if (appeared) invalidate_rows();
    }
  }

  const int w = std::max(4, p.width() - 3);
  // Last frame's draft comes off before anything lays out: new rows go under
  // the transcript, and the draft goes back under them.
  const size_t draft_before = draft_rows_;
  drop_draft_rows();
  if (!linked) layout_unlinked(w);
  else {
  check_chart_files();
  // A zoomed image fills the pane: a pane that changed height lays it out again.
  if (const int zr = std::max(8, p.height() - 2); zr != chart_env_.zoom_rows) {
    chart_env_.zoom_rows = zr;
    if (!zoom_.empty()) relayout_ = true;
  }
  // Full density shows every step; a window first loaded folded may have
  // dropped their text, so read it again rather than leave bare rows.
  if (f.density == Density::Full && rows_density_ != Density::Full && !reload_) {
    for (const Event& e : conv_.events())
      if (e.bare) { reload_ = true; break; }
  }
  // A relayout under someone reading back through the chat, or a fold opened
  // or closed, keeps the line at the top of the view where it was; one at
  // the bottom, a turn folding as it ends, stays at the bottom.
  const bool toggled = expand_gen_ != rows_gen_ && w == rows_w_ && f.density == rows_density_;
  Anchor anchor;
  if ((relayout_ && scroll_ > 0) || toggled || reload_) anchor = top_anchor(p.height());
  // A zoom let go: the view goes back to where it was before the zoom.
  if (zoom_.empty() && zoom_back_.line != UINT32_MAX) anchor = std::exchange(zoom_back_, {});
  if (reload_) {
    reload_ = false;
    reanchor(conv_.parsed_to());
  }
  if (relayout_) {
    relayout_ = false;
    invalidate_rows();
  }
  if (anchor.line != UINT32_MAX) restore_anchor(anchor.line, anchor.into, w, p.height(), f);
  ensure_rows(w, size_t(2 * p.height() + scroll_), f);
  // Resolve after loading the lazy transcript window, including on the first
  // frame. When the call finishes, its history row becomes visible again.
  uint64_t activity_tool = 0;
  if (activity_bar_) in_flight_tool(nullptr, nullptr, &activity_tool);
  if (activity_tool != activity_tool_) {
    activity_tool_ = activity_tool;
    invalidate_rows();
    ensure_rows(w, size_t(2 * p.height() + scroll_), f);
  }

  resolve_moves(w, p.height(), f);
  reveal_zoomed(p.height());
  }
  layout_draft(w, f);
  // Read back through the chat, the view stays put while the draft grows.
  if (scroll_ > 0) scroll_ = std::max(0, scroll_ + int(draft_rows_) - int(draft_before));

  const int total = int(rows_.size());
  scroll_ = std::clamp(scroll_, 0, std::max(0, total - p.height()));
  // A conversation shorter than the pane starts at the top and grows down —
  // the opening messages should read from the first line, not float against
  // the bottom edge.
  const int first = std::max(0, total - p.height() - scroll_);
  last_pad_ = 0;

  // Save identities for the frame before trim_window() can drop its layout.
  // File offsets stay stable when older transcript lines are indexed.
  int into = 0;
  if (first < total)
    for (int i = first; i > 0 && rows_[size_t(i - 1)].src_line == rows_[size_t(first)].src_line; --i) ++into;
  for (int i = first; i < std::min(total, first + p.height()); ++i) {
    if (i > first) into = rows_[size_t(i)].src_line == rows_[size_t(i - 1)].src_line ? into + 1 : 0;
    selection_view_.rows.push_back({conv_.file().line_offset(rows_[size_t(i)].src_line), into});
  }

  question_hits_.clear();
  link_hits_.clear();
  image_hits_.clear();
  Style cache[kRowStyles];
  for (int i = 0; i < kRowStyles; i++) cache[i] = base_style(i, th);

  for (int row = 0; row < p.height(); row++) {
    size_t i = size_t(first + row);
    if (i >= rows_.size()) break;
    const Row& r = rows_[i];

    // A user turn is a block, so its tint runs the full width of the pane —
    // a background that stops at the end of the text reads as ragged
    // highlighting rather than as a surface.
    const int ry = row;
    const bool tinted = r.gutter == Gutter::User;
    const Color bg = tinted ? th.user_bg : th.panel;
    if (tinted) p.fill(Rect{1, ry, p.width() - 2, 1}, Style{th.text, bg});
    // The bars mark who is speaking; a copy of the turn leaves them out.
    if (r.gutter == Gutter::User) p.put(1, ry, U'▌', Style{th.user, bg, attr::kBold | attr::kDecor});
    if (r.gutter == Gutter::Answer) p.put(1, ry, U'▎', Style{th.accent, bg, attr::kBold | attr::kDecor});

    // A tool call's bullet is drawn here: a spinner while it waits on its
    // result, otherwise the expand/collapse marker. Keeping it out of the
    // laid-out text lets the animation run without re-laying-out anything.
    const bool in_flight = working_ && r.base == RowStyle::Tool && tool_pending(r.tool_id);
    // A subagent's row: a spinner while it runs — its call still waiting on
    // it, or the agent's background work naming it — and an arrow after.
    if (r.run) {
      const SubagentRun& run = runs_[r.run - 1];
      const bool running =
          (working_ && tool_pending(r.tool_id)) ||
          std::find(running_agents_.begin(), running_agents_.end(), run.id) != running_agents_.end();
      p.put(4, ry, running ? spin_ : U'\u21B3', Style{running ? th.working : th.dim, bg, attr::kBold});  // ↳
    }
    if (r.base == RowStyle::Tool && r.tool_id) {
      const char32_t mark =
          in_flight ? spin_ : (expanded(r.tool_id) ? U'\u25BE' : U'\u25B8');
      p.put(2, ry, mark, Style{in_flight ? th.working : th.tool, bg, attr::kBold});
    }

    // A question option paints its own cursor and check from the live state, so
    // moving the choice never has to re-lay-out the transcript.
    const bool question_editable = question_live(r.tool_id);
    bool option_on = false;  // a chosen option, whose label is lit as well as checked
    const bool question_sent = (has_pending_question() || async_slot(r.tool_id)) &&
        std::find(sent_.begin(), sent_.end(), r.tool_id) != sent_.end();
    if (r.tool_id && r.opt != 0xFF && (question_editable || question_sent)) {
      const QState* st = qstate_of(r.tool_id);
      const QuestionCard* qc = card(r.tool_id);
      if (st && qc) {
        const int nq = int(qc->questions.size());
        if (question_editable)
          question_hits_.push_back(QHit{Rect{0, ry, w, 1}, r.tool_id, r.q, r.opt});
        if (r.opt == 0xFD) {
          // A question header: mark the one currently being answered.
          if (question_editable && st->q == r.q) p.put(0, ry, U'\u25B8', Style{th.accent, bg, attr::kBold});
        } else if (r.opt == 0xFE) {
          if (question_editable && st->q >= nq) p.put(0, ry, U'\u276F', Style{th.accent, bg, attr::kBold});
        } else if (r.opt == 0xFC) {
          // The own-words row sits one stop past the last option.
          if (question_editable && st->q == r.q && r.q < st->cursor.size() && r.q < nq &&
              st->cursor[r.q] == int(qc->questions[r.q].options.size()))
            p.put(0, ry, U'\u276F', Style{th.accent, bg, attr::kBold});
        } else if (r.q < nq) {
          const bool multi = qc->questions[r.q].multi;
          const bool on = r.opt < st->chosen[r.q].size() && st->chosen[r.q][r.opt];
          option_on = on;
          // A wrapped option's later rows light up with it but carry no
          // cursor or check of their own.
          if (!r.cont) {
            if (question_editable && st->q == r.q && r.q < st->cursor.size() && st->cursor[r.q] == r.opt)
              p.put(0, ry, U'\u276F', Style{th.accent, bg, attr::kBold});
            const char32_t mark =
                multi ? (on ? U'\u2611' : U'\u2610') : (on ? U'\u25C9' : U'\u25CB');
            p.put(2, ry, mark,
                  Style{on ? th.accent : th.dim, bg, on ? attr::kBold : attr::kNone});
          }
        }
      }
    }

    // A code block's rows share one surface, from its indent to the edge.
    if (r.code) p.fill(Rect{r.indent + 2, ry, std::max(0, p.width() - 1 - (r.indent + 2)), 1},
                       Style{th.code_text, th.code_bg});
    // A diff's added and removed lines, tinted across.
    const Color tint_bg = r.tint == 1 ? th.added_bg : r.tint == 2 ? th.removed_bg : bg;
    if (r.tint) p.fill(Rect{r.indent + 2, ry, std::max(0, p.width() - 1 - (r.indent + 2)), 1}, Style{th.text, tint_bg});
    int x = r.indent + 2;
    for (uint16_t k = 0; k < r.seg_count; k++) {
      const md::Seg& sg = segs_[r.seg_first + k];
      if (x >= p.width() - 1) break;
      // An equation's row: placeholder cells naming the image and the cell
      // within it. The terminal draws the picture; clipping at the pane's edge
      // just leaves its right side off.
      if (uint32_t id; sg.ink == md::Ink::MathImage) {
        int irow, icols, icol;
        if (md::image_ref(scratch_, sg, &id, &irow, &icols, &icol)) {
          const Style ist{Color(id), bg, attr::kImage};
          for (int c = 0; c < icols && x + c < p.width() - 1; c++)
            p.put(x + c, ry, char32_t(uint32_t(irow) << 16 | uint32_t(icol + c)), ist);
          image_hits_.push_back(ImageHit{Rect{x, ry, std::min(icols, p.width() - 1 - x), 1}, id});
          x += icols;
          continue;
        }
      }
      Style st = ink_style(cache[int(r.base)], sg.ink, th);
      if (in_flight) st.fg = th.working;  // an executing tool reads as live
      // A check glyph alone is too small to scan a list by, and some fonts
      // draw ☐ and ☑ nearly alike.
      if (option_on) { st.fg = th.accent; st.a |= attr::kBold; }
      // Code blocks have their own surface; inline code is a chip of it.
      // A meter keeps the track its ink gave it.
      if (sg.ink != md::Ink::Meter) st.bg = r.code || sg.ink == md::Ink::Code ? th.code_bg : bg;
      if (r.tint) {
        st.a &= uint16_t(~attr::kItalic);  // code, not an aside: upright, whatever the row's style
        st.bg = (sg.attr & md::kAttrStrong) ? (r.tint == 1 ? th.added_strong : th.removed_strong) : tint_bg;
        if (st.fg == th.dim && sg.ink >= md::Ink::CodeText && sg.ink <= md::Ink::CodeMark) st.fg = th.code_text;
      }
      // A block's padding, wrap marks and label are not code: a selection
      // skips them, and a wrap mark joins its row back onto the one above.
      if (sg.ink == md::Ink::CodeMark) {
        st.a |= attr::kDecor;
        if (seg_text(sg) == "\xE2\x86\xAA") st.a |= attr::kJoin;
      }
      // Nor is a quote's bar part of what it quotes.
      if (seg_text(sg) == md::kQuoteBar) st.a |= attr::kDecor;
      if (sg.attr) {
        if (sg.attr & md::kAttrBold) st.a |= attr::kBold;
        if (sg.attr & md::kAttrDim) st.a |= attr::kDim;
        if (sg.attr & md::kAttrItalic) st.a |= attr::kItalic;
        if (sg.attr & md::kAttrUnderline) st.a |= attr::kUnderline;
        if (sg.attr & md::kAttrStrike) st.a |= attr::kStrike;
      }
      if (sg.paint) {
        // The output's own colours, exactly; its palette colours are the theme's.
        const md::Paint pt = md::paint(sg.paint);
        const auto colour = [&](Color c) {
          const int n = md::palette_index(c);
          return n >= 0 ? th.ansi[n] : c;
        };
        if (pt.fg != kDefaultColor) st.fg = colour(pt.fg);
        if (pt.bg != kDefaultColor) st.bg = colour(pt.bg);
      }
      if (sg.link) {
        // A link in code keeps its colour; the underline says it is one.
        st.a |= attr::kUnderline;
        p.set_link(sg.link);
      }
      const int drawn = p.text_clipped(x, ry, seg_text(sg), st, p.width() - 1 - x);
      if (sg.link) {
        p.set_link(0);
        link_hits_.push_back(LinkHit{Rect{x, ry, drawn, 1}, sg.link});
      }
      x += drawn;
    }
    // Search matches, lit over the text just drawn; the current one harder.
    if (!find_fold_.empty() && r.seg_count) {
      row_text_.clear();
      for (uint16_t k = 0; k < r.seg_count; k++) row_text_ += seg_text(segs_[r.seg_first + k]);
      const std::string_view rt = row_text_;
      const bool current = r.src_line == find_line_;
      const Style lit{th.bg, current ? th.attention : th.accent, attr::kBold};
      for (size_t at = 0; (at = text::find_folded(rt, find_fold_, at)) != std::string_view::npos;
           at += find_fold_.size()) {
        const int mx = r.indent + 2 + text::str_width(rt.substr(0, at));
        if (mx >= p.width() - 1) break;
        p.text_clipped(mx, ry, rt.substr(at, find_fold_.size()), lit, p.width() - 1 - mx);
      }
    }
  }

  // Position is reported against the file, not against the parsed window. With
  // tail-first indexing the window is a sliver of a large transcript, and a bar
  // measured against it claims you are at the top when you are at the end.
  const bool fits = conv_.file().complete() && conv_.parsed_from() == 0 &&
                    conv_.parsed_to() == conv_.file().line_count() && total <= p.height();
  if (!fits && p.width() > 2 && !rows_.empty() && conv_.file().size_bytes() > 0) {
    const size_t bytes = conv_.file().size_bytes();
    const uint32_t top_line = rows_[size_t(first)].src_line;
    const uint32_t bot_line = rows_[size_t(std::min(total - 1, first + p.height() - 1))].src_line;
    const double a = double(conv_.file().line_offset(top_line)) / double(bytes);
    const double b = double(conv_.file().line_offset(size_t(bot_line) + 1)) / double(bytes);

    const int h = p.height();
    const int bar_h = std::max(1, int((b - a) * h + 0.5));
    // Positioned across the travel the thumb actually has, so that dragging it
    // to a spot and reading the spot back agree.
    const int bar_y = std::clamp(int(a * double(h - bar_h) + 0.5), 0, std::max(0, h - bar_h));
    thumb_frac_ = a;
    bar_col_ = p.width() - 1;
    bar_y_ = bar_y;
    bar_h_ = bar_h;

    const Color thumb = dragging_ ? th.accent : th.dim;
    for (int y = 0; y < h; y++) {
      const bool on = y >= bar_y && y < bar_y + bar_h;
      p.put(bar_col_, y, on ? U'▐' : U'│', Style{on ? thumb : th.border, th.panel, attr::kDecor});
    }
  } else {
    bar_col_ = -1;
  }

  // Pictures a screen above and below the view are made ready before they
  // scroll in, so reading back through a chat finds them drawn.
  if (math::config().kitty) {
    uint32_t last = 0;
    for (int i = std::max(0, first - p.height()); i < std::min(total, first + 2 * p.height()); i++) {
      const Row& r = rows_[size_t(i)];
      for (uint16_t k = 0; k < r.seg_count; k++) {
        const md::Seg& sg = segs_[r.seg_first + k];
        uint32_t id;
        int irow, icols;
        if (sg.ink != md::Ink::MathImage || !md::image_ref(scratch_, sg, &id, &irow, &icols) || id == last) continue;
        last = id;
        math::prefetch(id);
      }
    }
  }

  trim_window();
}

// A model id carries its vendor for machines, not for readers: the strip is
// short and "opus-5" is as unambiguous here as "claude-opus-5".
static std::string_view short_value(std::string_view key, std::string_view v) {
  if (key != "model") return v;
  for (std::string_view prefix : {"claude-", "anthropic/", "openai/"})
    if (v.size() > prefix.size() && v.compare(0, prefix.size(), prefix) == 0)
      return v.substr(prefix.size());
  return v;
}

void ChatRenderer::render_chips(Painter& p, const Theme& th, std::vector<Chip>& hits) const {
  hits.clear();
  // A background of its own, not the chat's: this strip is controls, not
  // conversation, and the two must never read as one continuous block.
  p.clear(Style{th.dim, th.strip_bg});
  if (conv_.state().fields.empty()) return;

  int x = 1;
  for (size_t i = 0; i < conv_.state().fields.size(); i++) {
    const StateField& f = conv_.state().fields[i];
    const std::string_view value =
        f.value.empty() ? std::string_view("?") : short_value(f.key, f.value);

    if (i) {
      if (x + 3 >= p.width()) break;
      p.text(x, 0, " \xC2\xB7 ", Style{th.border, th.strip_bg});
      x += 3;
    }

    // "label value ▾" — the caret is the affordance; without it a chip reads
    // as decoration rather than a control.
    const int wide = text::str_width(f.label) + 1 + text::str_width(value) + 2;
    if (x + wide > p.width()) break;

    const int start = x;
    x += p.text(x, 0, f.label, Style{th.dim, th.strip_bg}) + 1;
    x += p.text(x, 0, value, Style{th.text, th.strip_bg, attr::kBold}) + 1;
    x += p.text(x, 0, "\xE2\x96\xBE", Style{th.accent, th.strip_bg});
    hits.push_back(Chip{Rect{start, 0, x - start, 1}, f.key});
  }
}

bool ChatRenderer::on_key(const KeyEvent& k) {
  // Alt/Ctrl+↑↓: to the previous or next user message.
  if ((k.alt || k.ctrl) && !k.shift && (k.key == Key::Up || k.key == Key::Down)) {
    jump_user(k.key == Key::Up ? -1 : 1);
    return true;
  }
  switch (k.key) {
    case Key::Up: scroll_ += 1; return true;
    case Key::Down: scroll_ = std::max(0, scroll_ - 1); return true;
    case Key::PageUp: scroll_ += std::max(1, last_h_ - 2); return true;
    case Key::PageDown: scroll_ = std::max(0, scroll_ - std::max(1, last_h_ - 2)); return true;
    case Key::End: scroll_ = 0; return true;
    default: break;
  }
  if (k.is('k')) { scroll_ += 1; return true; }
  if (k.is('j')) { scroll_ = std::max(0, scroll_ - 1); return true; }
  return false;
}

uint64_t ChatRenderer::tool_at(int y) const {
  const int total = int(rows_.size());
  const int first = std::max(0, total - last_h_ - scroll_);
  const size_t i = size_t(first + y - last_pad_);
  if (y < last_pad_ || i >= rows_.size()) return 0;
  return rows_[i].tool_id;
}

bool ChatRenderer::on_mouse(const MouseEvent& m, Point local) {
  if (dragging_) {
    if (m.kind == MouseKind::Drag || m.kind == MouseKind::Move) {
      seek_from_bar(local.y - grab_dy_);
      return true;
    }
    dragging_ = false;  // release, or anything else, ends the drag
    if (m.kind == MouseKind::Release) return true;
  }

  // The scrollbar column: grab the thumb, or jump to where the track was hit.
  if (m.kind == MouseKind::Press && m.button == MouseButton::Left && bar_col_ >= 0 &&
      local.x == bar_col_) {
    dragging_ = true;
    if (local.y >= bar_y_ && local.y < bar_y_ + bar_h_) {
      grab_dy_ = local.y - bar_y_;  // keep the grip point under the cursor
    } else {
      grab_dy_ = bar_h_ / 2;  // a track click centres the thumb on the cursor
      seek_from_bar(local.y - grab_dy_);
    }
    return true;
  }

  // A click on a question option chooses it. Read-only cards are not in
  // question_hits_ at all, so the click still activates whatever is behind.
  if (m.kind == MouseKind::Press && m.button == MouseButton::Left) {
    for (const auto& h : question_hits_) {
      if (!h.rect.contains(local)) continue;
      if (!question_live(h.tool_id)) return true;
      if (h.opt == 0xFD) { question_switch_to(h.tool_id, h.q); return true; }
      if (h.opt == 0xFE) { question_submit(h.tool_id); return true; }
      if (h.opt == 0xFC) { question_free_text(h.tool_id, h.q); return true; }
      const QuestionCard* qc = card(h.tool_id);
      const bool multi = qc && h.q < int(qc->questions.size()) && qc->questions[h.q].multi;
      question_choose(h.tool_id, h.q, int(h.opt), !multi);
      return true;
    }
  }

  if (m.kind == MouseKind::WheelUp) { scroll_ += 3; return true; }
  if (m.kind == MouseKind::WheelDown) { scroll_ = std::max(0, scroll_ - 3); return true; }
  const auto link_at = [&](Point pt) -> uint16_t {
    for (const auto& h : link_hits_)
      if (h.rect.contains(pt)) return h.link;
    return 0;
  };
  if (m.kind == MouseKind::Press && m.button == MouseButton::Left) {
    press_y_ = local.y;
    press_tool_ = tool_at(local.y);
    press_link_ = link_at(local);
    press_image_ = image_at(local);
    return true;
  }
  if (m.kind == MouseKind::Release && m.button == MouseButton::Left) {
    // A click on a picture zooms it, before the tool row it may sit in folds.
    if (press_image_ && image_at(local) == press_image_) {
      toggle_zoom(press_image_);
      press_image_ = 0;
      press_tool_ = 0;
      press_y_ = -1;
      press_link_ = 0;
      return true;
    }
    press_image_ = 0;
    // A click (press and release on the same link) opens it. A drag across
    // one is a selection, and never gets here: the app swallows its release.
    if (press_link_ && link_at(local) == press_link_) {
      open_url_ = std::string(links::url(press_link_));
      press_link_ = 0;
      press_tool_ = 0;
      press_y_ = -1;
      return true;
    }
    // A subagent's row opens its chat.
    if (local.y == press_y_ && local.y >= last_pad_) {
      const size_t i = size_t(std::max(0, int(rows_.size()) - last_h_ - scroll_) + local.y - last_pad_);
      if (i < rows_.size() && rows_[i].run) {
        open_url_ = "mico-chat:" + runs_[rows_[i].run - 1].path;
        press_tool_ = 0;
        press_y_ = -1;
        return true;
      }
    }
    const uint64_t t = tool_at(local.y);
    if (t && t == press_tool_ && local.y == press_y_) {
      // On a JSON container's opening line: open or close just that.
      const int total = int(rows_.size());
      const size_t i = size_t(std::max(0, total - last_h_ - scroll_) + local.y - last_pad_);
      if (i < rows_.size() && rows_[i].node) {
        auto& flips = json_flips_[t];
        const int id = rows_[i].node - 1;
        if (!flips.erase(id)) flips.insert(id);
        expand_gen_++;  // laid out again, the view held where it is
      } else {
        toggle(t);
      }
    }
    press_tool_ = 0;
    press_y_ = -1;
    press_link_ = 0;
    return true;
  }
  return false;
}

ChatRenderer::Anchor ChatRenderer::top_anchor(int h) const {
  Anchor a;
  const int total = int(rows_.size());
  const int top = std::max(0, total - h - scroll_);
  if (top >= total) return a;
  a.line = rows_[size_t(top)].src_line;
  for (int i = top; i > 0 && rows_[size_t(i - 1)].src_line == a.line; i--) a.into++;
  return a;
}

uint32_t ChatRenderer::image_at(Point pt) const {
  for (const auto& h : image_hits_)
    if (h.rect.contains(pt)) return h.id;
  return 0;
}

void ChatRenderer::toggle_zoom(uint32_t image_id) {
  const math::Image* im = math::find(image_id);
  if (!im || !im->display) return;  // inline math stays in its line
  const std::string src = md::image_source(im->src);
  // Where the view was before the first zoom, to go back to when it is let go.
  if (zoom_.empty()) zoom_back_ = top_anchor(last_h_);
  zoom_ = zoom_ == src ? std::string() : src;
  chart_env_.zoom = zoom_;
  zoom_reveal_ = zoom_.empty() ? std::string() : src;
  relayout_ = true;
}

// The image just zoomed, at the top of the view, so it shows whole.
void ChatRenderer::reveal_zoomed(int h) {
  if (zoom_reveal_.empty()) return;
  const std::string want = std::exchange(zoom_reveal_, {});
  for (size_t i = 0; i < rows_.size(); i++) {
    const Row& r = rows_[i];
    for (uint16_t k = 0; k < r.seg_count; k++) {
      const md::Seg& sg = segs_[r.seg_first + k];
      uint32_t id;
      int irow, icols;
      if (sg.ink != md::Ink::MathImage || !md::image_ref(scratch_, sg, &id, &irow, &icols)) continue;
      const math::Image* im = math::find(id);
      if (!im || md::image_source(im->src) != want) continue;
      // Two rows of what came before it stay in view: its caption, usually.
      const int top = std::max(0, int(i) - 2);
      scroll_ = std::max(0, int(rows_.size()) - h - top);
      return;
    }
  }
}

std::vector<MenuItem> ChatRenderer::context_menu(Point local) {
  // Only what is about the message under the pointer; what is about the whole
  // chat or view is the pane's, or a command's.
  uint64_t clicked = 0;
  bool on_message = false;
  int total = int(rows_.size());
  int first = std::max(0, total - last_h_ - scroll_);
  size_t i = size_t(first + local.y - last_pad_);
  if (local.y >= last_pad_ && i < rows_.size()) {
    clicked = rows_[i].tool_id;
    menu_line_ = rows_[i].src_line;
    on_message = true;
  }

  std::vector<MenuItem> items;
  // On a picture, a chart or an equation: what it can be copied as, first.
  menu_image_ = image_at(local);
  if (const math::Image* im = menu_image_ ? math::find(menu_image_) : nullptr) {
    const std::string src = md::image_source(im->src);
    if (im->display) items.push_back(MenuItem{zoom_ == src ? "Zoom out" : "Zoom in", "img:zoom", true, false, false, "", "click"});
    if (clip::can_copy_image()) items.push_back(MenuItem{"Copy image", "img:copy"});
    if (!im->encoded && im->copy.starts_with("$")) items.push_back(MenuItem{"Copy LaTeX", "img:tex"});
    if (im->copy.starts_with("[chart") || im->copy.starts_with("[heatmap"))
      items.push_back(MenuItem{"Copy chart spec", "img:spec"});
    if (src.starts_with("file:")) items.push_back(MenuItem{"Copy file path", "img:path"});
    items.push_back(MenuItem::sep());
  }
  if (on_message) {
    items.push_back(MenuItem{"Copy this message", "copy"});
    if (!menu_message().empty()) items.push_back(MenuItem{"Save to a note\xE2\x80\xA6", "save_note"});
  }
  if (clicked) {
    char buf[32];
    snprintf(buf, sizeof buf, "toggle:%llu", (unsigned long long)clicked);
    const bool fold = clicked & kFoldBit;
    const bool warning = clicked == (kWarningBit | uint64_t(conv_.file().line_offset(menu_line_)));
    items.push_back(MenuItem{warning ? (expanded(clicked) ? "Hide original content" : "Inspect original content")
                                    : expanded(clicked) ? (fold ? "Fold these steps" : "Collapse this tool call")
                                                        : (fold ? "Show these steps" : "Expand this tool call"),
                             buf});
    if (warning) items.push_back(MenuItem{"Copy original transcript record", "copy_raw"});
  }
  // When it was sent: local time, and how long ago. Information, not a choice.
  if (on_message) {
    if (const int64_t ms = record_time_ms(conv_.file().line(menu_line_))) {
      const time_t secs = time_t(ms / 1000);
      tm local{};
      char when[32] = "";
      if (localtime_r(&secs, &local)) strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &local);
      if (*when) items.push_back(MenuItem{"Sent", "", false, false, false, std::string(when) + "  \xC2\xB7  " + ago(secs)});
    }
  }
  return items;
}

std::string ChatRenderer::menu_message() const {
  std::string out;
  for (const auto& e : conv_.events()) {
    if (e.src_line != menu_line_ || e.bare) continue;
    if (e.kind != EventKind::User && e.kind != EventKind::Assistant) continue;
    if (!out.empty()) out.push_back('\n');
    out.append(conv_.arena().view(e.text));
  }
  return out;
}

bool ChatRenderer::on_action(const std::string& a, Filters& f, std::string* copy_out) {
  if (a == "copy_raw") {
    if (copy_out) *copy_out = conv_.file().line(menu_line_);
    return true;
  }
  if (a == "copy") {
    // Everything the clicked line came from, not just the wrapped row: a
    // clipboard full of hard-wrapped fragments is useless.
    if (copy_out) {
      copy_out->clear();
      for (const auto& e : conv_.events()) {
        if (e.src_line != menu_line_ || e.bare) continue;
        if (!copy_out->empty()) copy_out->push_back('\n');
        copy_out->append(conv_.arena().view(e.text.empty() ? e.summary : e.text));
      }
    }
    return true;
  }
  if (a.starts_with("img:")) {
    const math::Image* im = math::find(menu_image_);
    if (!im) return true;
    const std::string src = md::image_source(im->src);
    if (a == "img:zoom") {
      toggle_zoom(menu_image_);
    } else if (a == "img:tex" && copy_out) {
      *copy_out = src;
    } else if (a == "img:spec" && copy_out) {
      *copy_out = src.substr(0, src.find_last_not_of("\n ") + 1);
    } else if (a == "img:path" && copy_out) {
      *copy_out = file_path_of(src);
    } else if (a == "img:copy") {
      notice_ = copy_picture(*im) ? "image copied" : "the image could not be copied";
    }
    return true;
  }
  if (a.rfind("density:", 0) == 0) {
    f.density = Density(a[8] - '0');
    return true;
  }
  if (a.rfind("toggle:", 0) == 0) {
    toggle(strtoull(a.c_str() + 7, nullptr, 10));
    return true;
  }
  if (a == "expand_all") {
    for (const auto& e : conv_.events())
      if (e.kind == EventKind::ToolCall && e.tool_id) expanded_.push_back(e.tool_id);
    std::sort(expanded_.begin(), expanded_.end());
    expanded_.erase(std::unique(expanded_.begin(), expanded_.end()), expanded_.end());
    expand_gen_++;
    return true;
  }
  if (a == "collapse_all") { expanded_.clear(); expand_gen_++; return true; }
  if (a == "bottom") { scroll_ = 0; return true; }
  return false;
}

}  // namespace mico
