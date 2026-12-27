#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "base/text.h"
#include "core/notes.h"
#include "ui/app.h"
#include "views/file_text.h"
#include "views/views.h"

namespace mico {
namespace {

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// The markdown a folder keeps for you and its agents: what is left to do in
// notes/TODO.md, the other notes there, and the guides agents read. Under a
// folder, what is open in its sub-projects too; under every folder, what is
// open anywhere. Beside the list, the file the selected row is from.
//
// The files are the only state: they are read again as they are shown, so
// what an agent or an editor writes is on screen within a second.
class NotesView final : public Pane {
 public:
  explicit NotesView(NotesTabState& st) : st_(st) {}
  std::string title() const override { return "Notes"; }
  void on_state_changed() override { read_ms_ = 0; }

  void render(Painter& p, bool focused) override {
    const Theme& th = app_->theme();
    p.clear(Style{th.text, th.panel});
    gather();
    const int W = p.width(), H = p.height();
    draw_heading(p);
    if (H < 4) return;
    p.hline(1, 1, std::max(0, W - 2), U'─', Style{th.border, th.panel});

    // The list, and the file beside it or, on a narrow pane, below it.
    const int top = 2;
    const bool side = W >= 100;
    list_rect_ = Rect{0, top, side ? std::clamp(W * 48 / 100, 46, W - 46) : W, H - top};
    detail_rect_ = Rect{};
    if (side) {
      detail_rect_ = Rect{list_rect_.w + 2, top, W - list_rect_.w - 3, H - top};
      for (int y = top; y < H; y++) p.put(list_rect_.w, y, U'│', Style{th.border, th.panel, attr::kDecor});
    } else if (H - top > 12) {
      list_rect_.h = (H - top) / 2;
      const int at = top + list_rect_.h;
      detail_rect_ = Rect{1, at + 1, W - 2, H - at - 1};
      p.hline(1, at, std::max(0, W - 2), U'─', Style{th.border, th.panel});
    }
    draw_list(p.sub(list_rect_), focused);
    if (detail_rect_.w > 4 && detail_rect_.h > 1) draw_detail(p.sub(detail_rect_));
  }

  bool on_key(const KeyEvent& k) override {
    switch (k.key) {
      case Key::Up: move(-1); return true;
      case Key::Down: move(+1); return true;
      case Key::PageUp: file_.scroll(-std::max(1, detail_rect_.h - 2)); return true;
      case Key::PageDown: file_.scroll(std::max(1, detail_rect_.h - 2)); return true;
      case Key::Home: select_first(0, +1); return true;
      case Key::End: select_first(int(lines_.size()) - 1, -1); return true;
      case Key::Enter: act(); return true;
      default: break;
    }
    if (k.is('k')) { move(-1); return true; }
    if (k.is('j')) { move(+1); return true; }
    if (k.is(' ')) { toggle(); return true; }
    for (const char* a : {"c", "n", "w", "h", "a"})
      if (k.is(char32_t(a[0]))) {
        on_action(a);
        return true;
      }
    return false;
  }

  bool on_mouse(const MouseEvent& m, Point local) override {
    const bool in_detail = local.x >= detail_rect_.x && local.y >= detail_rect_.y && detail_rect_.w > 0;
    if (m.kind == MouseKind::WheelUp || m.kind == MouseKind::WheelDown) {
      const int d = m.kind == MouseKind::WheelUp ? -3 : 3;
      if (in_detail) {
        file_.scroll(d);
      } else {
        scroll_ = std::clamp(scroll_ + d, 0, std::max(0, int(lines_.size()) - list_rect_.h));
      }
      return true;
    }
    if (m.kind != MouseKind::Press || m.button != MouseButton::Left || in_detail) return false;
    const int i = line_at(local);
    if (i < 0) return false;
    // The box ticks at once; a second click on the selected row does what
    // Enter would.
    const bool again = i == sel_;
    select(i);
    const Line& l = lines_[size_t(i)];
    if (l.kind == Kind::Task && local.x >= box_x(l) && local.x <= box_x(l) + 1) toggle();
    else if (again) act();
    return true;
  }

  std::vector<MenuItem> context_menu(Point local) override {
    if (const int i = line_at(local); i >= 0) select(i);
    std::vector<MenuItem> items;
    const auto add = [&](std::string label, std::string action, std::string hint = {}) {
      MenuItem it{std::move(label), std::move(action)};
      it.hint = std::move(hint);
      items.push_back(std::move(it));
    };
    if (const Line* l = selected()) {
      if (l->kind == Kind::Task) {
        add("Start a chat from this\xE2\x80\xA6", "c", "c");
        add(task(*l).done ? "Mark as not done" : "Mark as done", "tick", "Space");
      }
      if (l->kind == Kind::Task || l->kind == Kind::File) add("Open in the editor", "open", "Enter");
      if (l->kind == Kind::Place) add("Go to this folder", "open", "Enter");
      items.push_back(MenuItem::sep());
    }
    if (target()) {
      add("Add a todo\xE2\x80\xA6", "n", "n");
      add("New note\xE2\x80\xA6", "w", "w");
      if (!all_) {
        const notes::Folder& f = places_.front().folder;
        if (!f.told) add("Tell agents about these notes", "tell");
      }
    }
    add(st_.hide_done ? "Show what is done" : "Hide what is done", "h", "h");
    add(app_->all_folders() ? "Only this folder" : "All folders", "a", "a");
    return items;
  }

  void on_action(const std::string& a) override {
    if (a == "c") {
      const Line* l = selected();
      if (!l || l->kind != Kind::Task) return;
      const Place& pl = places_[size_t(l->place)];
      app_->chat_from_todo(pl.project, pl.sub, notes::task_message(notes::todo_path(pl.folder.home), task(*l)));
    } else if (a == "n") {
      const std::string* home = target();
      if (!home) return;
      const Line* l = selected();
      if (l && l->kind == Kind::Task) app_->ask_todo(*home, task(*l).section);
      else app_->ask_todo(*home);
    } else if (a == "w") {
      if (const std::string* home = target()) app_->ask_note(*home);
    } else if (a == "h") {
      st_.hide_done = !st_.hide_done;
      read_ms_ = 0;
      gather();
    } else if (a == "a") {
      app_->set_all_folders(!app_->all_folders());
    } else if (a == "tick") {
      toggle();
    } else if (a == "open") {
      act();
    } else if (a == "tell") {
      tell();
    }
  }

 private:
  enum class Kind {
    Heading, Section, Hint,  // not to be selected
    Place, Task, File, Tell,
  };
  struct Line {
    Kind kind;
    int place = 0;     // into places_
    int index = -1;    // a task's or a file's, into the place's folder
    bool guide = false;  // a file of guides, not notes
    std::string text{};
    std::string key{};  // keeps the selection on it
    bool selectable() const { return kind >= Kind::Place; }
  };
  // A folder or sub-project shown, and what is in it.
  struct Place {
    std::string label;
    std::string project;  // the tracked folder's path
    std::string sub;
    notes::Folder folder;
  };

  const notes::Task& task(const Line& l) const {
    return places_[size_t(l.place)].folder.tasks[size_t(l.index)];
  }
  const notes::File& file(const Line& l) const {
    const notes::Folder& f = places_[size_t(l.place)].folder;
    return (l.guide ? f.guides : f.notes)[size_t(l.index)];
  }
  const Line* selected() const { return sel_ >= 0 && size_t(sel_) < lines_.size() ? &lines_[size_t(sel_)] : nullptr; }

  // The folder a new todo or note goes to: the selected row's, else the one
  // the tab covers. Null when no folder is shown.
  const std::string* target() const {
    if (const Line* l = selected()) return &places_[size_t(l->place)].folder.home;
    return !all_ && !places_.empty() ? &places_.front().folder.home : nullptr;
  }

  // ------------------------------------------------------------ the model

  void gather() {
    const int64_t now = now_ms();
    if (read_ms_ && filter_ == app_->filter_version() && now - read_ms_ < 500) return;
    read_ms_ = now;
    filter_ = app_->filter_version();
    const App::ViewFilter f = app_->view_filter();
    all_ = !f.project;
    places_.clear();
    std::set<std::string> homes;  // sub-projects in one folder share its notes
    const auto place = [&](const Project& pr, const SubProject* sp, bool files) {
      Place pl;
      pl.project = pr.path;
      if (sp) pl.sub = sp->name;
      pl.label = sp ? pr.name + " \xE2\x80\xBA " + sub_label(sp->name) : pr.name;
      pl.folder = notes::read(sp ? sp->path : pr.path, files);
      if (homes.insert(pl.folder.home).second) places_.push_back(std::move(pl));
    };
    if (all_) {
      for (const Project& pr : app_->store().projects()) {
        place(pr, nullptr, false);
        for (const SubProject& sp : pr.subs) place(pr, &sp, false);
      }
    } else {
      place(*f.project, f.sub, true);
      for (const SubProject& sp : f.project->subs)
        if (!f.sub || (sp.name != f.sub->name && sub_within(sp.name, f.sub->name))) place(*f.project, &sp, false);
    }
    list_rows();
    restore();
    file_.refresh();
  }

  void add(Kind kind, int place, std::string text, std::string key = {}, int index = -1, bool guide = false) {
    lines_.push_back(Line{kind, place, index, guide, std::move(text), std::move(key)});
  }

  // A heading, set apart from what is above it.
  void add_heading(std::string text) {
    if (!lines_.empty()) add(Kind::Hint, 0, "");
    add(Kind::Heading, 0, std::move(text));
  }

  // Place `i`'s tasks, each section under its heading. Only those open when
  // `open_only`.
  void add_tasks(int i, bool open_only) {
    const notes::Folder& f = places_[size_t(i)].folder;
    std::string section;
    std::map<std::string, int> seen;  // the same words twice are two tasks
    for (size_t t = 0; t < f.tasks.size(); t++) {
      const notes::Task& k = f.tasks[t];
      const std::string key = "task\n" + f.home + "\n" + k.text + "\n" + std::to_string(seen[k.text]++);
      if (k.done && open_only) continue;
      if (k.section != section) {
        section = k.section;
        if (!section.empty()) add(Kind::Section, i, section);
      }
      add(Kind::Task, i, k.text, key, int(t));
    }
  }

  void list_rows() {
    lines_.clear();
    open_ = 0;
    for (const Place& pl : places_) open_ += pl.folder.open();
    int first_nested = 0;
    if (!all_ && !places_.empty()) {
      first_nested = 1;
      const notes::Folder& f = places_[0].folder;
      add_heading("Todo");
      const size_t before = lines_.size();
      add_tasks(0, st_.hide_done);
      if (lines_.size() == before)
        add(Kind::Hint, 0, f.tasks.empty() ? "nothing yet \xC2\xB7 n adds one" : "all done");
      add_heading("Notes");
      for (size_t i = 0; i < f.notes.size(); i++) add(Kind::File, 0, f.notes[i].name, f.notes[i].path, int(i));
      if (f.notes.empty()) add(Kind::Hint, 0, "none yet \xC2\xB7 w writes one");
      add_heading("Guides for agents");
      for (size_t i = 0; i < f.guides.size(); i++)
        add(Kind::File, 0, f.guides[i].name, f.guides[i].path, int(i), true);
      if (!f.told && (f.has_todo || !f.notes.empty()))
        add(Kind::Tell, 0, f.guides.empty() ? "write an AGENTS.md that points to these notes"
                                            : "point agents to these notes in AGENTS.md", "tell\n" + f.home);
      else if (f.guides.empty()) add(Kind::Hint, 0, "no AGENTS.md");
    }
    for (size_t i = size_t(first_nested); i < places_.size(); i++) {
      if (!places_[i].folder.open()) continue;
      if (!lines_.empty()) add(Kind::Hint, 0, "");
      add(Kind::Place, int(i), places_[i].label, "place\n" + places_[i].folder.home);
      add_tasks(int(i), true);
    }
    if (all_ && lines_.empty()) add(Kind::Hint, 0, "nothing to do in any folder \xC2\xB7 choose one to add to it");
  }

  // The selection found again in the new rows; where it was when its row is
  // gone.
  void restore() {
    int at = -1;
    for (size_t i = 0; i < lines_.size(); i++)
      if (lines_[i].selectable() && lines_[i].key == st_.sel) at = int(i);
    if (at >= 0) {
      if (at != sel_) follow_ = true;
      sel_ = at;
      return;
    }
    const int from = std::clamp(sel_, 0, std::max(0, int(lines_.size()) - 1));
    sel_ = -1;
    if (!select_first(from, +1)) select_first(from, -1);
  }

  void select(int i) {
    sel_ = i;
    st_.sel = lines_[size_t(i)].key;
    follow_ = true;
  }
  bool select_first(int from, int step) {
    for (int i = from; i >= 0 && i < int(lines_.size()); i += step)
      if (lines_[size_t(i)].selectable()) {
        select(i);
        return true;
      }
    return false;
  }
  void move(int step) { select_first(sel_ + step, step); }

  // ------------------------------------------------------------- the actions

  // Shows what a change to the files left, without waiting to be drawn.
  void changed(const std::string& error, const std::string& done = {}) {
    if (!error.empty()) app_->set_status(error);
    else if (!done.empty()) app_->set_status(done);
    read_ms_ = 0;
    gather();
  }

  void toggle() {
    const Line* l = selected();
    if (!l || l->kind != Kind::Task) return;
    const notes::Task t = task(*l);
    const std::string error =
        notes::set_done(notes::todo_path(places_[size_t(l->place)].folder.home), t, !t.done);
    changed(error, (t.done ? "to do again: " : "done: ") + text::oneline(t.text, 60));
  }

  void act() {
    const Line* l = selected();
    if (!l) return;
    const Place& pl = places_[size_t(l->place)];
    switch (l->kind) {
      case Kind::Task: app_->edit_from_tab(notes::todo_path(pl.folder.home), task(*l).line + 1); break;
      case Kind::File: app_->edit_from_tab(file(*l).path); break;
      case Kind::Tell: tell(); break;
      case Kind::Place: {
        // This pane is rebuilt once the selection moves: nothing of it is
        // used after.
        App& app = *app_;
        const std::string project = pl.project, sub = pl.sub;
        app.set_all_folders(false);
        const auto& ps = app.store().projects();
        for (size_t i = 0; i < ps.size(); i++)
          if (ps[i].path == project) app.select_project(int(i));
        app.select_sub(sub);
        break;
      }
      default: break;
    }
  }

  void tell() {
    if (all_ || places_.empty()) return;
    const notes::Folder f = places_.front().folder;
    const std::string error = notes::tell_agents(f.home);
    std::string done = "added to " + f.home.substr(f.home.rfind('/') + 1) + "/AGENTS.md";
    // Claude Code reads AGENTS.md only where there is no CLAUDE.md.
    if (std::any_of(f.guides.begin(), f.guides.end(), [](const notes::File& g) { return g.name == "CLAUDE.md"; }) &&
        std::none_of(f.guides.begin(), f.guides.end(), [](const notes::File& g) { return g.name == "AGENTS.md"; }))
      done += " \xC2\xB7 Claude reads CLAUDE.md here: add \xE2\x80\x9C@AGENTS.md\xE2\x80\x9D to it";
    changed(error, done);
  }

  // -------------------------------------------------------------- drawing

  int box_x(const Line& l) const { return 2 + std::min(task(l).indent, 12); }

  int line_at(Point local) const {
    if (local.y < list_rect_.y || local.y >= list_rect_.y + list_rect_.h || local.x < 0 || local.x >= list_rect_.w) return -1;
    const int i = scroll_ + local.y - list_rect_.y;
    return size_t(i) < lines_.size() && lines_[size_t(i)].selectable() ? i : -1;
  }

  void draw_heading(Painter& p) {
    const Theme& th = app_->theme();
    const int W = p.width();
    int x = 1 + p.text(1, 0, "Notes", Style{th.text, th.panel, attr::kBold}) + 2;
    // A chat has no notes of its own: with one in the filter, its folder's.
    const std::string where = all_ ? "all folders" : places_.empty() ? "" : places_.front().label;
    x += p.text_clipped(x, 0, where, Style{th.accent, th.panel}, std::max(0, W - x - 1));
    x += p.text_clipped(x, 0, " \xC2\xB7 " + (open_ ? std::to_string(open_) + " to do" : std::string("nothing to do")),
                        Style{th.dim, th.panel}, std::max(0, W - x - 1));
    const std::string keys = std::string("space tick \xC2\xB7 enter open \xC2\xB7 c chat \xC2\xB7 n todo \xC2\xB7 w note \xC2\xB7 h ") +
                             (st_.hide_done ? "show done" : "hide done") + " \xC2\xB7 a " +
                             (all_ ? "this folder" : "all folders");
    const int kw = text::str_width(keys);
    if (W - kw - 1 > x + 2) p.text(W - kw - 1, 0, keys, Style{th.dim, th.panel});
  }

  void draw_list(Painter p, bool focused) {
    const Theme& th = app_->theme();
    const int W = p.width(), H = p.height();
    if (follow_ && sel_ >= 0) {
      // With the row above it, which may be its heading.
      if (sel_ < scroll_ + 1) scroll_ = std::max(0, sel_ - 1);
      if (sel_ >= scroll_ + H) scroll_ = sel_ - H + 1;
      follow_ = false;
    }
    scroll_ = std::clamp(scroll_, 0, std::max(0, int(lines_.size()) - H));
    for (int r = 0; r < H && scroll_ + r < int(lines_.size()); r++) {
      const int i = scroll_ + r;
      const Line& l = lines_[size_t(i)];
      const bool sel = i == sel_;
      const Color bg = sel ? (focused ? th.sel_bg : th.sel_inactive) : th.panel;
      if (sel) p.fill(Rect{0, r, W, 1}, Style{th.text, bg});
      if (sel) p.put(0, r, U'▌', Style{th.accent, bg, attr::kDecor});
      const Style plain{th.text, bg, sel ? attr::kBold : uint16_t(0)}, dim{th.dim, bg};
      switch (l.kind) {
        case Kind::Heading: p.text_clipped(1, r, l.text, Style{th.heading, bg, attr::kBold}, W - 2); break;
        case Kind::Section: p.text_clipped(2, r, l.text, Style{th.accent, bg}, W - 3); break;
        case Kind::Hint: p.text_clipped(2, r, l.text, dim, W - 3); break;
        case Kind::Tell: p.text_clipped(2, r, "+ " + l.text, Style{th.accent, bg}, W - 3); break;
        case Kind::Place: {
          const std::string n = std::to_string(places_[size_t(l.place)].folder.open());
          const int x = 1 + p.text_clipped(1, r, l.text, Style{th.heading, bg, attr::kBold}, W - 6);
          p.text(x + 1, r, n, dim);
          break;
        }
        case Kind::Task: {
          const notes::Task& t = task(l);
          p.text(box_x(l), r, t.done ? "\xE2\x98\x91" : "\xE2\x98\x90", Style{t.done ? th.dim : th.accent, bg});
          const int x = box_x(l) + 2;
          p.text_clipped(x, r, l.text, t.done ? Style{th.dim, bg, attr::kStrike} : plain, std::max(0, W - x - 1));
          break;
        }
        case Kind::File: {
          const std::string when = ago(file(l).mtime);
          const int ww = text::str_width(when);
          p.text_clipped(2, r, l.text, plain, std::max(0, W - ww - 5));
          p.text(W - ww - 1, r, when, dim);
          break;
        }
      }
    }
  }

  void draw_detail(Painter p) {
    const Theme& th = app_->theme();
    const Line* l = selected();
    if (!l) return;
    const notes::Folder& f = places_[size_t(l->place)].folder;
    if (l->kind == Kind::Tell) {
      const std::string says = "AGENTS.md would gain this line, for you to commit or reword:\n\n" + notes::agents_line(f.home) +
                               "\n\nEnter adds it.";
      std::vector<text::Span> rows;
      text::wrap_spans(says, p.width(), rows);
      for (size_t i = 0; i < rows.size(); i++)
        p.text(0, int(i), std::string_view(says).substr(rows[i].off, rows[i].len), Style{i ? th.text : th.dim, th.panel});
      return;
    }
    const std::string path = l->kind == Kind::File ? file(*l).path : notes::todo_path(f.home);
    if (file_.path() != path) file_.open(path);
    if (shown_ != l->key) {
      shown_ = l->key;
      if (l->kind == Kind::Task) file_.reveal(task(*l).line + 1);
    }
    p.text_clipped(0, 0, path.starts_with(f.home + "/") ? path.substr(f.home.size() + 1) : path, Style{th.dim, th.panel},
                   p.width());
    if (!file_.note().empty()) p.text_clipped(0, 1, file_.note(), Style{th.dim, th.panel}, p.width());
    Painter body = p.sub(Rect{0, 2, p.width(), p.height() - 2});
    file_.render(body, th);
  }

  NotesTabState& st_;
  std::vector<Place> places_;  // the one the tab covers first, unless it covers all
  std::vector<Line> lines_;
  bool all_ = false;
  int open_ = 0;
  int sel_ = -1, scroll_ = 0;
  bool follow_ = false;  // the selection moved: bring it into view
  int64_t read_ms_ = 0;
  uint64_t filter_ = 0;
  Rect list_rect_{}, detail_rect_{};
  FileText file_;
  std::string shown_;  // the row the file was last scrolled for
};

}  // namespace

PanePtr make_notes_view(NotesTabState& state) { return std::make_unique<NotesView>(state); }

}  // namespace mico
