#include <algorithm>
#include <cstdlib>

#include "adapters/gemini/gemini.h"
#include "adapters/screen.h"

// Reading what gemini draws. Its input box is a row of "▄" over the prompt
// and a row of "▀" under it, with the working line ("⠴ Thinking... (esc to
// cancel, 1s)") a few rows above. A dialog — a tool to allow, a question, the
// folder trust question, a picker — takes the box's place, in a box of its
// own: rows between "│" borders, numbered choices, the focused one led by "●".
namespace mico {
namespace {

constexpr std::string_view kBar = "\xE2\x94\x82";    // │
constexpr std::string_view kFocus = "\xE2\x97\x8F";  // ●

// The rows that matter: the screen, not the scrollback above it.
int screen_top(const Vt& vt) { return std::max(0, vt.total_rows() - vt.height()); }

// A row made of one glyph across most of the screen: the input box's edges.
bool row_of(const VtRow& r, char32_t glyph) {
  int n = 0;
  for (const Cell& c : r) {
    if (!c.width) continue;
    if (c.cp == glyph) n++;
    else if (c.cp && c.cp != U' ') return false;
  }
  return n >= 10;
}

// The input box's top edge, the lowest one on screen; -1 when there is none.
int input_box(const Vt& vt) {
  const int top = screen_top(vt);
  for (int y = vt.total_rows() - 1; y > top; y--)
    if (row_of(vt.row(y), U'▀'))  // ▀
      for (int t = y - 1; t >= std::max(top, y - 6); t--)
        if (row_of(vt.row(t), U'▄')) return t;  // ▄
  return -1;
}

// A row's text inside the boxes around it, their "│" borders removed. The
// spaces after the left borders are kept: they say how deep a row is.
std::string inner(const VtRow& r) {
  const std::string t = row_text(r);
  std::string_view v = t;
  for (;;) {
    const std::string_view l = trim_left(v);
    if (!l.starts_with(kBar)) break;
    v = l.substr(kBar.size());
    if (v.starts_with(' ')) v.remove_prefix(1);
  }
  for (;;) {
    while (!v.empty() && v.back() == ' ') v.remove_suffix(1);
    if (!v.ends_with(kBar)) break;
    v.remove_suffix(kBar.size());
  }
  return std::string(v);
}

int indent_of(std::string_view s) {
  const size_t a = s.find_first_not_of(' ');
  return a == std::string_view::npos ? -1 : int(a);
}

// "● 2. label" or "2. label": the label, and whether the row has the focus.
bool numbered(std::string_view s, std::string& label, bool& focused, int& number) {
  s = trim_left(s);
  focused = s.starts_with(kFocus);
  if (focused) s = trim_left(s.substr(kFocus.size()));
  size_t d = 0;
  while (d < s.size() && s[d] >= '0' && s[d] <= '9') d++;
  if (d == 0 || d + 1 >= s.size() || s[d] != '.' || s[d + 1] != ' ') return false;
  number = std::atoi(std::string(s.substr(0, d)).c_str());
  label = std::string(trim_left(s.substr(d + 1)));
  return true;
}

// The dialog on screen: its numbered choices, the one the cursor is on, and
// the first row above them. Upwards from the bottom of the screen; a choice's
// description sits under it, deeper in. False when the lowest menu has the
// input box under it (so it is in the conversation), or is not one menu.
struct Menu {
  std::vector<std::string> options;
  int cursor = -1;
  int above = -1;  // the row above the choices, -1 for none
  int first = -1;  // the first choice's row
};
bool read_menu(const Vt& vt, Menu& m) {
  const int top = screen_top(vt);
  const int box = input_box(vt);
  std::vector<int> numbers;
  int indent = -1;  // the focus column
  int y = vt.total_rows() - 1;
  for (; y >= top; y--) {
    const std::string s = inner(vt.row(y));
    if (indent_of(s) < 0) continue;
    std::string label;
    bool focused = false;
    int number = 0;
    if (numbered(s, label, focused, number)) {
      if (box > y) return false;  // the input box is below it
      m.options.push_back(std::move(label));
      numbers.push_back(number);
      if (focused) m.cursor = int(m.options.size()) - 1;
      m.first = y;
      const int col = focused ? indent_of(s) : std::max(0, indent_of(s) - 2);
      indent = indent < 0 ? col : std::min(indent, col);
      continue;
    }
    if (m.options.empty()) continue;  // a footer under the choices
    if (indent_of(s) > indent) continue;  // a choice's description
    break;
  }
  m.above = y >= top ? y : -1;
  if (m.options.size() < 2 || m.cursor < 0) return false;
  std::reverse(m.options.begin(), m.options.end());
  std::reverse(numbers.begin(), numbers.end());
  for (size_t i = 0; i < numbers.size(); i++)
    if (numbers[i] != int(i) + 1) return false;
  m.cursor = int(m.options.size()) - 1 - m.cursor;
  return true;
}

bool trust_dialog(const Vt& vt, Menu& m) {
  if (!read_menu(vt, m)) return false;
  for (int y = m.first; y >= std::max(screen_top(vt), m.first - 16); y--) {
    const std::string s = inner(vt.row(y));
    if (s.find("Do you trust the files in this folder?") != std::string::npos ||
        s.find("Do you trust this folder?") != std::string::npos)
      return true;
  }
  return false;
}

}  // namespace

bool screen_shows_gemini_activity(const Vt& vt) {
  const int box = input_box(vt);
  if (box < 0) return false;
  for (int y = box - 1; y >= std::max(screen_top(vt), box - 6); y--)
    if (row_text(vt.row(y)).find("(esc to cancel") != std::string::npos) return true;
  return false;
}

bool screen_awaits_gemini_input(const Vt& vt) {
  Menu m;
  return read_menu(vt, m);
}

bool parse_gemini_permission_prompt(const Vt& vt, PermissionPrompt& out) {
  out = PermissionPrompt{};
  Menu m;
  if (!read_menu(vt, m) || m.above < 0) return false;
  if (std::none_of(m.options.begin(), m.options.end(),
                   [](const std::string& o) { return o.starts_with("Allow once"); }))
    return false;
  out.question = std::string(trim_left(inner(vt.row(m.above))));
  if (!out.question.ends_with('?')) return false;
  for (std::string& o : m.options) {
    // The key a choice also answers to, "(esc)", is not its label.
    const size_t open = o.rfind(" (");
    if (open != std::string::npos && o.back() == ')' && o.size() - open <= 8) o.resize(open);
  }
  out.options = std::move(m.options);
  out.details.assign(out.options.size(), {});
  out.disabled.assign(out.options.size(), false);
  out.cursor = m.cursor;
  // The heading ("? Shell  make test") is the box's first row; what it will
  // run or change follows, in a box of its own.
  int head = -1;
  for (int y = m.above - 1; y >= std::max(screen_top(vt), m.above - 60); y--) {
    if (trim_left(row_text(vt.row(y))).starts_with("\xE2\x95\xAD")) {  // ╭
      head = y + 1;
      break;
    }
  }
  if (head < 0) return true;
  for (int y = head; y < m.above && out.title.size() < 4; y++) {
    std::string s(trim_left(inner(vt.row(y))));
    if (s.empty() || s.starts_with("\xE2\x95\xAD") || s.starts_with("\xE2\x95\xB0")) continue;  // ╭ ╰
    if (s.starts_with("? ")) s = std::string(trim_left(std::string_view(s).substr(2)));
    // The command again, in the box under the heading that already named it.
    if (!out.title.empty() && out.title[0].ends_with(s)) continue;
    out.title.push_back(std::move(s));
  }
  return true;
}

bool GeminiAdapter::busy(const Liveness& l) const { return screen_shows_gemini_activity(l.vt); }

bool GeminiAdapter::awaits_input(const Vt& vt) const { return screen_awaits_gemini_input(vt); }

bool GeminiAdapter::permission_prompt(const Vt& vt, PermissionPrompt& out) const {
  return parse_gemini_permission_prompt(vt, out);
}

bool GeminiAdapter::startup_prompt(const Vt& vt) const {
  Menu m;
  return trust_dialog(vt, m);
}

// "Trust folder (<name>)": this folder, which the user tracks, and not its
// parent. gemini restarts itself once it is answered.
std::string GeminiAdapter::startup_answer(const Vt& vt, bool* confirms) const {
  Menu m;
  if (!trust_dialog(vt, m)) return {};
  int target = -1;
  for (size_t i = 0; i < m.options.size() && target < 0; i++)
    if (m.options[i].starts_with("Trust folder")) target = int(i);
  if (target < 0) return {};
  *confirms = target == m.cursor;
  return target > m.cursor ? "\x1b[B" : target < m.cursor ? "\x1b[A" : "\r";
}

bool GeminiAdapter::input_ready(const Vt& vt) const { return input_box(vt) >= 0 && !screen_awaits_gemini_input(vt); }

// The reply being written: from the lowest "✦" row above the working line, as
// long as no tool's box has opened under it since.
std::string GeminiAdapter::screen_reply(const Vt& vt) const {
  const int box = input_box(vt);
  if (box < 0) return {};
  int end = -1;
  for (int y = box - 1; y >= std::max(screen_top(vt), box - 6) && end < 0; y--)
    if (row_text(vt.row(y)).find("(esc to cancel") != std::string::npos) end = y;
  if (end < 0) return {};
  while (end > 0 && row_is_blank(vt.row(end - 1))) end--;
  for (int y = end - 1; y >= screen_top(vt); y--) {
    const VtRow& r = vt.row(y);
    const char32_t lead = row_lead(r);
    if (lead == U'✦' && row_indent(r) == 0) return rows_markdown(vt, y, end, 2, vt.width() - 1);  // ✦
    if (row_indent(r) == 0 && !row_is_blank(r)) return {};  // a box, a prompt: no reply under way
  }
  return {};
}

}  // namespace mico
