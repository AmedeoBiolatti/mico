#pragma once
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "vt/surface.h"
#include "base/handoff.h"

namespace mico {

using VtRow = std::vector<Cell>;

// A terminal emulator: bytes in, cell grid out. Both agents render inline
// rather than on the alternate screen, so scrollback is ours to keep and is
// part of the model, not an afterthought.
class Vt {
 public:
  void resize(int w, int h);
  void write(std::string_view bytes);
  void trim_history(size_t bytes);
  // Moves whenever the screen may have changed, and is never the same for two
  // different screens, even of two emulators: what reads of the screen are
  // cached against, so a frame reads it once and an idle agent's not at all.
  uint64_t generation() const { return gen_; }

  int width() const { return w_; }
  int height() const { return h_; }

  // Rows addressed across scrollback + screen: 0 is the oldest retained line.
  // History may omit trailing default blanks. Live rows are always full width.
  int total_rows() const { return int(scrollback_.size()) + h_; }
  const VtRow& row(int i) const;

  Point cursor() const { return {cx_, cy_}; }
  bool cursor_visible() const { return cursor_visible_; }
  bool alt_screen() const { return alt_; }

  // Which input protocols the application asked for; the raw pane forwards
  // mouse events only when the agent actually wants them.
  bool wants_mouse() const { return mouse_mode_ != 0; }
  bool sgr_mouse() const { return sgr_mouse_; }
  bool app_cursor_keys() const { return app_cursor_; }
  bool bracketed_paste() const { return bracketed_paste_; }
  // What the agent last reported of itself over OSC 7501, the terminal
  // status Antigravity CLI sends ("state=working:app=antigravity",
  // "state=blocked:kind=permission:app=antigravity:msg=<base64>"); empty
  // until it does.
  const std::string& agent_status() const { return agent_status_; }
  void handoff(Handoff& h);

 private:
  // Sequences arrive split across reads, so every multi-byte form needs a
  // state rather than a look-ahead into the current buffer.
  enum class State { Ground, Esc, EscFinal, Csi, Osc, OscEsc, StringIgnore, StringEsc };

  VtRow& line(int y);
  void put(char32_t cp, int w);
  // A code point that may belong to the glyph just printed: an emoji's
  // selector, skin tone or ZWJ partner, a flag's second letter, a combining
  // mark. Joins it to that cell when it does and says so.
  bool extend(char32_t cp);
  // Bulk path for a run of printable ASCII, which is nearly all agent output.
  void put_ascii_run(std::string_view s);
  void newline();
  void index();          // move down, scrolling within the margins
  void reverse_index();
  void carriage_return() { cx_ = 0; wrap_pending_ = false; }
  void scroll_up(int n);
  void archive(const VtRow& row);
  void scroll_down(int n);
  void erase_in_display(int mode);
  void erase_in_line(int mode);
  void insert_lines(int n);
  void delete_lines(int n);
  void insert_chars(int n);
  void delete_chars(int n);
  void erase_chars(int n);
  void set_cursor(int x, int y);
  // A row of the screen's width, cleared: a copy of blank_row_, which is one
  // memmove where filling twenty-byte cells one at a time is not.
  void blank(VtRow& r) const { r = blank_row_; }

  void exec_csi(char final);
  void exec_sgr();
  void set_mode(bool on);
  void exec_esc(char b);
  // An OSC string has ended: the one kept is an agent's status report.
  void end_osc();
  static constexpr size_t kMaxOsc = 1024;
  int param(size_t i, int fallback) const;

  int w_ = 80, h_ = 24;
  int cx_ = 0, cy_ = 0;
  int saved_cx_ = 0, saved_cy_ = 0;
  int top_ = 0, bot_ = 23;  // scrolling region, inclusive
  bool wrap_pending_ = false;
  bool autowrap_ = true;
  bool cursor_visible_ = true;
  bool alt_ = false;
  bool app_cursor_ = false;
  bool sgr_mouse_ = false;
  bool bracketed_paste_ = false;
  int mouse_mode_ = 0;

  Style cur_{};
  Style saved_style_{};

  VtRow blank_row_;
  std::vector<VtRow> screen_;
  std::vector<VtRow> alt_buf_;
  std::deque<VtRow> scrollback_;
  size_t scrollback_bytes_ = 0;

  State state_ = State::Ground;
  std::string params_;
  std::string osc_;  // the OSC string being read, while it is short enough to be wanted
  std::string agent_status_;
  std::string intermediates_;
  std::vector<int> nums_;
  std::string utf8_;  // partial multi-byte character across write() calls
  // The glyph put() printed last, and where the cursor was left after it: a
  // code point extends it only if nothing has happened in between.
  char32_t last_cp_ = 0;
  int last_x_ = -1, last_y_ = -1, after_x_ = -1;
  bool after_wrap_ = false;
  uint64_t gen_ = 0;
  static uint64_t next_generation() {
    static uint64_t n = 0;
    return ++n;
  }
};

}  // namespace mico
