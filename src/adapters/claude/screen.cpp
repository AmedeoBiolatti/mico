#include "adapters/claude/claude.h"

#include <algorithm>
#include <cstdlib>

#include "adapters/screen.h"
#include "base/text.h"

namespace mico {

bool screen_shows_claude_activity(const Vt& vt) {
  if (!claude_activity_line(vt).empty()) return true;
  // While a reply streams Claude drops its spinner line, but the footer under
  // the input box still offers to interrupt.
  const int visible_top = std::max(0, vt.total_rows() - vt.height());
  int bottom = vt.total_rows() - 1;
  while (bottom >= visible_top && row_is_blank(vt.row(bottom))) --bottom;
  // Only in the footer, under the box's lower rule: the conversation can
  // quote the words too.
  bool says = false;
  for (int y = bottom; y >= std::max(visible_top, bottom - 3); --y) {
    const VtRow& r = vt.row(y);
    if (row_is_chrome(r)) return says;
    std::string line;
    for (const Cell& c : r)
      if (c.width && c.cp < 0x80) line.push_back(char(c.cp ? c.cp : ' '));
    says |= line.find("esc to interrupt") != std::string::npos;
  }
  return false;
}

std::string claude_activity_line(const Vt& vt) {
  const int visible_top = std::max(0, vt.total_rows() - vt.height());
  int bottom = vt.total_rows() - 1;
  while (bottom >= visible_top && row_is_blank(vt.row(bottom))) --bottom;
  for (int y = bottom; y >= std::max(visible_top, bottom - 12); --y) {
    const auto& row = vt.row(y);
    if (row_is_committed_bullet(row)) break;
    const char32_t lead = row_lead(row);
    // Claude cycles these star-shaped spinner frames. Its completed
    // "Worked for ..." line can use the same glyph, but has no ellipsis.
    const bool spinner = lead == U'*' || lead == U'·' || lead == U'∗' ||
                         (lead >= 0x2722 && lead <= 0x273D);
    if (!spinner) continue;
    std::string line;
    for (const Cell& c : row)
      if (c.width) text::encode(c.cp ? c.cp : U' ', line);
    if (line.find("…") != std::string::npos || line.find("...") != std::string::npos ||
        line.find("esc to interrupt") != std::string::npos) return line;
  }
  return {};
}

namespace {

bool plan_heading(std::string_view text) {
  return text == "Plan" || text == "Plan:" || text.starts_with("Plan ·") ||
         text.starts_with("Claude's plan") || text.starts_with("Claude’s plan") ||
         text.starts_with("Here is Claude's plan") || text.starts_with("Here is Claude’s plan") ||
         text.starts_with("Plan preview") ||
         text.starts_with("~/.claude/plans/");
}

// Strip the frame and common padding, preserving indentation within the plan.
// This is a fallback when the call containing the original markdown hasn't
// reached the transcript yet. Never open a path taken from terminal output.
std::string plan_rows(const Vt& vt, int start, int end, int from, int to) {
  int indent = to;
  for (int y = start; y < end; ++y) {
    const auto& row = vt.row(y);
    const auto line = row_text(row, from, to);
    const auto v = trim_left(line);
    if (v.empty()) continue;
    if (v.starts_with("╌") || v.starts_with("──") || v == "↓" || v.starts_with("ctrl+g ")) {
      if (indent < to) { end = y; break; }
      start = y + 1;
      continue;
    }
    if (indent == to) start = y;
    for (int x = from; x < std::min(int(row.size()), indent); ++x)
      if (row[x].width && row[x].cp && row[x].cp != U' ') { indent = x; break; }
  }
  return indent == to ? std::string() : rows_markdown(vt, start, end, indent, to, to);
}

}  // namespace

bool parse_permission_prompt(const Vt& vt, PermissionPrompt& out) {
  out = PermissionPrompt{};
  int first = std::max(0, vt.total_rows() - vt.height()), bottom = vt.total_rows() - 1;
  while (bottom >= first && row_is_blank(vt.row(bottom))) --bottom;
  if (bottom < first) return false;
  while (first < bottom && row_is_blank(vt.row(first))) ++first;

  // A plan may occupy the right side, with the approval at the left. The
  // next column must never become part of a label or its wrapped text.
  int footer = -1;
  for (int y = bottom; y >= std::max(first, bottom - 3); --y) {
    const std::string t = lower_row(vt.row(y));
    if (t.find("esc to cancel") != std::string::npos) {
      footer = y;
      out.amend = t.find("tab to amend") != std::string::npos;
      break;
    }
  }
  const int edge = side_panel_edge(vt, first, bottom + 1, 0);
  if (edge >= vt.width() / 3 && edge > 0) {
    for (int y = first; y <= bottom; ++y) {
      const auto line = row_text(vt.row(y), edge + 1);
      if (!plan_heading(trim_left(line))) continue;
      out.plan_text = plan_rows(vt, y + 1, bottom + 1, edge + 1, vt.width());
      break;
    }
  }
  if (footer < 0) return false;

  // A hint below "Tell Claude what to change" is not another choice.
  int choices_end = footer;
  while (choices_end > first) {
    const std::string line = row_text(vt.row(choices_end - 1), 0, edge);
    auto v = trim_left(line);
    if (!v.empty() && !v.starts_with("shift+tab to approve") && !v.starts_with("Shift+Tab to approve")) break;
    --choices_end;
  }
  std::vector<std::string> options;
  const int y = read_choices(vt, choices_end, "❯", options, out.cursor, edge);
  if (y < first) return false;
  const std::string q(trim_left(row_text(vt.row(y), 0, edge)));
  if (!((q.starts_with("Do you want") || q.starts_with("Would you like")) && q.ends_with('?')) &&
      q != "Ready to code?") return false;
  out.question = q;
  out.options = std::move(options);
  out.plan = !out.plan_text.empty() || q == "Ready to code?" ||
             lower_row(vt.row(footer)).find(".claude/plans/") != std::string::npos;
  // A solid rule can separate the plan from its choices, so look above
  // that rule too, stopping at a previous prompt or reply.
  for (int t = y - 1; t >= first; --t) {
    const std::string line = row_text(vt.row(t), 0, edge);
    const auto v = trim_left(line);
    if (v.starts_with("❯") || v.starts_with("●")) break;
    if (v == "Ready to code?" || plan_heading(v)) {
      out.plan = true;
      if (out.plan_text.empty()) out.plan_text = plan_rows(vt, t + 1, y, 0, edge < 0 ? vt.width() : edge);
      break;
    }
  }
  if (out.plan) return true;
  int top = y - 1;
  while (top >= first && y - top < 60 && row_lead(vt.row(top)) != U'─') --top;
  for (int t = top + 1; t < y && out.title.size() < 4; ++t) {
    const auto line = row_text(vt.row(t), 0, edge);
    const auto v = trim_left(line);
    if (v.starts_with("╌")) break;
    if (!v.empty()) out.title.emplace_back(v);
  }
  return true;
}

// Keep recognition separate from what can be answered automatically. Newer
// Claude versions may also ask to trust the home folder or a parent repo.
static int startup_heading(const Vt& vt, bool include_update) {
  const int top = std::max(0, vt.total_rows() - vt.height());
  int bottom = vt.total_rows() - 1;
  while (bottom >= top && row_is_blank(vt.row(bottom))) --bottom;
  if (bottom < top) return -1;
  const std::string last = lower_row(vt.row(bottom));
  if (last.find("enter to confirm") == std::string::npos && last.find("esc to cancel") == std::string::npos &&
      last.find("enter to continue") == std::string::npos) return -1;
  bool choice = false;
  for (int y = bottom - 1; y >= std::max(top, bottom - 24); --y) {
    const std::string t = lower_row(vt.row(y));
    const auto v = trim_left(t);
    if (v.starts_with("❯")) choice = true;
    if (choice && include_update && (v.starts_with("update claude") || v.starts_with("update available"))) return y;
    if (choice && (v.starts_with("trust this ") || v.starts_with("do you trust ") ||
                   v.starts_with("quick safety check") || v.find("not trusted") != std::string_view::npos))
      return y;
  }
  return -1;
}

int trust_prompt_moves(const Vt& vt) {
  const int heading = startup_heading(vt, false);
  if (heading < 0) return kNoTrustMove;
  const auto question = lower_row(vt.row(heading));
  if (question.find("home folder") != std::string::npos || question.find("repository") != std::string::npos ||
      question.find("not trusted") != std::string::npos) return kNoTrustMove;
  int cursor = -1, yes = -1, choice = 0;
  for (int y = heading + 1; y < vt.total_rows(); ++y) {
    const std::string t = row_text(vt.row(y));
    auto v = trim_left(t);
    const bool focused = v.starts_with("❯");
    if (focused) v = trim_left(v.substr(3));
    if (v.size() >= 3 && v[0] >= '1' && v[0] <= '9' && v[1] == '.') v = trim_left(v.substr(2));
    if (!focused && !v.starts_with("Yes") && !v.starts_with("No")) continue;
    if (focused) cursor = choice;
    if (v == "Yes, I trust this folder") yes = choice;
    ++choice;
  }
  if (cursor < 0 || yes < 0) return kNoTrustMove;
  return yes - cursor;
}

bool screen_is_trust_prompt(const Vt& vt) { return startup_heading(vt, false) >= 0; }
bool ClaudeAdapter::startup_prompt(const Vt& vt) const { return startup_heading(vt, true) >= 0; }

bool parse_btw_panel(const Vt& vt, BtwPanel& out) {
  out = BtwPanel{};
  const int total = vt.total_rows();
  const int visible_top = std::max(0, total - vt.height());
  int bottom = total - 1;
  while (bottom >= visible_top && row_is_blank(vt.row(bottom))) bottom--;
  if (bottom < visible_top) return false;
  // The key line closes the panel: indented, and it always offers Esc.
  const std::string hint = row_text(vt.row(bottom));
  if (row_indent(vt.row(bottom)) != 4 || hint.find("Esc to close") == std::string::npos) return false;
  // Up from the key line: the answer (indented six, or blank), then the
  // questions (indented four, "/btw …"). The rule of upper blocks that opens
  // the panel is not always drawn — not in a chat with nothing in it yet —
  // so it is where the scan stops, not what it looks for.
  int answer_from = -1, y = bottom - 1;
  for (; y >= visible_top; y--) {
    const VtRow& r = vt.row(y);
    if (row_is_blank(r)) continue;
    if (row_indent(r) >= 6) {
      answer_from = y;
      continue;
    }
    break;
  }
  std::vector<std::pair<std::string, bool>> asked;  // newest first
  for (; y >= visible_top; y--) {
    const VtRow& r = vt.row(y);
    if (row_is_blank(r)) continue;
    const std::string t = row_text(r);
    const std::string_view body = trim_left(t);
    if (row_indent(r) != 4 || !body.starts_with("/btw ")) break;
    // The question being shown is drawn in bold, the others dim.
    asked.push_back({std::string(body.substr(5)), (r[4].st.a & attr::kBold) != 0});
  }
  for (size_t i = asked.size(); i-- > 0;) {
    out.questions.push_back(std::move(asked[i].first));
    if (asked[i].second) out.current = int(out.questions.size()) - 1;
  }
  if (out.questions.empty()) return false;
  if (out.current < 0) out.current = int(out.questions.size()) - 1;
  out.hint = std::string(trim_left(hint));
  if (answer_from < 0) return true;
  int end = bottom;
  while (end > answer_from && row_is_blank(vt.row(end - 1))) end--;
  // "✽ Answering…" alone, a spinner glyph before it, while it thinks.
  if (end - answer_from == 1) {
    const std::string t = row_text(vt.row(answer_from));
    if (t.find("Answering") != std::string::npos && t.find("\xE2\x80\xA6") != std::string::npos) {
      out.answering = true;
      return true;
    }
  }
  // Claude wraps the answer two columns short of the edge.
  out.answer = rows_markdown(vt, answer_from, end, 6, vt.width() - 2);
  return true;
}

bool ClaudeAdapter::permission_prompt(const Vt& vt, PermissionPrompt& out) const {
  return parse_permission_prompt(vt, out);
}

bool ClaudeAdapter::awaits_input(const Vt& vt) const {
  // The side-question panel waits for nothing: its answer is on screen (and in
  // mico's chat), and the conversation goes on whether or not it is closed.
  if (BtwPanel btw; parse_btw_panel(vt, btw)) return false;
  return screen_awaits_input(vt);
}

bool ClaudeAdapter::side_panel(const Vt& vt, BtwPanel& out) const { return parse_btw_panel(vt, out); }

// Read from Claude's spinner row only; the rest of its screen is conversation
// and may mention compaction for other reasons.
bool ClaudeAdapter::compacting(const Vt& vt) const {
  return claude_activity_line(vt).find("Compacting") != std::string::npos;
}

std::string ClaudeAdapter::screen_reply(const Vt& vt) const {
  return mico::screen_reply(vt, ReplyLayout::Claude);
}

MenuKeys ClaudeAdapter::menu_keys() const {
  MenuKeys k;
  k.starts_at_recommended = false;
  k.multi_buttons = true;
  k.paced = true;
  return k;
}

}  // namespace mico
