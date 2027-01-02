#include <algorithm>
#include <cstdlib>

#include "adapters/antigravity/antigravity.h"
#include "adapters/screen.h"
#include "base/base64.h"
#include "base/text.h"
#include "vt/vt.h"

// Reading what agy draws. Its input box is a row of "─" over the prompt ("> ")
// and another under it, with a footer below ("? for shortcuts", or "esc to
// cancel" while it works). A choice to make — a permission, a question, the
// folder trust question, a picker — takes the box's place: its rows, the
// choices ("> 1. Yes, run command", "  2. …"; trust's are not numbered), and a
// footer naming the keys, "↑/↓ navigate · enter select" (older releases
// capitalized "Navigate").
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

// A line consisting solely of box horizontal rules ("─") and spaces.
bool rule_text(std::string_view s) {
  int n = 0;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == ' ') { i++; continue; }
    if (s.substr(i).starts_with("\xE2\x94\x80")) { n++; i += 3; continue; }
    return false;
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

// The menu footer, "↑/↓ navigate · …" (or "Navigate" in earlier releases),
// among the last rows drawn; -1 when there is none.
int menu_footer(const Vt& vt) {
  const int bottom = bottom_row(vt);
  for (int y = bottom; y >= std::max(screen_top(vt), bottom - 6); y--) {
    const std::string s = lower_row(vt.row(y));
    if (s.find("navigate") != std::string::npos && s.find("\xE2\x86\x91/\xE2\x86\x93") != std::string::npos) return y;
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

// Indented numbered choice inside a subagent manage panel ("      > 1. Yes, approve"
// or "        2. No, deny").
bool indented_choice_row(std::string_view s, std::string& label, bool& focused, int& number) {
  s = trim_left(s);
  focused = s.starts_with("> ");
  if (focused) s.remove_prefix(2);
  size_t d = 0;
  while (d < s.size() && s[d] >= '0' && s[d] <= '9') d++;
  if (d == 0 || d + 1 >= s.size() || s[d] != '.' || s[d + 1] != ' ') return false;
  number = std::atoi(std::string(s.substr(0, d)).c_str());
  label = std::string(trim_left(s.substr(d + 1)));
  return !label.empty();
}

// The base64-encoded "msg=" field from agy's OSC 7501 status report, as one
// line; empty when absent or malformed.
std::string osc_message(const Vt& vt) {
  std::string_view s = vt.agent_status();
  while (!s.empty()) {
    const size_t colon = s.find(':');
    const std::string_view field = s.substr(0, colon);
    if (field.starts_with("msg=")) {
      std::string decoded;
      if (base64_decode(field.substr(4), decoded)) return text::oneline(decoded, 200);
      return {};
    }
    if (colon == std::string_view::npos) break;
    s.remove_prefix(colon + 1);
  }
  return {};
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
  std::string wrapped;
  int wrapped_rows = 0;
  int y = footer - 1;
  for (; y >= top; y--) {
    if (rule_row(vt.row(y))) break;
    const std::string s = text_of(vt, y);
    if (s.empty()) {
      // A blank row separates the choices from the footer. Once a choice or
      // continuation row has been seen, a blank row ends the menu.
      if (m.options.empty() && wrapped.empty()) continue;
      break;
    }
    std::string label;
    bool focused = false;
    int number = 0;
    if (choice_row(s, numbered, label, focused, number)) {
      if (!wrapped.empty()) {
        label += " " + wrapped;
        wrapped.clear();
        wrapped_rows = 0;
      }
      m.options.push_back(std::move(label));
      numbers.push_back(number);
      if (focused) m.cursor = int(m.options.size()) - 1;
      if (numbered && number == 1) {
        y--;
        break;
      }
      continue;
    }
    // Long numbered options in agy wrap onto column 0 (e.g. at 80 columns or
    // for multi-line commands), and earlier releases indented them. Accumulate
    // continuation rows upward until the option line above them is reached.
    if (numbered) {
      if (wrapped_rows >= 20) break;
      const std::string part(trim_left(s));
      wrapped = wrapped.empty() ? part : part + " " + wrapped;
      wrapped_rows++;
      continue;
    }
    if (s.starts_with("     ") && wrapped_rows < 6) {
      const std::string part(trim_left(s));
      wrapped = wrapped.empty() ? part : part + " " + wrapped;
      wrapped_rows++;
      continue;
    }
    break;
  }
  if (!wrapped.empty()) return false;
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

// A row inside agy's vertical-bar subagent approval banner (" ┃ …").
bool bar_body(const std::string& s, std::string_view& body) {
  std::string_view v = trim_left(s);
  if (!v.starts_with("\xE2\x94\x83")) return false;  // ┃
  v.remove_prefix(3);
  body = trim_left(v);
  return true;
}

// Subagent approval banner above the input box:
//   ┃ self: Tester needs approval for Bash
//   ┃ ──────────────
//   ┃ uname -r
//   ┃ ctrl+k approve · alt+j manage
bool parse_subagent_banner_prompt(const Vt& vt, PermissionPrompt& out) {
  const int top = screen_top(vt);
  const int bottom = bottom_row(vt);
  if (bottom < top) return false;
  int bar_foot = -1;
  for (int y = bottom; y >= top; y--) {
    const std::string s = text_of(vt, y);
    std::string_view body;
    if (!bar_body(s, body)) continue;
    if (lower_row(vt.row(y)).find("ctrl+k approve") != std::string::npos) {
      bar_foot = y;
      break;
    }
  }
  if (bar_foot < 0) return false;
  std::vector<std::string> lines;
  for (int y = bar_foot - 1; y >= top; y--) {
    const std::string s = text_of(vt, y);
    std::string_view body;
    if (!bar_body(s, body)) break;
    if (body.empty() || rule_text(body)) continue;
    lines.emplace_back(body);
  }
  if (lines.empty()) return false;
  std::reverse(lines.begin(), lines.end());
  if (lines.size() > 4) lines.resize(4);
  out = PermissionPrompt{};
  out.title = std::move(lines);
  out.question = "Approve this subagent action?";
  out.options = {"Yes, approve", "No, deny"};
  out.details.assign(2, {});
  out.disabled.assign(2, false);
  // ctrl+k approves directly; denying opens the subagent panel (alt+j), moves
  // to "2. No, deny", confirms, and returns to the chat (esc).
  out.option_keys = {{"\x0b"}, {"\x1bj", "\x1b[B", "\r", "\x1b"}};
  out.cursor = 0;
  return true;
}

// Subagent manage panel opened by alt+j:
//   ⚠ Approval Required
//     > Bash
//       uname -r
//       > 1. Yes, approve
//         2. No, deny
bool parse_subagent_manage_prompt(const Vt& vt, PermissionPrompt& out) {
  const int footer = menu_footer(vt);
  if (footer < 0) return false;
  const int top = screen_top(vt);
  int heading = -1;
  for (int y = top; y < footer; y++) {
    if (text_of(vt, y).find("Approval Required") != std::string::npos) {
      heading = y;
      break;
    }
  }
  if (heading < 0) return false;
  std::vector<std::string> title, options;
  std::vector<int> numbers;
  int cursor = -1;
  for (int y = heading + 1; y < footer; y++) {
    if (rule_row(vt.row(y))) break;
    const std::string s = text_of(vt, y);
    if (s.empty()) continue;
    std::string label;
    bool focused = false;
    int number = 0;
    if (indented_choice_row(s, label, focused, number)) {
      options.push_back(std::move(label));
      numbers.push_back(number);
      if (focused) cursor = int(options.size()) - 1;
      continue;
    }
    if (!options.empty()) break;
    std::string_view t = trim_left(s);
    if (t.starts_with("> ")) t = trim_left(t.substr(2));
    if (!t.empty() && title.size() < 4) title.emplace_back(t);
  }
  if (options.size() < 2 || cursor < 0 || !options[0].starts_with("Yes")) return false;
  for (size_t i = 0; i < numbers.size(); i++)
    if (numbers[i] != int(i) + 1) return false;
  out = PermissionPrompt{};
  out.title = std::move(title);
  out.question = "Approve this subagent action?";
  out.options = std::move(options);
  out.details.assign(out.options.size(), {});
  out.disabled.assign(out.options.size(), false);
  out.cursor = cursor;
  // Confirming leaves the subagent detail panel open; Esc returns to the chat.
  out.option_keys.resize(out.options.size());
  for (size_t i = 0; i < out.options.size(); i++) {
    std::vector<std::string> steps;
    for (int c = cursor; c != int(i);) {
      c += c < int(i) ? 1 : -1;
      steps.emplace_back(c > cursor ? "\x1b[B" : "\x1b[A");
    }
    steps.emplace_back("\r");
    steps.emplace_back("\x1b");
    out.option_keys[i] = std::move(steps);
  }
  return true;
}

}  // namespace

bool screen_awaits_agy_input(const Vt& vt) {
  Menu m;
  if (read_menu(vt, m, true)) return true;
  Menu t;
  if (read_menu(vt, t, false)) return true;
  PermissionPrompt p;
  return parse_subagent_banner_prompt(vt, p) || parse_subagent_manage_prompt(vt, p);
}

bool parse_agy_permission_prompt(const Vt& vt, PermissionPrompt& out) {
  out = PermissionPrompt{};
  Menu m;
  if (!read_menu(vt, m, true)) {
    return parse_subagent_banner_prompt(vt, out) || parse_subagent_manage_prompt(vt, out);
  }
  if (m.above < 0) return false;
  const int top = screen_top(vt);
  int q = m.above;
  while (q >= std::max(top, m.above - 3) && text_of(vt, q).empty()) q--;
  if (q < top) return false;
  out.question = std::string(trim_left(text_of(vt, q)));
  if (!out.question.ends_with('?') || out.question.starts_with("Question ")) return false;
  if (m.options.empty() || !m.options[0].starts_with("Yes")) return false;
  // The dialog opens with a rule, its kind ("Command", "MCP", "Create file",
  // "Pending edit", "File access") above it; what it will run, edit or call is
  // between the rule and the question. On a 24-row terminal a multi-line
  // command or tall diff can push the rule into scrollback or clip it off the
  // top entirely, so still accept the prompt when no rule is visible.
  int head = -1;
  for (int y = q - 1; y >= std::max(0, q - 60) && head < 0; y--)
    if (rule_row(vt.row(y))) head = y;
  const int body_from = head >= 0 ? head + 1 : top;
  bool auto_edits = false;
  for (int y = body_from; y < q; y++) {
    const std::string low = lower_row(vt.row(y));
    if (low.find("shift+tab to auto-approve") != std::string::npos) {
      auto_edits = true;
      continue;
    }
    std::string t(trim_left(text_of(vt, y)));
    if (t.empty() || t.starts_with("Requesting permission for")) continue;
    if (out.title.size() < 4) out.title.push_back(std::move(t));
  }
  if (head < 0) {
    // Clipped at the top: OSC 7501 carries a one-line summary of the request.
    if (const std::string msg = osc_message(vt); !msg.empty()) {
      out.title.insert(out.title.begin(), msg);
      if (out.title.size() > 4) out.title.resize(4);
    }
  }
  out.options = std::move(m.options);
  out.details.assign(out.options.size(), {});
  out.disabled.assign(out.options.size(), false);
  out.cursor = m.cursor;
  // When agy offers "shift+tab to auto-approve file edits" on a pending edit,
  // expose it directly as a choice so web and TUI users can accept this edit
  // and switch to accept-edits mode in one click.
  if (auto_edits) {
    out.option_keys.assign(out.options.size(), {});
    out.options.insert(out.options.begin() + 1, "Yes, and auto-approve file edits");
    out.details.insert(out.details.begin() + 1, {});
    out.disabled.insert(out.disabled.begin() + 1, false);
    out.option_keys.insert(out.option_keys.begin() + 1, {"\x1b[Z"});
    if (out.cursor >= 1) out.cursor++;
  }
  return true;
}

void AntigravityAdapter::observe_screen(const Vt& vt, SessionState& st) const {
  const int bottom = bottom_row(vt);
  if (bottom < 0) return;
  const std::string s = text_of(vt, bottom);
  std::string_view v = s;
  if (v.starts_with("? for shortcuts")) v.remove_prefix(15);
  else if (v.starts_with("esc to cancel")) v.remove_prefix(13);
  else return;
  v = trim_left(v);
  if (v.empty()) return;
  if (v == "accept-edits" || v.starts_with("accept-edits \xC2\xB7 ")) st.set("mode", "mode", "accept-edits");
  else if (v == "plan" || v.starts_with("plan \xC2\xB7 ")) st.set("mode", "mode", "plan");
  else if (v == "auto" || v.starts_with("auto \xC2\xB7 ")) st.set("mode", "mode", "auto");
  else if (v.find(" \xC2\xB7 ") != std::string_view::npos) st.set("mode", "mode", "default");
}

bool AntigravityAdapter::busy(const Liveness& l) const {
  const std::string state = reported_state(l.vt);
  if (!state.empty()) return state == "working";
  // Not reported: its footer while a turn runs, when no choice waits.
  const int bottom = bottom_row(l.vt);
  return bottom >= 0 && text_of(l.vt, bottom).starts_with("esc to cancel") && !screen_awaits_agy_input(l.vt);
}

bool AntigravityAdapter::awaits_input(const Vt& vt) const {
  std::string kind;
  if (reported_state(vt, &kind) == "blocked" && (kind == "permission" || kind == "question")) return true;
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
