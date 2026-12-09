#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <unordered_map>

#include "adapters/cmdline.h"
#include "adapters/gemini/gemini.h"
#include "adapters/listing.h"
#include "base/fs.h"
#include "base/text.h"
#include "base/uuid.h"

// gemini's sessions on disk: listing them, starting and continuing one, and
// finding a running one's transcript.
namespace mico {

std::string gemini_dir() {
  const char* home = getenv("GEMINI_CLI_HOME");
  return (home && *home ? std::string(home) : fs::home()) + "/.gemini";
}

namespace {

std::string unescape(std::string_view body) {
  std::string s;
  js::unescape_append(body, s);
  return s;
}

std::string real_path(const std::string& p) {
  char buf[PATH_MAX];
  return realpath(p.c_str(), buf) ? std::string(buf) : p;
}

// A project gemini keeps sessions for: its folder under tmp/ and the folder
// it is for.
struct Project {
  std::string dir, root;
};

// Each project, its root from the .project_root it keeps, else from the
// registry (projects.json: {"projects": {"<root>": "<name>"}}). Folders older
// releases named by a hash of the root have neither: their root is unknown.
void for_each_project(const std::function<void(const Project&)>& fn) {
  const std::string base = gemini_dir();
  std::unordered_map<std::string, std::string> registry;  // name -> root
  std::string buf;
  const std::string_view json = fs::read_prefix(base + "/projects.json", 1u << 20, buf);
  js::scan_object(json, [&](std::string_view k, const js::Value& v) {
    if (k != "projects" || !v.is_object()) return true;
    js::scan_object(v.raw, [&](std::string_view root, const js::Value& name) {
      registry[unescape(name.body())] = unescape(root);
      return true;
    });
    return false;
  });
  const std::string tmp = base + "/tmp";
  fs::list_dir(tmp, true, [&](const std::string& name) {
    Project p{tmp + "/" + name, {}};
    std::string rb;
    std::string_view root = fs::read_prefix(p.dir + "/.project_root", 4096, rb);
    while (!root.empty() && (root.back() == '\n' || root.back() == '\r')) root.remove_suffix(1);
    p.root = std::string(root);
    if (p.root.empty())
      if (auto it = registry.find(name); it != registry.end()) p.root = it->second;
    if (fs::exists(p.dir + "/chats")) fn(p);
  });
}

// Each session's transcript in a project: chats/session-*.jsonl. Subagents'
// runs are a folder further down; transcripts of the releases that wrote one
// JSON document (.json) are read once gemini resumes them, which rewrites
// them as .jsonl.
void for_each_session_in(const Project& p, const std::function<void(const std::string&)>& fn) {
  const std::string chats = p.dir + "/chats";
  fs::list_dir(chats, false, [&](const std::string& name) {
    if (name.starts_with("session-") && fs::has_suffix(name, ".jsonl")) fn(chats + "/" + name);
  });
}

// The projects whose root is `cwd`, as gemini sees it: it runs in the folder
// with its links resolved.
void for_each_project_of(const std::string& cwd, const std::function<void(const Project&)>& fn) {
  const std::string real = real_path(cwd);
  for_each_project([&](const Project& p) {
    if (!p.root.empty() && (p.root == cwd || p.root == real)) fn(p);
  });
}

// The session's id as its first line states it, and whether it is a
// subagent's run.
struct Head {
  std::string id;
  bool subagent = false;
};
bool read_head(const std::string& path, Head& h) {
  thread_local std::string buf;
  const std::string_view first = fs::read_first_line(path, buf);
  js::scan_object(first, [&](std::string_view k, const js::Value& v) {
    if (k == "sessionId") h.id = unescape(v.body());
    else if (k == "kind") h.subagent = v.body() == "subagent";
    return true;
  });
  return !h.id.empty();
}

// A user turn's text, for a title: what was typed when gemini kept that apart
// from what it sent. Empty for a tool's response.
std::string prompt_text(const GeminiMessage& m) {
  std::string text;
  bool tool_response = false;
  const auto read = [&](const js::Value& content) {
    text.clear();
    if (content.is_string()) {
      js::unescape_append(content.body(), text);
      return;
    }
    js::scan_array(content.raw, [&](const js::Value& part) {
      js::scan_object(part.raw, [&](std::string_view k, const js::Value& v) {
        if (k == "text" && v.is_string()) js::unescape_append(v.body(), text);
        else if (k == "functionResponse") tool_response = true;
        return true;
      });
      return true;
    });
  };
  read(m.content);
  if (tool_response) return {};
  if (m.display.type != js::Type::Null) {
    const std::string sent = text;
    read(m.display);
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) text = sent;
  }
  return text;
}

// What gemini leaves out of a session's title: commands and context it added.
bool titled_by(std::string_view t) {
  const size_t a = t.find_first_not_of(" \t\r\n");
  if (a == std::string_view::npos) return false;
  t.remove_prefix(a);
  return !(t.starts_with("/") || t.starts_with("?") || t.starts_with("<session_context>") ||
           t.starts_with("<hook_context>") || is_noise_prompt(t));
}

// Reads a session's head into `s`: its id and its first real prompt. The
// summary gemini writes for a session it has done with, near the end of the
// file, is the better title.
void read_ref(SessionRef& s, std::string& buf) {
  s.mtime = fs::mtime(s.path, &s.bytes);
  std::string first;
  fs::for_each_line(fs::read_prefix(s.path, 128u << 10, buf), [&](std::string_view line) {
    if (s.id.empty() && line.starts_with("{\"sessionId\"")) {
      js::scan_object(line, [&](std::string_view k, const js::Value& v) {
        if (k == "sessionId") s.id = unescape(v.body());
        return true;
      });
      return true;
    }
    GeminiMessage m;
    if (!read_gemini_message(line, m) || m.type != "user") return true;
    std::string t = prompt_text(m);
    if (!titled_by(t)) return true;
    first = std::move(t);
    return false;
  });
  // The newest summary: in the file's last few kilobytes, where gemini sets it.
  constexpr size_t kTail = 16u << 10;
  if (s.bytes > 0) {
    std::string tail;
    const size_t from = s.bytes > kTail ? size_t(s.bytes - kTail) : 0;
    FILE* f = fopen(s.path.c_str(), "rb");
    if (f) {
      tail.resize(size_t(s.bytes) - from);
      if (fseek(f, long(from), SEEK_SET) == 0) tail.resize(fread(tail.data(), 1, tail.size(), f));
      else tail.clear();
      fclose(f);
    }
    for (size_t at = tail.rfind("{\"$set\":{\"summary\":"); at != std::string::npos;) {
      const size_t end = tail.find('\n', at);
      js::scan_object(std::string_view(tail).substr(at, end == std::string::npos ? std::string::npos : end - at),
                      [&](std::string_view, const js::Value& set) {
                        js::scan_object(set.raw, [&](std::string_view k, const js::Value& v) {
                          if (k == "summary" && v.is_string()) s.title = unescape(v.body());
                          return true;
                        });
                        return false;
                      });
      break;
    }
  }
  if (s.title.empty()) s.title = text::oneline(first, 200);
  if (s.id.empty()) {
    // "session-<time>-<first 8 of the id>.jsonl": only part of the id.
    const std::string name = s.path.substr(s.path.rfind('/') + 1);
    s.id = name.substr(0, name.size() - 6);
  }
}

// The transcript of session `id`, wherever its project is; empty when there is
// none. Its name ends in the id's first eight characters.
std::string transcript_of(std::string_view id, const std::function<bool(const std::string&)>& skip = {}) {
  const std::string tail = "-" + std::string(id.substr(0, 8)) + ".jsonl";
  // The first of them: a resumed session goes on in the file it began in,
  // while gemini, starting up, may write another for it for a moment. The
  // names start with when each was made.
  std::string found;
  for_each_project([&](const Project& p) {
    for_each_session_in(p, [&](const std::string& path) {
      if (!fs::has_suffix(path, tail) || (skip && skip(path))) return;
      const auto name = [](const std::string& f) { return std::string_view(f).substr(f.rfind('/') + 1); };
      if (!found.empty() && name(path) >= name(found)) return;
      Head h;
      if (read_head(path, h) && h.id == id && !h.subagent) found = path;
    });
  });
  return found;
}

// Flags that say which session to load: gemini takes only one of them, and
// --session-id with either of the others is refused.
bool names_session(const std::vector<std::string>& argv) {
  return cmdline::has_flag(argv, "--resume") || cmdline::has_flag(argv, "-r") ||
         cmdline::has_flag(argv, "--session-file") || cmdline::has_flag(argv, "--session-id");
}

}  // namespace

void GeminiAdapter::list_sessions(const std::function<void(SessionRef&&)>& add) const {
  std::string buf;
  for_each_project([&](const Project& p) {
    for_each_session_in(p, [&](const std::string& path) {
      SessionRef s;
      s.agent = id();
      s.path = path;
      s.cwd = p.root.empty() ? "(unknown)" : p.root;
      read_ref(s, buf);
      add(std::move(s));
    });
  });
}

void GeminiAdapter::prepare(Launch& l, const LaunchExtras& x) const {
  // gemini takes the id it is to use, which makes finding its transcript
  // exact. mico's hints, tools and hook come with its extension (extension.cpp).
  if (l.argv.empty()) {
    if (l.session_id.empty()) l.session_id = make_uuid_v4();
    l.argv = {"gemini", "--session-id", l.session_id};
  } else {
    if (cmdline::program(l.argv) != "gemini") return;
    if (l.session_id.empty() && !names_session(l.argv)) cmdline::adopt_session_id(l.argv, l.session_id);
  }
  add_gemini_extension(l, x);
}

bool GeminiAdapter::continue_session(Launch& l, std::string_view id, bool fork, std::string* note) const {
  if (fork) {
    // gemini imports a session's file as a new session (--session-file),
    // under an id of its own: found after the fact, by the note it opens with.
    const std::string path = transcript_of(id);
    if (!path.empty()) {
      l.session_id.clear();
      l.argv = {"gemini", "--session-file", path};
      return true;
    }
    if (note) *note = "gemini cannot find the session's file to copy — resuming instead";
  }
  l.forked = false;
  l.session_id = id;
  l.argv = {"gemini", "--resume", std::string(id)};
  return true;
}

void GeminiAdapter::snapshot_transcripts(const std::vector<std::string>&, const std::string& cwd,
                                         std::vector<std::string>& out) const {
  for_each_project_of(cwd, [&](const Project& p) { for_each_session_in(p, [&](const std::string& s) { out.push_back(s); }); });
}

// A known id is found by name and head. A fork's id is gemini's own: its
// transcript is the new one in this folder's project that opens with
// "Imported session from <the original's transcript>".
bool GeminiAdapter::find_transcript(const TranscriptQuery& q, FoundTranscript& out) const {
  // What gemini's own hook said it is on, when it said: exact.
  std::string hooked, hooked_id;
  if (q.pid > 0 && gemini_hooked_session(q.pid, q.started_at, hooked, hooked_id) &&
      (q.session_id.empty() || hooked_id == q.session_id) && !q.claimed(hooked) && access(hooked.c_str(), R_OK) == 0) {
    out.path = std::move(hooked);
    out.session_id = std::move(hooked_id);
    return true;
  }
  if (!q.session_id.empty()) {
    const std::string path = transcript_of(q.session_id, [&](const std::string& p) { return q.claimed(p); });
    if (path.empty()) return false;
    out.path = path;
    out.session_id = q.session_id;
    return true;
  }
  const std::string origin = q.forked && !q.origin.empty() ? transcript_of(q.origin) : std::string();
  std::string best;
  int64_t best_mtime = 0;
  Head best_head;
  for_each_project_of(q.cwd, [&](const Project& p) {
    for_each_session_in(p, [&](const std::string& path) {
      if (q.existed(path) || q.claimed(path)) return;
      struct stat st{};
      if (stat(path.c_str(), &st) != 0 || int64_t(st.st_mtime) + 5 < q.started_at) return;
      if (int64_t(st.st_mtime) < best_mtime) return;
      Head h;
      if (!read_head(path, h) || h.subagent) return;
      if (!origin.empty()) {
        std::string buf;
        if (!text::contains(fs::read_prefix(path, 64u << 10, buf), "Imported session from " + origin)) return;
      }
      best = path;
      best_head = std::move(h);
      best_mtime = int64_t(st.st_mtime);
    });
  });
  if (best.empty()) return false;
  out.path = std::move(best);
  out.session_id = std::move(best_head.id);
  return true;
}

namespace {

// True when a gemini runs in `cwd` outside the process session `leader`
// leads: one started elsewhere, by mico or not. gemini holds no transcript
// open between writes, so who wrote a new one cannot be read off its file.
bool other_gemini_in(const std::string& cwd, pid_t leader) {
  const std::string real = real_path(cwd);
  bool found = false;
  fs::list_dir("/proc", true, [&](const std::string& name) {
    if (found || name.empty() || name.find_first_not_of("0123456789") != std::string::npos) return;
    const pid_t pid = pid_t(std::strtol(name.c_str(), nullptr, 10));
    if (getsid(pid) == leader) return;
    char target[PATH_MAX];
    const ssize_t n = readlink(("/proc/" + name + "/cwd").c_str(), target, sizeof target - 1);
    if (n <= 0 || std::string_view(target, size_t(n)) != real) return;
    std::string buf;
    std::string_view cmd = fs::read_prefix("/proc/" + name + "/cmdline", 4096, buf);
    // node /…/bin/gemini, or /…/@google/gemini-cli/bundle/gemini.js
    for (size_t at = 0; at < cmd.size();) {
      size_t end = cmd.find('\0', at);
      if (end == std::string_view::npos) end = cmd.size();
      const std::string_view arg = cmd.substr(at, end - at);
      const std::string_view base = arg.substr(arg.rfind('/') + 1);
      if (base == "gemini" || base == "gemini.js") found = true;
      at = end + 1;
    }
  });
  return found;
}

}  // namespace

// /clear starts a new session in the same process: a new transcript in the
// same project. Taken only while no other gemini runs in the folder, whose
// new session it could as well be.
bool GeminiAdapter::find_replacement_transcript(const TranscriptQuery& q, FoundTranscript& out) const {
  // The hook names the session gemini moved to: another, or still this one.
  std::string hooked, hooked_id;
  if (q.pid > 0 && gemini_hooked_session(q.pid, q.started_at, hooked, hooked_id)) {
    if (hooked_id == q.session_id || q.claimed(hooked) || access(hooked.c_str(), R_OK) != 0) return false;
    out.path = std::move(hooked);
    out.session_id = std::move(hooked_id);
    return true;
  }
  TranscriptQuery next = q;
  next.session_id.clear();
  next.origin.clear();
  next.forked = false;
  FoundTranscript found;
  if (!find_transcript(next, found) || q.pid <= 0 || other_gemini_in(q.cwd, q.pid)) return false;
  // The same session in another file is not another session: /clear and
  // /resume change the id.
  if (!q.session_id.empty() && found.session_id == q.session_id) return false;
  out = std::move(found);
  return true;
}

}  // namespace mico
