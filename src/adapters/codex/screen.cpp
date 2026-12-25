#include "adapters/codex/codex.h"

#include <algorithm>
#include <cstdlib>

#include "adapters/adapters.h"
#include "adapters/screen.h"
#include "base/text.h"

namespace mico {

// The lowest row on screen led by Codex's "›", with what follows it; -1 when
// there is none. That is its input box, or a dialog's focused choice.
static int codex_cursor_row(const Vt& vt, std::string& rest) {
  const int top = std::max(0, vt.total_rows() - vt.height());
  for (int y = vt.total_rows() - 1; y >= top; --y) {
    const std::string t = row_text(vt.row(y));
    const std::string_view v = trim_left(t);
    if (!v.starts_with("\xE2\x80\xBA")) continue;  // ›
    rest = std::string(trim_left(v.substr(3)));
    return y;
  }
  return -1;
}

static bool is_numbered_choice(std::string_view v) {
  size_t i = 0;
  while (i < v.size() && v[i] >= '0' && v[i] <= '9') i++;
  return i > 0 && i < v.size() && v[i] == '.';
}

bool screen_shows_codex_activity(const Vt& vt) {
  std::string rest;
  const int box = codex_cursor_row(vt, rest);
  if (box < 0 || is_numbered_choice(rest)) return false;
  // Queued messages can sit between the status line and the box.
  const int top = std::max(0, vt.total_rows() - vt.height());
  for (int y = box - 1; y >= std::max(top, box - 8); --y) {
    const VtRow& r = vt.row(y);
    if (row_text(r).find("esc to interrupt") != std::string::npos && row_is_status(r)) return true;
  }
  return false;
}

bool screen_awaits_codex_input(const Vt& vt) {
  std::string rest;
  return codex_cursor_row(vt, rest) >= 0 && is_numbered_choice(rest);
}

bool parse_codex_permission_prompt(const Vt& vt, PermissionPrompt& out) {
  out = PermissionPrompt{};
  int bottom = vt.total_rows() - 1;
  while (bottom >= 0 && row_is_blank(vt.row(bottom))) bottom--;
  if (bottom < 0) return false;
  // "Press enter to confirm or esc to cancel" under an approval; the plan's
  // choice says "enter select · esc back" or "… to confirm or esc to go back".
  int footer = -1;
  for (int y = bottom; y >= std::max(0, bottom - 2); y--) {
    const std::string t = row_text(vt.row(y));
    if (t.find("enter to confirm") != std::string::npos || t.find("enter select") != std::string::npos) {
      footer = y;
      break;
    }
  }
  if (footer < 0) return false;

  std::vector<std::string> options;
  const int y = read_choices(vt, footer, "\xE2\x80\xBA", options, out.cursor);  // ›
  if (y < 0) return false;

  // Codex's question heads the dialog; what is asked about (the reason, the
  // command, a patch) sits between it and the choices. Above it is the
  // conversation, which ends at the prompt you sent, led by "›".
  int q = -1;
  for (int t = y; t >= std::max(0, y - 80); t--) {
    const std::string s(trim_left(row_text(vt.row(t))));
    if (s.starts_with("\xE2\x80\xBA")) break;
    if (s == "Implement this plan?") out.plan = true;
    else if (!((s.starts_with("Would you like") || s.starts_with("Do you want")) && s.ends_with('?'))) continue;
    q = t;
    out.question = s;
    break;
  }
  if (q < 0) return false;

  for (auto& o : options) {
    std::string detail;
    if (out.plan) {
      // The plan's choices are a label and, past a gap, what it does.
      const size_t gap = o.find("  ");
      if (gap != std::string::npos) {
        detail = std::string(trim_left(std::string_view(o).substr(gap)));
        o.resize(gap);
      }
    } else {
      // The key each choice also answers to, "(y)", "(esc)", is not its label.
      const size_t open = o.rfind(" (");
      if (open != std::string::npos && o.back() == ')' && o.size() - open <= 6) o.resize(open);
    }
    static constexpr std::string_view kDisabled = " (disabled)";
    const bool off = o.ends_with(kDisabled);
    if (off) o.resize(o.size() - kDisabled.size());
    out.details.push_back(std::move(detail));
    out.disabled.push_back(off);
  }
  for (int t = q + 1; t <= y && out.title.size() < 4; t++) {
    const VtRow& r = vt.row(t);
    if (row_is_blank(r)) continue;
    std::string s(trim_left(row_text(r)));
    if (s.starts_with("Environment: ")) continue;  // where it runs, not what
    out.title.push_back(std::move(s));
  }
  out.options = std::move(options);
  return true;
}

bool CodexAdapter::permission_prompt(const Vt& vt, PermissionPrompt& out) const {
  return parse_codex_permission_prompt(vt, out);
}

// Codex's folder trust dialog, as 0.160 draws it in place of the input box:
//   Folder access / Trust this folder? … / › 1. Trust and continue /
//   2. Back to Agent Command Center / enter continue · esc back
// (older releases: "Do you trust the contents of this directory?", "1. Yes,
// continue"). Its key line is the screen's last, so a conversation quoting
// the dialog is not taken for it.
namespace {

enum class Dialog { None, Trust, Update, Manual };
struct Startup {
  Dialog kind = Dialog::None;
  int heading = -1;
};

// The hint can wrap in a split pane. Search only the current screen and
// stop at the heading nearest the choices, even on a resumed conversation.
Startup codex_dialog(const Vt& vt) {
  const int top = std::max(0, vt.total_rows() - vt.height());
  int bottom = vt.total_rows() - 1;
  while (bottom >= top && row_is_blank(vt.row(bottom))) --bottom;
  if (bottom < top) return {};
  std::string hint = lower_row(vt.row(bottom));
  if (bottom > top && hint.find("esc") != std::string::npos)
    hint = lower_row(vt.row(bottom - 1)) + " " + hint;
  if (hint.find("enter continue") == std::string::npos && hint.find("press enter") == std::string::npos &&
      hint.find("enter to confirm") == std::string::npos && hint.find("enter select") == std::string::npos &&
      hint.find("enter to select") == std::string::npos &&
      hint.find("enter to continue") == std::string::npos) return {};
  bool choice = false;
  for (int y = bottom - 1; y >= std::max(top, bottom - 24); --y) {
    const std::string t = lower_row(vt.row(y));
    auto line = trim_left(t);
    if (line.starts_with("›")) {
      line = trim_left(line.substr(3));
      if (!is_numbered_choice(line)) return {};
      choice = true;
    }
    if (!choice) continue;
    if (line.starts_with("select model") || line.starts_with("select reasoning") ||
        line.starts_with("update model permissions")) return {};
    if (line.find("update available") != std::string_view::npos || line.starts_with("update codex"))
      return {Dialog::Update, y};
    if (line.starts_with("trust this folder?") || line.starts_with("do you trust the contents of this directory"))
      return {Dialog::Trust, y};
    if (line.starts_with("trust this") || line.starts_with("do you trust this") ||
        line.find("not trusted") != std::string_view::npos)
      return {Dialog::Manual, y};
  }
  return {};
}

// How far the cursor is from the choice `wanted` picks, in rows; kNoMove when
// either is not on screen.
constexpr int kNoMove = -1000;
template <class Wanted>
int codex_moves_to(const Vt& vt, int heading, Wanted wanted) {
  const int bottom = vt.total_rows() - 1;
  int cursor = -1, target = -1, choice = 0;
  for (int y = heading + 1; y <= bottom; y++) {
    const std::string t = row_text(vt.row(y));
    std::string_view v = trim_left(t);
    const bool focused = v.starts_with("\xE2\x80\xBA");  // ›
    if (focused) v = trim_left(v.substr(3));
    if (!is_numbered_choice(v)) continue;
    if (focused) cursor = choice;
    if (target < 0 && wanted(trim_left(v.substr(v.find('.') + 1)))) target = choice;
    choice++;
  }
  if (cursor < 0 || target < 0) return kNoMove;
  return target - cursor;
}

}  // namespace

bool CodexAdapter::startup_prompt(const Vt& vt) const { return codex_dialog(vt).kind != Dialog::None; }

// Move only to a known choice. "Skip until next version" changes preferences.
std::string CodexAdapter::startup_answer(const Vt& vt, bool* confirms) const {
  const auto dialog = codex_dialog(vt);
  if (dialog.kind == Dialog::None || dialog.kind == Dialog::Manual) return {};
  const int moves = codex_moves_to(vt, dialog.heading, [&](std::string_view label) {
    if (dialog.kind == Dialog::Update) return label == "Skip";
    return label == "Trust and continue" || label == "Yes, continue";
  });
  if (moves == kNoMove) return {};
  *confirms = moves == 0;
  return moves > 0 ? "\x1b[B" : moves < 0 ? "\x1b[A" : "\r";
}

// The splash already has an editable box, but no model/status line. Its
// only footer is "? for shortcuts". Trust and update prompts can still
// replace it seconds later. The same logo can remain once startup finishes.
static bool codex_loading(const Vt& vt, int box) {
  for (int y = box + 1; y < vt.total_rows(); ++y) {
    const auto& row = vt.row(y);
    if (row_is_chrome(row) || row_is_blank(row)) continue;
    const auto text = lower_row(row);
    if (text.find("waiting for startup") != std::string::npos) return true;
    if (trim_left(text) != "? for shortcuts") return false;
  }
  const int top = std::max(0, vt.total_rows() - vt.height());
  for (int y = box - 1; y >= top; --y) {
    if (row_is_committed_bullet(vt.row(y))) break;
    if (row_text(vt.row(y)).find(">_ OpenAI Codex (v") != std::string::npos) return true;
  }
  return false;
}

// Its input box: the lowest "›" row, when that is not a dialog's choice.
// Codex draws it before it opens its update dialog over it, so being on
// screen is not enough by itself (LiveSession::takes_input waits a moment).
bool CodexAdapter::input_ready(const Vt& vt) const {
  std::string rest;
  const int y = codex_cursor_row(vt, rest);
  return y >= 0 && !is_numbered_choice(rest) && !startup_prompt(vt) && !codex_loading(vt, y);
}

bool CodexAdapter::command_input(const Vt& vt, std::string_view expected) const {
  std::string rest;
  const int y = codex_cursor_row(vt, rest);
  if (y < 0 || codex_loading(vt, y)) return false;
  if (rest == expected) return true;
  if (!expected.empty() || rest.starts_with('/') || is_numbered_choice(rest)) return false;
  // The text in an untouched box is a dim hint. Older versions use a
  // rotating set of examples in place of "Ask Codex to do anything".
  if (rest == "Ask Codex to do anything") return true;
  for (const Cell& c : vt.row(y))
    if (c.width && c.cp && c.cp != U' ' && c.cp != U'›') return (c.st.a & attr::kDim) != 0;
  return false;
}

int CodexAdapter::command_menu(const Vt& vt, std::string_view command, size_t step) const {
  std::string rest;
  const int cursor = codex_cursor_row(vt, rest);
  if (cursor < 0 || !is_numbered_choice(rest)) return -1;
  // Never pick a number from the conversation above the active menu, or
  // take the previous menu's default while waiting for the next redraw.
  for (int y = cursor - 1; y >= std::max(0, vt.total_rows() - vt.height()); --y) {
    const std::string t = lower_row(vt.row(y));
    const auto v = trim_left(t);
    if (v.starts_with("›") || v.ends_with('?')) break;
    if (command == "/model") {
      if (v.starts_with("select model")) return step == 2 ? y + 1 : -1;
      if (v.starts_with("select reasoning") || v.starts_with("advanced reasoning"))
        return step == 3 ? y + 1 : -1;
    } else if (command == "/permissions" && (v == "permissions" || v == "update model permissions" ||
                                              v.starts_with("select permissions"))) {
      return y + 1;
    }
  }
  return -1;
}

std::string CodexAdapter::screen_reply(const Vt& vt) const {
  return mico::screen_reply(vt, ReplyLayout::Codex);
}

std::string CodexAdapter::async_reply(const std::vector<AsyncReply>& replies) const {
  if (replies.empty() || replies[0].call_id.empty()) return Adapter::async_reply(replies);
  return async_reply_envelope(replies);
}

}  // namespace mico
