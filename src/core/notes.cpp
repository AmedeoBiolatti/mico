#include "core/notes.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

#include "base/fs.h"
#include "base/path.h"
#include "core/git.h"

namespace mico::notes {
namespace {

constexpr size_t kMaxFile = 4u << 20;  // a longer file is not a note
constexpr size_t kMaxFiles = 500;

// The whole file, or false: a part of one must never be written back.
bool read_all(const std::string& path, std::string& out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st{};
  bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && size_t(st.st_size) <= kMaxFile;
  char buf[16384];
  while (ok) {
    const ssize_t n = ::read(fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) ok = false;
    if (n <= 0) break;
    out.append(buf, size_t(n));
    if (out.size() > kMaxFile) ok = false;
  }
  ::close(fd);
  return ok;
}

// Writes it back as it was: through a link to the file it names, and with the
// permissions it had.
std::string write_all(const std::string& path, std::string_view data) {
  std::string target = path;
  int mode = 0644;
  char real[PATH_MAX];
  struct stat st{};
  if (realpath(path.c_str(), real)) target = real;
  if (stat(target.c_str(), &st) == 0) mode = int(st.st_mode & 0777);
  if (write_file_atomic(target, data, mode)) return {};
  return "could not write " + path + ": " + strerror(errno);
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

// Typed text as one line of a file.
std::string one_line(std::string_view s) {
  std::string out;
  for (const char c : s) out.push_back(uint8_t(c) < 0x20 || c == 0x7F ? ' ' : c);
  return std::string(trim(out));
}

// Lines without their "\n"; one after the last "\n" is no line.
std::vector<std::string_view> lines_of(std::string_view s) {
  std::vector<std::string_view> out;
  for (size_t at = 0; at < s.size();) {
    size_t nl = s.find('\n', at);
    if (nl == std::string_view::npos) nl = s.size();
    out.push_back(s.substr(at, nl - at));
    at = nl + 1;
  }
  return out;
}

// Where a list item's text starts, past "- " or "12. "; 0 for any other line.
size_t item_body(std::string_view line) {
  size_t i = line.find_first_not_of(" \t");
  if (i == std::string_view::npos) return 0;
  if (line[i] == '-' || line[i] == '*' || line[i] == '+') {
    i++;
  } else {
    const size_t digits = i;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') i++;
    if (i == digits || i >= line.size() || (line[i] != '.' && line[i] != ')')) return 0;
    i++;
  }
  const size_t text = line.find_first_not_of(" \t", i);
  return text == std::string_view::npos || text == i ? 0 : text;
}

// Where the mark of a task's "[ ]" is; 0 when the line is not a task.
size_t mark_at(std::string_view line) {
  const size_t b = item_body(line);
  if (!b || b + 2 >= line.size() || line[b] != '[' || line[b + 2] != ']') return 0;
  if (line[b + 1] != ' ' && line[b + 1] != 'x' && line[b + 1] != 'X') return 0;
  if (b + 3 < line.size() && line[b + 3] != ' ' && line[b + 3] != '\t' && line[b + 3] != '\r') return 0;
  return b + 1;
}

bool fence(std::string_view line) {
  line = trim(line);
  return line.starts_with("```") || line.starts_with("~~~");
}

// A heading's level and text; 0 for any other line.
int heading(std::string_view line, std::string_view* text) {
  size_t n = 0;
  while (n < line.size() && line[n] == '#') n++;
  if (n == 0 || n > 6 || n >= line.size() || (line[n] != ' ' && line[n] != '\t')) return 0;
  *text = trim(line.substr(n));
  return int(n);
}

int indent_of(std::string_view line) {
  int n = 0;
  for (const char c : line) {
    if (c == ' ') n++;
    else if (c == '\t') n += 4;
    else break;
  }
  return n;
}

// Where the list item on line `at` ends: past what it goes on with, its
// text's other lines and the items nested in it.
size_t item_end(const std::vector<std::string_view>& lines, size_t at, int indent) {
  for (at++; at < lines.size(); at++) {
    const std::string_view l = lines[at];
    std::string_view title;
    if (trim(l).empty() || fence(l) || heading(l, &title)) break;
    if (item_body(l) && indent_of(l) <= indent) break;
  }
  return at;
}

std::string notes_dir(const std::string& home) { return home + "/notes"; }

bool is_dir(const std::string& path) {
  struct stat st{};
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Keeps a notes folder mico has just made out of git through the repository's
// own info/exclude, which is not committed and holds for all its work trees.
void keep_out_of_git(const std::string& home) {
  const std::string top = work_tree_top(home);
  if (top.empty()) return;
  const std::string dir = git_common_dir(top);
  if (dir.empty()) return;
  std::string rule = "/";
  for (const char c : home.size() > top.size() ? home.substr(top == "/" ? 1 : top.size() + 1) + "/" : std::string()) {
    if (c == '*' || c == '?' || c == '[' || c == '\\') rule.push_back('\\');
    rule.push_back(c);
  }
  rule += "notes/";
  const std::string file = dir + "/info/exclude";
  std::string text;
  if (fs::exists(file) && !read_all(file, text)) return;
  for (const std::string_view l : lines_of(text))
    if (trim(l) == rule) return;
  if (!text.empty() && text.back() != '\n') text += '\n';
  mkdir((dir + "/info").c_str(), 0755);
  write_all(file, text + rule + "\n");
}

// The notes folder, made when there is none. One already there is the user's,
// tracked by git or not.
std::string make_notes_dir(const std::string& home) {
  const std::string dir = notes_dir(home);
  if (is_dir(dir)) return {};
  if (mkdir(dir.c_str(), 0755) != 0) return "could not make " + dir + ": " + strerror(errno);
  keep_out_of_git(home);
  return {};
}

void list_notes(const std::string& dir, const std::string& rel, int depth, std::vector<File>& out) {
  std::vector<std::string> names;
  fs::list_dir(dir + "/" + rel, false, [&](const std::string& n) {
    if (n[0] != '.' && fs::has_suffix(n, ".md")) names.push_back(n);
  });
  std::sort(names.begin(), names.end());
  for (const std::string& n : names) {
    if (out.size() >= kMaxFiles) return;
    out.push_back({dir + "/" + rel + n, rel + n, fs::mtime(dir + "/" + rel + n)});
  }
  if (depth <= 1) return;
  names.clear();
  fs::list_dir(dir + "/" + rel, true, [&](const std::string& n) { if (n[0] != '.') names.push_back(n); });
  std::sort(names.begin(), names.end());
  for (const std::string& n : names) list_notes(dir, rel + n + "/", depth - 1, out);
}

// The markdown files a guide names, by a path inside the folder.
void named_files(std::string_view text, std::vector<std::string>& out) {
  const auto part = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
           c == '.' || c == '/';
  };
  for (size_t at = 0; at < text.size();) {
    if (!part(text[at])) { at++; continue; }
    size_t end = at;
    while (end < text.size() && part(text[end])) end++;
    std::string_view w = text.substr(at, end - at);
    at = end;
    while (w.ends_with('.')) w.remove_suffix(1);
    while (w.starts_with("./")) w.remove_prefix(2);
    if (!w.ends_with(".md") || w.starts_with('/') || w.find("..") != std::string_view::npos) continue;
    if (std::find(out.begin(), out.end(), w) == out.end()) out.emplace_back(w);
  }
}

}  // namespace

std::string home_of(const std::string& dir) {
  const std::string top = work_tree_top(dir);
  if (top.empty()) return dir;
  const std::string main = main_work_tree(top);
  if (main == top) return dir;
  const std::string same = main + dir.substr(top.size());
  return is_dir(same) ? same : main;
}

std::string todo_path(const std::string& home) { return notes_dir(home) + "/TODO.md"; }

std::vector<Task> parse_tasks(std::string_view md) {
  std::vector<Task> out;
  std::string section;
  bool code = false;
  int n = -1;
  for (const std::string_view line : lines_of(md)) {
    n++;
    if (fence(line)) { code = !code; continue; }
    if (code) continue;
    std::string_view title;
    if (const int level = heading(line, &title)) {
      // The file's title is no section of it.
      section = level == 1 ? std::string() : std::string(title);
      continue;
    }
    const size_t m = mark_at(line);
    if (!m) continue;
    Task t;
    t.line = n;
    t.raw = std::string(line);
    t.text = std::string(trim(line.substr(m + 2)));
    t.section = section;
    t.indent = indent_of(line);
    t.done = line[m] != ' ';
    out.push_back(std::move(t));
  }
  return out;
}

int Folder::open() const {
  return int(std::count_if(tasks.begin(), tasks.end(), [](const Task& t) { return !t.done; }));
}

Folder read(const std::string& dir, bool files) {
  Folder f;
  f.home = home_of(dir);
  std::string text;
  if (read_all(todo_path(f.home), text)) {
    f.has_todo = true;
    f.tasks = parse_tasks(text);
  }
  if (!files) return f;
  list_notes(notes_dir(f.home), "", 3, f.notes);
  std::erase_if(f.notes, [](const File& n) { return n.name == "TODO.md"; });
  std::vector<std::string> names;
  for (const char* guide : {"AGENTS.md", "CLAUDE.md"}) {
    const std::string path = f.home + "/" + guide;
    if (!read_all(path, text)) continue;
    f.guides.push_back({path, guide, fs::mtime(path)});
    if (text.find("notes/TODO.md") != std::string::npos) f.told = true;
    named_files(text, names);
  }
  for (const std::string& n : names) {
    if (f.guides.size() >= 30) break;
    const std::string path = f.home + "/" + n;
    if (n == "AGENTS.md" || n == "CLAUDE.md" || n.starts_with("notes/") || !fs::exists(path)) continue;
    f.guides.push_back({path, n, fs::mtime(path)});
  }
  return f;
}

std::string set_done(const std::string& path, const Task& t, bool done) {
  std::string text;
  if (!read_all(path, text)) return "could not read " + path;
  const std::vector<std::string_view> lines = lines_of(text);
  if (size_t(t.line) >= lines.size() || lines[size_t(t.line)] != t.raw)
    return "the list changed under you; look again";
  const size_t m = mark_at(t.raw);
  if (!m) return "not a task";
  text[size_t(lines[size_t(t.line)].data() - text.data()) + m] = done ? 'x' : ' ';
  return write_all(path, text);
}

std::string add_task(const std::string& home, std::string_view what, const std::optional<std::string>& section) {
  const std::string todo = one_line(what);
  if (todo.empty()) return "nothing to add";
  if (std::string e = make_notes_dir(home); !e.empty()) return e;
  const std::string path = todo_path(home);
  if (!fs::exists(path)) return write_all(path, "# Todo\n\n- [ ] " + todo + "\n");
  std::string text;
  if (!read_all(path, text)) return "could not read " + path;

  const std::vector<Task> tasks = parse_tasks(text);
  const std::string in = section ? *section : tasks.empty() ? std::string() : tasks.front().section;
  // The last task there, and the one whose bullet and indent to go by: the
  // last of those furthest left.
  const Task *last = nullptr, *like = nullptr;
  for (const Task& t : tasks) {
    if (t.section != in) continue;
    last = &t;
    if (!like || t.indent <= like->indent) like = &t;
  }
  if (!last) {
    if (!text.empty() && text.back() != '\n') text += '\n';
    if (!text.empty() && !text.ends_with("\n\n")) text += '\n';
    return write_all(path, text + "- [ ] " + todo + "\n");
  }
  const std::vector<std::string_view> lines = lines_of(text);
  const size_t at = item_end(lines, size_t(last->line), last->indent);
  const size_t lead = like->raw.find_first_not_of(" \t");
  const char bullet = like->raw[lead] == '*' || like->raw[lead] == '+' ? like->raw[lead] : '-';
  const std::string added = like->raw.substr(0, lead) + bullet + " [ ] " + todo +
                            (like->raw.ends_with('\r') ? "\r\n" : "\n");
  if (at < lines.size()) {
    text.insert(size_t(lines[at].data() - text.data()), added);
  } else {
    if (text.back() != '\n') text += '\n';
    text += added;
  }
  return write_all(path, text);
}

std::string append(const std::string& path, std::string_view what) {
  while (!what.empty() && std::strchr(" \t\r\n", what.back())) what.remove_suffix(1);
  if (what.empty()) return "nothing to save";
  std::string text;
  if (!read_all(path, text)) return "could not read " + path;
  if (!text.empty() && text.back() != '\n') text += '\n';
  if (!text.empty() && !text.ends_with("\n\n")) text += '\n';
  return write_all(path, text + std::string(what) + "\n");
}

std::string task_message(const std::string& path, const Task& t) {
  std::string text, out = t.text;
  if (!read_all(path, text)) return out;
  const std::vector<std::string_view> lines = lines_of(text);
  if (size_t(t.line) >= lines.size() || lines[size_t(t.line)] != t.raw) return out;
  const size_t end = item_end(lines, size_t(t.line), t.indent);
  // The least indented of them goes to the edge.
  int left = INT_MAX;
  for (size_t i = size_t(t.line) + 1; i < end; i++) left = std::min(left, indent_of(lines[i]));
  for (size_t i = size_t(t.line) + 1; i < end; i++) {
    const std::string_view body = trim(lines[i]);
    out += "\n" + std::string(size_t(indent_of(lines[i]) - left), ' ') + std::string(body);
  }
  return out;
}

std::string new_note(const std::string& home, std::string_view title, std::string* path) {
  const std::string name = one_line(title);
  std::string file;
  for (const char c : name) {
    const bool bad = c == ' ' || std::strchr("/\\:*?\"<>|", c);
    if (!bad) file.push_back(c);
    else if (!file.empty() && file.back() != '-') file.push_back('-');
  }
  while (file.starts_with('.')) file.erase(0, 1);
  if (!file.ends_with(".md")) {
    while (file.ends_with('-') || file.ends_with('.')) file.pop_back();
    if (!file.empty()) file += ".md";
  }
  if (file.empty() || file == ".md") return "a note needs a name";
  if (std::string e = make_notes_dir(home); !e.empty()) return e;
  *path = notes_dir(home) + "/" + file;
  if (fs::exists(*path)) return {};
  return write_all(*path, "# " + (name.ends_with(".md") ? name.substr(0, name.size() - 3) : name) + "\n\n");
}

std::string agents_line(const std::string& home) {
  std::string line = "Open work is listed in `notes/TODO.md`, and notes are kept in `notes/`.";
  if (!work_tree_top(home).empty())
    line += " Git may not track them: from a linked work tree, read them in this same folder of the main "
            "checkout (the first path `git worktree list` prints).";
  return line;
}

std::string tell_agents(const std::string& home) {
  const std::string path = home + "/AGENTS.md";
  std::string text;
  if (!fs::exists(path)) return write_all(path, "# Agent guide\n\n" + agents_line(home) + "\n");
  if (!read_all(path, text)) return "could not read " + path;
  if (text.find("notes/TODO.md") != std::string::npos) return {};
  if (!text.empty() && text.back() != '\n') text += '\n';
  if (!text.empty() && !text.ends_with("\n\n")) text += '\n';
  return write_all(path, text + agents_line(home) + "\n");
}

std::vector<std::string> mentions(const std::string& cwd) {
  std::vector<std::string> out;
  const std::string top = work_tree_top(cwd);
  if (top.empty()) return out;  // outside git nothing hides them
  const std::string stop = main_work_tree(top);
  std::string home = home_of(cwd);
  while (!is_dir(notes_dir(home)) && home.size() > stop.size()) home = home.substr(0, home.rfind('/'));
  std::vector<File> files;
  list_notes(notes_dir(home), "", 3, files);
  for (const File& f : files)
    out.push_back(f.path.starts_with(cwd + "/") ? f.path.substr(cwd.size() + 1) : f.path);
  return out;
}

}  // namespace mico::notes
