#include <algorithm>
#include <cstdlib>

#include "adapters/antigravity/antigravity.h"
#include "adapters/screen.h"
#include "vt/vt.h"

// Reading what agy draws. Its input box is a row of "─" over the prompt ("> ")
// and another under it, with a footer below ("? for shortcuts", or "esc to
// cancel" while it works). A choice to make — a permission, a question, the
// folder trust question, a picker — takes the box's place: its rows, the
// choices ("> 1. Yes, run command", "  2. …"; trust's are not numbered), and a
// footer naming the keys, "↑/↓ Navigate · enter Select".
//
// agy also says what it is doing, over OSC 7501 (mico asks it to): working,
// blocked on a permission or a question, idle, done. That is read first; the
// screen when it has said nothing.
namespace mico {
namespace {

int screen_top(const Vt& vt) { return std::max(0, vt.total_rows() - vt.height()); }

std::string text_of(const Vt& vt, int y) {
  std::string s = row_text(vt.row(y));
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s;
}

// A row of "─" across most of the screen: the input box's edges.
bool rule_row(const VtRow& r) {
  int n = 0;
  for (const Cell& c : r) {
    if (!c.width) continue;
    if (c.cp == U'─') n++;
    else if (c.cp && c.cp != U' ') return false;
  }
  return n >= 10;
}

// The lowest row with something on it: agy draws from the top of a fresh
// screen down, and leaves the rows under it blank.
int bottom_row(const Vt& vt) {
  const int top = screen_top(vt);
  for (int y = vt.total_rows() - 1; y >= top; y--)
    if (!row_is_blank(vt.row(y))) return y;
  return -1;
}

// The menu footer, "↑/↓ Navigate · …", among the last rows drawn; -1 when
// there is none.
int menu_footer(const Vt& vt) {
  const int bottom = bottom_row(vt);
  for (int y = bottom; y >= std::max(screen_top(vt), bottom - 4); y--) {
    const std::string s = text_of(vt, y);
    if (s.find("Navigate") != std::string::npos && s.find("\xE2\x86\x91/\xE2\x86\x93") != std::string::npos) return y;
  }
  return -1;
}

// "> 2. label", "  2. label", or without the number for an unnumbered menu.
bool choice_row(std::string_view s, bool numbered, std::string& label, bool& focused, int& number) {
  if (s.starts_with("> ")) focused = true;
  else if (s.starts_with("  ") && s.size() > 2 && s[2] != ' ') focused = false;
  else return false;
  s.remove_prefix(2);
  if (!numbered) {
    label = std::string(s);
    return !label.empty();
  }
  size_t d = 0;
  while (d < s.size() && s[d] >= '0' && s[d] <= '9') d++;
  if (d == 0 || d + 1 >= s.size() || s[d] != '.' || s[d + 1] != ' ') return false;
  number = std::atoi(std::string(s.substr(0, d)).c_str());
  label = std::string(trim_left(s.substr(d + 1)));
  return true;
}

// The choice on screen: its options, the one the cursor is on, and the row
// above them.
struct Menu {
  std::vector<std::string> options;
  int cursor = -1;
  int above = -1;
};
bool read_menu(const Vt& vt, Menu& m, bool numbered) {
  const int footer = menu_footer(vt);
  if (footer < 0) return false;
  const int top = screen_top(vt);
  std::vector<int> numbers;
  int y = footer - 1;
  for (; y >= top; y--) {
    const std::string s = text_of(vt, y);
    std::string label;
    bool focused = false;
    int number = 0;
    // The trust dialog leaves a row between its choices and its footer.
    if (m.options.empty() && s.empty()) continue;
    if (choice_row(s, numbered, label, focused, number)) {
      m.options.push_back(std::move(label));
      numbers.push_back(number);
      if (focused) m.cursor = int(m.options.size()) - 1;
      continue;
    }
    // A long label goes on, deeper in.
    if (!m.options.empty() && s.starts_with("     ")) {
      m.options.back() = std::string(trim_left(s)) + " " + m.options.back();
      continue;
    }
    break;
  }
  m.above = y >= top ? y : -1;
  if (m.options.size() < 2 || m.cursor < 0) return false;
  std::reverse(m.options.begin(), m.options.end());
  std::reverse(numbers.begin(), numbers.end());
  if (numbered)
    for (size_t i = 0; i < numbers.size(); i++)
      if (numbers[i] != int(i) + 1) return false;
  m.cursor = int(m.options.size()) - 1 - m.cursor;
  return true;
}

bool trust_dialog(const Vt& vt, Menu& m) {
  if (!read_menu(vt, m, false)) return false;
  for (int y = m.above; y >= std::max(screen_top(vt), m.above - 6); y--)
    if (text_of(vt, y).find("Do you trust the contents of this project?") != std::string::npos) return true;
  return false;
}

}  // namespace

std::string agy_status(const Vt& vt, std::string* kind) {
  std::string_view s = vt.agent_status();
  std::string state;
  if (kind) kind->clear();
  while (!s.empty()) {
    const size_t colon = s.find(':');
    const std::string_view field = s.substr(0, colon);
    if (field.starts_with("state=")) state = std::string(field.substr(6));
    else if (kind && field.starts_with("kind=")) *kind = std::string(field.substr(5));
    if (colon == std::string_view::npos) break;
    s.remove_prefix(colon + 1);
  }
  return state;
}

bool screen_awaits_agy_input(const Vt& vt) {
  Menu m;
  if (read_menu(vt, m, true)) return true;
  Menu t;
  return read_menu(vt, t, false);
}

bool parse_agy_permission_prompt(const Vt& vt, PermissionPrompt& out) {
  out = PermissionPrompt{};
  Menu m;
  if (!read_menu(vt, m, true) || m.above < 0) return false;
  out.question = std::string(trim_left(text_of(vt, m.above)));
  if (!out.question.ends_with('?') || out.question.starts_with("Question ")) return false;
  if (m.options.empty() || !m.options[0].starts_with("Yes")) return false;
  // The dialog opens with a rule, its kind ("Command", "MCP") above it; what
  // it will run or call is between the rule and the question, after
  // "Requesting permission for:" for a command.
  int head = -1;
  for (int y = m.above - 1; y >= std::max(screen_top(vt), m.above - 20) && head < 0; y--)
    if (rule_row(vt.row(y))) head = y;
  if (head < 0) return false;
  for (int y = head + 1; y < m.above && out.title.size() < 4; y++) {
    std::string t(trim_left(text_of(vt, y)));
    if (!t.empty() && !t.starts_with("Requesting permission for")) out.title.push_back(std::move(t));
  }
  out.options = std::move(m.options);
  out.details.assign(out.options.size(), {});
  out.disabled.assign(out.options.size(), false);
  out.cursor = m.cursor;
  return true;
}

bool AntigravityAdapter::busy(const Liveness& l) const {
  const std::string state = agy_status(l.vt);
  if (!state.empty()) return state == "working";
  // Not reported: its footer while a turn runs, when no choice waits.
  const int bottom = bottom_row(l.vt);
  return bottom >= 0 && text_of(l.vt, bottom).starts_with("esc to cancel") && !screen_awaits_agy_input(l.vt);
}

bool AntigravityAdapter::awaits_input(const Vt& vt) const {
  std::string kind;
  if (agy_status(vt, &kind) == "blocked" && (kind == "permission" || kind == "question")) return true;
  return screen_awaits_agy_input(vt);
}

bool AntigravityAdapter::permission_prompt(const Vt& vt, PermissionPrompt& out) const {
  return parse_agy_permission_prompt(vt, out);
}

bool AntigravityAdapter::startup_prompt(const Vt& vt) const {
  Menu m;
  return trust_dialog(vt, m);
}

// "Yes, I trust this folder": the folder the user tracks.
std::string AntigravityAdapter::startup_answer(const Vt& vt, bool* confirms) const {
  Menu m;
  if (!trust_dialog(vt, m)) return {};
  int target = -1;
  for (size_t i = 0; i < m.options.size() && target < 0; i++)
    if (m.options[i].starts_with("Yes, I trust")) target = int(i);
  if (target < 0) return {};
  *confirms = target == m.cursor;
  return target > m.cursor ? "\x1b[B" : target < m.cursor ? "\x1b[A" : "\r";
}

// The input box: "> " between two rules, at the foot of the screen, and no
// choice in its place.
bool AntigravityAdapter::input_ready(const Vt& vt) const {
  if (screen_awaits_agy_input(vt)) return false;
  const int top = screen_top(vt);
  const int bottom = bottom_row(vt);
  for (int y = bottom; y >= std::max(top + 1, bottom - 4); y--) {
    if (!rule_row(vt.row(y))) continue;
    for (int p = y - 1; p >= std::max(top, y - 6); p--) {
      if (rule_row(vt.row(p))) return text_of(vt, p + 1).starts_with(">");
    }
    return false;
  }
  return false;
}

}  // namespace mico
