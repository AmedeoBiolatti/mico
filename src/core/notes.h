#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// A folder's notes: plain markdown files in the folder itself, for the person
// and the agents working in it.
//
//   notes/TODO.md   what is left to do, as "- [ ]" lines under "##" headings
//   notes/*.md      notes, a file each
//   AGENTS.md       the guide agents read by themselves, and the files it names
//
// Nothing in them is mico's own: any editor writes them and any agent reads
// them. mico keeps no copy, and changes only the line it is asked to.
namespace mico::notes {

// The folder that keeps the notes of `dir`: `dir` itself or, inside a linked
// work tree, the same folder of the repository's main one. A copy in every
// work tree would be as many lists, each out of date in its own way.
std::string home_of(const std::string& dir);
std::string todo_path(const std::string& home);

// A task of a TODO.md.
struct Task {
  int line = 0;         // from 0
  std::string raw;      // the whole line as read, to know it again before changing it
  std::string text;     // what is to be done
  std::string section;  // the heading it is under ("" before the first, or under the title)
  int indent = 0;       // columns before its bullet
  bool done = false;
};
// The "- [ ]" lines of a markdown file, those in code blocks aside.
std::vector<Task> parse_tasks(std::string_view md);

struct File {
  std::string path;
  std::string name;  // from the notes folder, or from the folder for a guide
  int64_t mtime = 0;
};

// What a folder has, read from disk.
struct Folder {
  std::string home;
  bool has_todo = false;
  std::vector<Task> tasks;
  std::vector<File> notes;   // by name, TODO.md aside
  std::vector<File> guides;  // AGENTS.md, CLAUDE.md, then the markdown files they name
  bool told = false;         // a guide says where the todos are
  int open() const;          // tasks not done
};
// `files` false reads the tasks alone.
Folder read(const std::string& dir, bool files = true);

// Each of these reads the file again, changes what it says and nothing else,
// and returns why it could not, "" when it did.

// Ticks a task, or unticks it. Refused when its line is not the one read.
std::string set_done(const std::string& path, const Task& t, bool done);
// Adds a task after the last one of `section`, or of the list's first section
// when none is given. The first makes notes/TODO.md.
std::string add_task(const std::string& home, std::string_view text,
                     const std::optional<std::string>& section = std::nullopt);
// Puts `text` at the end of a note, set apart from what is there.
std::string append(const std::string& path, std::string_view text);
// Makes a note titled `title` and gives its path; one of that name already
// there is left as it is.
std::string new_note(const std::string& home, std::string_view title, std::string* path);
// Adds the line that says where the todos and notes are to AGENTS.md, making
// the file when there is none.
std::string tell_agents(const std::string& home);
std::string agents_line(const std::string& home);

// A task as a message to an agent: its words, then the lines under it (what it
// goes on with, the tasks nested in it), without the indent they had.
std::string task_message(const std::string& path, const Task& t);

// The notes an "@" typed in `cwd` can name although git ignores them: those of
// the nearest folder that has some, relative to `cwd` when they are inside it
// and absolute when not (a linked work tree's are in the main one).
std::vector<std::string> mentions(const std::string& cwd);

}  // namespace mico::notes
