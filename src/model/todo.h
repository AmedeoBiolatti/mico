#pragma once
#include <string>
#include <string_view>
#include <vector>

// The task list an agent keeps while it works — omp's todo, Claude's
// TodoWrite, codex's update_plan — as its transcript last gave it. Each
// writes the whole list whenever it changes, so the newest one read is where
// the work stands, and two in a row say what just changed.
namespace mico {

struct TodoTask {
  std::string text;
  char status = ' ';  // ' ' pending, '>' in progress, 'x' done, '-' dropped
  bool closed() const { return status == 'x' || status == '-'; }
  bool operator==(const TodoTask&) const = default;
};

// omp groups its tasks into named phases; a list without any is one phase
// with no name.
struct TodoPhase {
  std::string name;
  std::vector<TodoTask> tasks;
  int closed() const {
    int n = 0;
    for (const TodoTask& t : tasks) n += t.closed();
    return n;
  }
  bool operator==(const TodoPhase&) const = default;
};

struct TodoList {
  std::vector<TodoPhase> phases;

  bool empty() const { return total() == 0; }
  int total() const {
    int n = 0;
    for (const TodoPhase& p : phases) n += int(p.tasks.size());
    return n;
  }
  int closed() const {
    int n = 0;
    for (const TodoPhase& p : phases) n += p.closed();
    return n;
  }
  // True while a task is still to do or being done.
  bool open() const { return closed() < total(); }
  // The phase work is in: the first with a task not closed; the last when
  // every one is. -1 for an empty list.
  int active_phase() const {
    for (size_t i = 0; i < phases.size(); i++)
      if (phases[i].closed() < int(phases[i].tasks.size())) return int(i);
    return int(phases.size()) - 1;
  }
  void clear() { phases.clear(); }
  bool operator==(const TodoList&) const = default;
};

// A task's status from the word an agent uses for it.
inline char todo_status(std::string_view word) {
  if (word == "completed" || word == "done") return 'x';
  if (word == "in_progress" || word == "active") return '>';
  if (word == "abandoned" || word == "dropped" || word == "cancelled") return '-';
  return ' ';
}

// The list as text, a line each: "# phase", then its tasks as "[ ] to do",
// "[>] being done", "[x] done", "[-] dropped". What a Todo event carries, and
// what the state protocol hands a client. A task's own line breaks are spaces.
inline std::string todo_text(const TodoList& list) {
  std::string out;
  const auto put = [&](std::string_view s) {
    for (const char c : s) out.push_back(c == '\n' || c == '\r' ? ' ' : c);
    out.push_back('\n');
  };
  for (const TodoPhase& p : list.phases) {
    if (p.tasks.empty()) continue;
    if (!p.name.empty()) {
      out += "# ";
      put(p.name);
    }
    for (const TodoTask& t : p.tasks) {
      out += '[';
      out += t.status;
      out += "] ";
      put(t.text);
    }
  }
  if (!out.empty()) out.pop_back();
  return out;
}

// Reads todo_text() back. False when `text` holds no task.
inline bool todo_parse(std::string_view text, TodoList& out) {
  out.clear();
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    const std::string_view line = text.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.starts_with("# ")) {
      out.phases.push_back(TodoPhase{std::string(line.substr(2)), {}});
    } else if (line.size() >= 4 && line[0] == '[' && line[2] == ']' && line[3] == ' ' &&
               (line[1] == ' ' || line[1] == '>' || line[1] == 'x' || line[1] == '-')) {
      if (out.phases.empty()) out.phases.emplace_back();
      out.phases.back().tasks.push_back(TodoTask{std::string(line.substr(4)), line[1]});
    }
  }
  std::erase_if(out.phases, [](const TodoPhase& p) { return p.tasks.empty(); });
  return !out.empty();
}

// What changed from `before` to `after`, when they are the same tasks in the
// same order and only their statuses moved: each such task of `after`, as
// {phase, task}. False when the list itself changed — tasks added, removed
// or reworded — or nothing did.
inline bool todo_changes(const TodoList& before, const TodoList& after,
                         std::vector<std::pair<int, int>>& out) {
  out.clear();
  if (before.phases.size() != after.phases.size()) return false;
  for (size_t p = 0; p < after.phases.size(); p++) {
    const TodoPhase &a = before.phases[p], &b = after.phases[p];
    if (a.name != b.name || a.tasks.size() != b.tasks.size()) return false;
    for (size_t t = 0; t < b.tasks.size(); t++) {
      if (a.tasks[t].text != b.tasks[t].text) return false;
      if (a.tasks[t].status != b.tasks[t].status) out.emplace_back(int(p), int(t));
    }
  }
  return !out.empty();
}

}  // namespace mico
