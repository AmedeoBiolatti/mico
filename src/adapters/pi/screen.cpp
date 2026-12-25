#include "adapters/pi/pi.h"

#include <algorithm>
#include <cctype>

#include "adapters/screen.h"
#include "base/progress.h"
#include "base/text.h"
#include "vt/vt.h"

// Reading what pi and omp draw: the reply they are writing, before their
// transcript has it.
namespace mico {
namespace {

bool default_bg(const VtRow& r) { return r.empty() || r[0].st.bg == kDefaultColor; }

// A rule across the screen, as pi draws its input box: "────", or the upper
// one with its spinner, "── ⠹ Working ──".
bool is_rule(const VtRow& r) { return default_bg(r) && row_indent(r) == 0 && row_lead(r) == U'─'; }

// The first glyph of a row, or null for a blank one.
const Cell* first_glyph(const VtRow& r) {
  for (const Cell& c : r)
    if (c.width && c.cp && c.cp != U' ') return &c;
  return nullptr;
}

// A row of the reply: on the terminal's own background (a user's message
// and a tool's box have one of their own), not the grey italic of thinking,
// not a box's border.
bool reply_row(const VtRow& r) {
  if (!default_bg(r)) return false;
  // A picture omp drew with kitty's placeholders (U+10EEEE, one per cell): no
  // text, and the transcript has the picture itself.
  for (const Cell& cell : r) {
    if (cell.cp == 0x10EEEE) return false;
    // With its row and column marks the placeholder is a glyph of its own.
    if (cell.cp >= text::kGlyphBase && text::glyph_text(cell.cp).starts_with("\xF4\x8E\xBB\xAE")) return false;
  }
  const Cell* c = first_glyph(r);
  if (!c) return true;  // a blank row between paragraphs
  if ((c->st.a & attr::kItalic) && c->st.fg != kDefaultColor) return false;
  if (row_indent(r) == 0) return false;  // rules, borders, the agent's chrome
  return true;
}

// A row of thinking: grey italic on the terminal's own background, as pi
// and omp draw it above the reply or in the input's place.
bool thinking_row(const VtRow& r) {
  if (!default_bg(r)) return false;
  const Cell* c = first_glyph(r);
  return c && (c->st.a & attr::kItalic) && c->st.fg != kDefaultColor;
}

bool glyph(char32_t c) { return c != 0 && c != U' '; }

// The text column a list row's own glyphs start at: 0, or 2 inside a box's
// left border ("│ "); -1 for a row that is neither.
int list_column(const VtRow& r) {
  if (r.empty()) return -1;
  if (r[0].cp == U'\u2502' || r[0].cp == U'\u2503') return r.size() > 2 && !glyph(r[1].cp) ? 2 : -1;
  return 0;
}

// The cell at `x`, its code point, or 0 past the row.
char32_t cp_at(const VtRow& r, int x) { return x >= 0 && x < int(r.size()) ? r[size_t(x)].cp : 0; }

// --- omp's dock -------------------------------------------------------------
// Between its chat and its input box omp keeps a dock: the task list, the
// jobs it left running, a widget an extension or a job put there, progress
// of its own. Each is drawn like a reply, a column in on the terminal's own
// background, in blocks a blank row apart, so the bottom of a reply is told
// from the top of the dock by what the blocks under it are.

// The row without its indent.
std::string_view body_of(const std::string& text) {
  const size_t at = text.find_first_not_of(' ');
  return at == std::string::npos ? std::string_view() : std::string_view(text).substr(at);
}

// A tree's own glyphs, as omp's symbol sets draw one (box drawing or ASCII).
bool tree_glyph(char32_t c) {
  return c == U'\u251C' || c == U'\u2502' || c == U'\u2514' || c == U'\u2570' || c == U'\u2500' ||
         c == U'|' || c == U'`' || c == U'+';
}

// A bar, a sparkline or a meter drawn in block elements ("██████░░░░",
// "▁▂▄▆█▆▃"): a run of four or more cells of them. Prose has none, and a
// table's rules are other glyphs.
bool meter_row(const VtRow& r) {
  int run = 0;
  for (const Cell& c : r) {
    if (!c.width) continue;
    run = c.cp >= 0x2581 && c.cp <= 0x2593 ? run + 1 : 0;
    if (run >= 4) return true;
  }
  return false;
}

// "12s", "3m", "1m 05s", "2h 10m": how long a job has run, as its row ends.
bool ends_in_elapsed(std::string_view t) {
  const auto unit_at = [&](size_t end, size_t* begin) {
    if (end < 2 || (t[end - 1] != 's' && t[end - 1] != 'm' && t[end - 1] != 'h')) return false;
    size_t i = end - 1;
    while (i > 0 && std::isdigit(uint8_t(t[i - 1]))) i--;
    if (i == end - 1) return false;
    *begin = i;
    return true;
  };
  size_t at = 0;
  if (!unit_at(t.size(), &at)) return false;
  if (at > 0 && t[at - 1] == ' ') {
    size_t first = 0;
    if (unit_at(at - 1, &first)) at = first;
  }
  // Set apart from the job's name by the gap that right-aligns it.
  return at >= 2 && t[at - 1] == ' ' && t[at - 2] == ' ';
}

// A block of rows [a, b) that is the dock's, not a reply's.
bool dock_block(const Vt& vt, int a, int b) {
  const int width = vt.width();
  // The task list: "TODO", then its tree. (The tree's rows may already have
  // been taken for the title row above the status bar, leaving the heading.)
  // A task too long for the width goes on in a row with no glyph of its own,
  // indented under its text.
  if (body_of(row_text(vt.row(a))) == "TODO" && a + 1 < b) {
    bool tree = true;
    for (int y = a + 1; y < b; y++) tree &= tree_glyph(row_lead(vt.row(y))) || row_indent(vt.row(y)) >= 4;
    if (tree && tree_glyph(row_lead(vt.row(a + 1)))) return true;
  }
  bool jobs = true, aside = true;
  for (int y = a; y < b; y++) {
    const VtRow& r = vt.row(y);
    // A job's widget: a meter, and whatever it says beside it.
    if (meter_row(r)) return true;
    const std::string text = row_text(r);
    const std::string_view t = body_of(text);
    // Jobs left running, each ending in how long it has run, at the edge.
    jobs &= (int(text::str_width(text)) >= width - 3 && ends_in_elapsed(t)) || (t.starts_with("+") && t.ends_with(" more"));
    // omp's own progress (a download, a compaction) is set against the right edge.
    aside &= row_indent(r) >= std::max(8, width / 3);
  }
  return jobs || aside;
}

// Where the dock starts in rows [start, end) that read as a reply: `end`
// when no block at their bottom is the dock's.
int dock_top(const Vt& vt, int start, int end) {
  while (end > start) {
    int a = end;
    while (a > start && !row_is_blank(vt.row(a - 1))) a--;
    if (a == end || !dock_block(vt, a, end)) break;
    end = a;
    while (end > start && row_is_blank(vt.row(end - 1))) end--;
  }
  return end;
}

}  // namespace

bool screen_awaits_omp_input(const Vt& vt) {
  int bottom = vt.total_rows() - 1;
  while (bottom >= 0 && row_is_blank(vt.row(bottom))) bottom--;
  const int top = std::max(0, bottom - 18);
  for (int y = top; y <= bottom; y++) {
    const VtRow& r = vt.row(y);
    const int x = list_column(r);
    if (x < 0 || cp_at(r, x) != U'\u276F' || glyph(cp_at(r, x + 1)) || !glyph(cp_at(r, x + 2))) continue;
    // An unfocused option beside it, its text in the same column.
    for (int n : {y - 1, y + 1}) {
      if (n < top || n > bottom) continue;
      const VtRow& o = vt.row(n);
      if (list_column(o) == x && !glyph(cp_at(o, x)) && !glyph(cp_at(o, x + 1)) && glyph(cp_at(o, x + 2))) return true;
    }
  }
  return false;
}

bool OmpAdapter::busy(const Liveness& l) const {
  const std::string state = reported_state(l.vt);
  if (!state.empty()) return state == "working";
  return Adapter::busy(l);
}

bool OmpAdapter::awaits_input(const Vt& vt) const {
  const std::string state = reported_state(vt);
  if (!state.empty()) return state == "blocked";
  return screen_awaits_omp_input(vt);
}

// Both draw the reply one column in, under whatever came before it in the
// turn; pi's input box is two rules at the bottom, omp's a status bar in a
// background of its own with "Working…" or the session's title above it.
bool PiFamilyAdapter::chat_end(const Vt& vt, int& end) const {
  const int total = vt.total_rows();
  int bottom = total - 1;
  while (bottom >= 0 && row_is_blank(vt.row(bottom))) bottom--;
  if (bottom < 0) return false;
  const int lowest = std::max(0, bottom - 12);

  int floor = -1;  // the first row below the chat
  if (id() == "omp") {
    for (int y = bottom; y >= lowest && floor < 0; y--)
      if (!default_bg(vt.row(y)) && !row_is_blank(vt.row(y))) floor = y;
    // "⎋ Working…" and the title, right of it, sit just above the bar.
    while (floor > 0 && !row_is_blank(vt.row(floor - 1)) && row_indent(vt.row(floor - 1)) >= 2) floor--;
  } else {
    int rules = 0;
    for (int y = bottom; y >= lowest && floor < 0; y--)
      if (is_rule(vt.row(y)) && ++rules == 2) floor = y;
  }
  if (floor <= 0) return false;

  end = floor;
  while (end > 0 && row_is_blank(vt.row(end - 1))) end--;
  return true;
}

// Rows [start, end) are what reads as a reply there, omp's dock included.
bool PiFamilyAdapter::reply_rows(const Vt& vt, int& start, int& end) const {
  if (!chat_end(vt, end)) return false;
  start = end;
  while (start > 0 && reply_row(vt.row(start - 1))) start--;
  while (start < end && row_is_blank(vt.row(start))) start++;
  return start < end;
}

std::string PiFamilyAdapter::screen_reply(const Vt& vt) const {
  int start = 0, end = 0;
  if (!reply_rows(vt, start, end)) return {};
  // The dock under the reply is omp's own furniture, not what it is saying.
  if (id() == "omp") end = dock_top(vt, start, end);
  if (start >= end) return {};
  return rows_markdown(vt, start, end, 1, vt.width() - 1);
}

// The thinking block being drawn: the lowest run of grey italic rows in the
// chat, above a reply being written under it when there is one. omp draws it
// above its dock; the transcript gets a message only once the whole response
// is written, so this is the preview while waiting.
std::string PiFamilyAdapter::screen_thinking(const Vt& vt) const {
  int end = 0;
  if (!chat_end(vt, end)) return {};
  if (id() == "omp") end = dock_top(vt, 0, end);
  int y = end - 1;
  // A reply being streamed below the thinking ends at the first italic row.
  while (y >= 0 && reply_row(vt.row(y))) y--;
  if (y < 0 || !thinking_row(vt.row(y))) return {};
  const int block_end = y + 1;
  int top = y;
  while (top > 0) {
    if (thinking_row(vt.row(top - 1))) { top--; continue; }
    // A blank line inside the block does not end it; one before prose does.
    if (row_is_blank(vt.row(top - 1))) {
      int above = top - 2;
      while (above >= 0 && row_is_blank(vt.row(above))) above--;
      if (above >= 0 && thinking_row(vt.row(above))) { top = above + 1; continue; }
    }
    break;
  }
  return rows_markdown(vt, top, block_end, 1, vt.width() - 1);
}

// A job omp left running may have a widget in the dock, its meter a bar and
// a count ("pages indexed  ██████░░░░  21/48"): the lowest one is read.
bool OmpAdapter::screen_progress(const Vt& vt, progress::Progress& out) const {
  int start = 0, end = 0;
  if (!reply_rows(vt, start, end)) return false;
  for (int y = end - 1; y >= dock_top(vt, start, end); y--)
    if (meter_row(vt.row(y)) && progress::parse(row_text(vt.row(y)), out)) return true;
  return false;
}

}  // namespace mico
