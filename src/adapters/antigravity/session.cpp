#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <unordered_map>

#include "adapters/antigravity/antigravity.h"
#include "adapters/cmdline.h"
#include "adapters/hooked.h"
#include "base/fs.h"
#include "base/path.h"
#include "base/text.h"

// agy's conversations on disk: listing them, starting and continuing one, and
// finding a running one's transcript.
namespace mico {

std::string agy_dir() { return fs::home() + "/.gemini/antigravity-cli"; }

namespace {

constexpr std::string_view kLogs = "/.system_generated/logs/transcript_full.jsonl";

std::string unescape(std::string_view body) {
  std::string s;
  js::unescape_append(body, s);
  return s;
}

// The start of a file, at most `cap` bytes: read_prefix sized to the file,
// which would otherwise fill a buffer of `cap` first, file or not.
std::string_view read_up_to(const std::string& path, size_t cap, std::string& buf) {
  struct stat st{};
  if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) return {};
  return fs::read_prefix(path, std::min(cap, size_t(st.st_size)), buf);
}

std::string real_path(const std::string& p) {
  char buf[PATH_MAX];
  return realpath(p.c_str(), buf) ? std::string(buf) : p;
}

// Each conversation's transcript, and its id: brain/<id>/…/transcript_full.jsonl.
void for_each_transcript(const std::function<void(const std::string& id, const std::string& path)>& fn) {
  const std::string brain = agy_dir() + "/brain";
  fs::list_dir(brain, true, [&](const std::string& id) {
    const std::string path = brain + "/" + id + std::string(kLogs);
    if (fs::exists(path)) fn(id, path);
  });
}

// What history.jsonl, the prompts typed, says of each conversation: its folder
// and the first prompt.
struct Typed {
  std::string cwd, first;
};
std::unordered_map<std::string, Typed> read_history() {
  std::unordered_map<std::string, Typed> out;
  std::string buf;
  fs::for_each_line(read_up_to(agy_dir() + "/history.jsonl", 8u << 20, buf), [&](std::string_view line) {
    std::string id, cwd, display;
    js::scan_object(line, [&](std::string_view k, const js::Value& v) {
      if (!v.is_string()) return true;
      if (k == "conversationId") id = unescape(v.body());
      else if (k == "workspace") cwd = unescape(v.body());
      else if (k == "display") display = unescape(v.body());
      return true;
    });
    if (id.empty() || cwd.empty()) return true;
    Typed& t = out[id];
    t.cwd = std::move(cwd);
    if (t.first.empty()) t.first = std::move(display);
    return true;
  });
  return out;
}

// A file:// URI's path, its %XX escapes undone.
std::string uri_path(std::string_view uri) {
  std::string out;
  uri.remove_prefix(7);
  for (size_t i = 0; i < uri.size(); i++) {
    const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    if (uri[i] == '%' && i + 2 < uri.size() && hex(uri[i + 1]) >= 0 && hex(uri[i + 2]) >= 0) {
      out.push_back(char(hex(uri[i + 1]) * 16 + hex(uri[i + 2])));
      i += 2;
    } else {
      out.push_back(uri[i]);
    }
  }
  return out;
}

// The folder of a conversation history.jsonl does not have (one started with
// -p): from the summaries agy caches, "WorkspaceURIs": ["file:///…"], the
// first that is not the folder mico added (workspace.cpp).
std::unordered_map<std::string, std::string> read_cached_folders() {
  std::unordered_map<std::string, std::string> out;
  const std::string ours = state_dir() + "/agy/";
  std::string buf;
  const std::string_view json = read_up_to(agy_dir() + "/cache/conversation_metadata.json", 8u << 20, buf);
  js::scan_object(json, [&](std::string_view k, const js::Value& convs) {
    if (k != "conversations" || !convs.is_object()) return true;
    js::scan_object(convs.raw, [&](std::string_view id, const js::Value& c) {
      js::scan_object(c.raw, [&](std::string_view ck, const js::Value& summary) {
        if (ck != "summary" || !summary.is_object()) return true;
        js::scan_object(summary.raw, [&](std::string_view sk, const js::Value& uris) {
          if (sk != "WorkspaceURIs" || !uris.is_array()) return true;
          js::scan_array(uris.raw, [&](const js::Value& u) {
            std::string uri = u.is_string() ? unescape(u.body()) : std::string();
            if (!uri.starts_with("file://")) return true;
            std::string path = uri_path(uri);
            if (path.starts_with(ours)) return true;
            out[unescape(id)] = std::move(path);
            return false;
          });
          return false;
        });
        return false;
      });
      return true;
    });
    return false;
  });
  return out;
}

// The title agy gave a conversation: annotations/<id>.pbtxt, `title:"…"`.
std::string annotated_title(const std::string& id) {
  std::string buf;
  const std::string_view s = read_up_to(agy_dir() + "/annotations/" + id + ".pbtxt", 64u << 10, buf);
  const size_t at = s.find("title:\"");
  if (at == std::string_view::npos) return {};
  std::string out;
  for (size_t i = at + 7; i < s.size() && s[i] != '"'; i++) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      const char c = s[++i];
      out += c == 'n' ? ' ' : c == 't' ? ' ' : c;
      continue;
    }
    out += s[i];
  }
  return out;
}

// The first prompt in a transcript, for a title when agy has given none.
std::string first_prompt(const std::string& path) {
  std::string buf, out;
  fs::for_each_line(read_up_to(path, 256u << 10, buf), [&](std::string_view line) {
    AgyStep s;
    if (!read_agy_step(line, s) || s.type != "USER_INPUT") return true;
    out = agy_user_request(unescape(s.content.body()));
    return out.empty();
  });
  return text::oneline(out, 200);
}

// The conversation the newest prompt typed in `cwd` went to, and when (unix
// ms): the last lines of history.jsonl. Slash commands are left out: one
// that moves to another conversation is written as the one it left.
bool last_typed_in(const std::string& cwd, std::string& id, int64_t& at_ms) {
  const std::string path = agy_dir() + "/history.jsonl", real = real_path(cwd);
  struct stat st{};
  if (stat(path.c_str(), &st) != 0) return false;
  constexpr off_t kTail = 64 << 10;
  const off_t from = st.st_size > kTail ? st.st_size - kTail : 0;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  std::string buf(size_t(st.st_size - from), '\0');
  const bool ok = fseeko(f, from, SEEK_SET) == 0 && fread(buf.data(), 1, buf.size(), f) == buf.size();
  fclose(f);
  if (!ok) return false;
  std::string_view s(buf);
  // A tail that starts mid-line starts at the next line.
  if (from > 0) s.remove_prefix(std::min(s.size(), s.find('\n') + 1));
  bool found = false;
  fs::for_each_line(s, [&](std::string_view line) {
    std::string conv, workspace;
    int64_t ts = 0;
    bool command = false;
    js::scan_object(line, [&](std::string_view k, const js::Value& v) {
      if (k == "conversationId" && v.is_string()) conv = unescape(v.body());
      else if (k == "workspace" && v.is_string()) workspace = unescape(v.body());
      else if (k == "timestamp" && v.type == js::Type::Number) ts = std::strtoll(std::string(v.raw).c_str(), nullptr, 10);
      else if (k == "type") command = true;
      return true;
    });
    if (command || conv.empty() || (workspace != cwd && workspace != real)) return true;
    id = std::move(conv);
    at_ms = ts;
    found = true;
    return true;
  });
  return found;
}

// The conversation the command line names: --conversation, -r or --resume.
std::string named_conversation(const std::vector<std::string>& argv) {
  for (size_t i = 1; i + 1 < argv.size(); i++)
    if (argv[i] == "--conversation" || argv[i] == "-r" || argv[i] == "--resume") return argv[i + 1];
  for (size_t i = 1; i < argv.size(); i++)
    for (std::string_view flag : {"--conversation=", "--resume=", "-r="})
      if (std::string_view(argv[i]).starts_with(flag)) return argv[i].substr(flag.size());
  return {};
}

}  // namespace

std::string agy_transcript_of(std::string_view id) {
  if (id.empty() || id.find('/') != std::string_view::npos) return {};
  const std::string path = agy_dir() + "/brain/" + std::string(id) + std::string(kLogs);
  return fs::exists(path) ? path : std::string();
}

std::string agy_conversation_of(std::string_view transcript) {
  const size_t at = transcript.find("/brain/");
  if (at == std::string_view::npos) return {};
  const size_t from = at + 7, end = transcript.find('/', from);
  return std::string(transcript.substr(from, end == std::string_view::npos ? std::string_view::npos : end - from));
}

// invoke_subagent's result names the conversation it made, and agy keeps each
// step's output beside the transcript: steps/<n>/output.txt. The subagent's
// transcript is its conversation's, in the same brain/ folder; its role and
// its type name it.
void AntigravityAdapter::call_subagents(const std::string& path, std::string_view line, uint64_t tool_id,
                                        std::vector<SubagentRun>& out) const {
  if (line.find("\"invoke_subagent\"") == std::string_view::npos) return;
  const size_t logs = path.rfind("/.system_generated/logs/");
  const size_t brain = path.rfind("/brain/", logs);
  if (logs == std::string::npos || brain == std::string::npos) return;
  AgyStep s;
  if (!read_agy_step(line, s)) return;
  int nth = 0;
  for_each_agy_call(s.tool_calls, [&](const AgyCall& c) {
    const int at = nth++;
    if (c.name != "invoke_subagent" || agy_call_id(s.index, at) != tool_id) return;
    std::string buf;
    const std::string output = path.substr(0, logs) + "/.system_generated/steps/" + std::to_string(s.index + 1 + at) +
                               "/output.txt";
    const std::string_view said = fs::read_prefix(output, 4 << 10, buf);
    const size_t key = said.find("\"conversationId\":");
    if (key == std::string_view::npos) return;
    const size_t open = said.find('"', key + 17);
    if (open == std::string_view::npos) return;
    const std::string_view id = said.substr(open + 1, 36);
    if (!agy_conversation_id(id)) return;
    SubagentRun r;
    r.id = std::string(id);
    const auto arg = [&](std::string_view k) {
      std::string v;
      js::scan_object(c.args.raw, [&](std::string_view key, const js::Value& value) {
        if (key == k && value.is_string()) js::unescape_append(value.body(), v);
        return key != k;
      });
      return v;
    };
    r.name = c.args.is_object() ? arg("Role") : std::string();
    if (r.name.empty()) r.name = "subagent " + r.id.substr(0, 8);
    r.kind = c.args.is_object() ? arg("TypeName") : std::string();
    r.path = path.substr(0, brain + 7) + r.id + std::string(kLogs);
    out.push_back(std::move(r));
  });
}

void AntigravityAdapter::list_sessions(const std::function<void(SessionRef&&)>& add) const {
  const auto history = read_history();
  std::unordered_map<std::string, std::string> cached;
  bool cached_read = false;
  // A subagent's conversation has no folder of its own: agy records it in its
  // parent's, .system_generated/subagents/<id>.json, with its role. It is
  // listed under its parent, in the parent's folder.
  struct Child {
    std::string parent, role;
  };
  std::unordered_map<std::string, Child> children;
  std::vector<SessionRef> listed;
  std::unordered_map<std::string, size_t> index;  // into `listed`, by conversation
  std::vector<SessionRef> orphans;
  std::string buf;
  for_each_transcript([&](const std::string& conv, const std::string& path) {
    const std::string subagents = agy_dir() + "/brain/" + conv + "/.system_generated/subagents";
    fs::list_dir(subagents, false, [&](const std::string& name) {
      if (!name.ends_with(".json")) return;
      const std::string child = name.substr(0, name.size() - 5);
      if (!agy_conversation_id(child)) return;
      std::string role;
      js::scan_object(read_up_to(subagents + "/" + name, 16u << 10, buf), [&](std::string_view k, const js::Value& v) {
        if (k != "subagentDescriptor" || !v.is_object()) return true;
        js::scan_object(v.raw, [&](std::string_view dk, const js::Value& dv) {
          if (dk == "role" && dv.is_string()) role = unescape(dv.body());
          return true;
        });
        return false;
      });
      children[child] = Child{conv, std::move(role)};
    });
    SessionRef s;
    s.agent = id();
    s.id = conv;
    s.path = path;
    const auto h = history.find(conv);
    if (h != history.end()) s.cwd = h->second.cwd;
    if (s.cwd.empty()) {
      if (!cached_read) cached = read_cached_folders(), cached_read = true;
      if (auto c = cached.find(conv); c != cached.end()) s.cwd = c->second;
    }
    s.mtime = fs::mtime(s.path, &s.bytes);
    s.title = annotated_title(conv);
    if (s.title.empty()) s.title = first_prompt(path);
    if (s.title.empty() && h != history.end()) s.title = text::oneline(h->second.first, 200);
    if (s.cwd.empty()) {
      orphans.push_back(std::move(s));
      return;
    }
    index.emplace(conv, listed.size());
    listed.push_back(std::move(s));
  });
  // Under their parents, a subagent's own subagents too; one whose parent is
  // not known is left out, as before.
  for (bool placed = true; placed && !orphans.empty();) {
    placed = false;
    std::erase_if(orphans, [&](SessionRef& s) {
      const auto c = children.find(s.id);
      if (c == children.end()) return true;
      const auto p = index.find(c->second.parent);
      if (p == index.end()) return false;
      const SessionRef& parent = listed[p->second];
      s.cwd = parent.cwd;
      s.parent = parent.path;
      s.subagent = c->second.role.empty() ? "subagent " + s.id.substr(0, 8) : c->second.role;
      s.title = "\xE2\x86\xB3 " + s.subagent + (parent.title.empty() ? std::string() : " \xC2\xB7 " + parent.title);
      index.emplace(s.id, listed.size());
      listed.push_back(std::move(s));
      placed = true;
      return true;
    });
  }
  for (SessionRef& s : listed) add(std::move(s));
}

void AntigravityAdapter::prepare(Launch& l, const LaunchExtras& x) const {
  if (l.argv.empty()) {
    l.argv = {"agy"};
  } else {
    if (cmdline::program(l.argv) != "agy") return;
    // A conversation named is resumed: its id is known.
    if (l.session_id.empty()) l.session_id = named_conversation(l.argv);
  }
  if (!l.session_id.empty() && named_conversation(l.argv).empty()) l.argv.insert(l.argv.end(), {"--conversation", l.session_id});
  add_agy_workspace(l, x);
}

bool AntigravityAdapter::continue_session(Launch& l, std::string_view id, bool fork, std::string* note) const {
  // agy forks only from within (/fork): this resumes the conversation itself.
  if (fork && note) *note = "agy cannot fork a conversation from its command line — resuming instead";
  l.forked = false;
  l.session_id = id;
  l.argv = {"agy", "--conversation", std::string(id)};
  return true;
}

void AntigravityAdapter::snapshot_transcripts(const std::vector<std::string>&, const std::string&,
                                              std::vector<std::string>& out) const {
  for_each_transcript([&](const std::string&, const std::string& path) { out.push_back(path); });
}

// What mico's hook said this agy is on is exact. Without it (a command line
// that left out mico's folder), the conversation is the newest one begun in
// this folder since the launch that no one else has.
bool AntigravityAdapter::find_transcript(const TranscriptQuery& q, FoundTranscript& out) const {
  std::string hooked, hooked_id;
  if (q.pid > 0 && hooked_session("agy", q.pid, q.started_at, hooked, hooked_id) &&
      (q.session_id.empty() || hooked_id == q.session_id) && !q.claimed(hooked) && access(hooked.c_str(), R_OK) == 0) {
    out.path = std::move(hooked);
    out.session_id = std::move(hooked_id);
    return true;
  }
  if (!q.session_id.empty()) {
    const std::string path = agy_transcript_of(q.session_id);
    if (path.empty() || q.claimed(path)) return false;
    out.path = path;
    out.session_id = q.session_id;
    return true;
  }
  const auto history = read_history();
  const std::string real = real_path(q.cwd);
  std::string best, best_id;
  int64_t best_mtime = 0;
  for_each_transcript([&](const std::string& conv, const std::string& path) {
    if (q.existed(path) || q.claimed(path)) return;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || int64_t(st.st_mtime) + 5 < q.started_at || int64_t(st.st_mtime) < best_mtime)
      return;
    const auto h = history.find(conv);
    if (h == history.end() || (h->second.cwd != q.cwd && h->second.cwd != real)) return;
    best = path;
    best_id = conv;
    best_mtime = int64_t(st.st_mtime);
  });
  if (best.empty()) return false;
  out.path = std::move(best);
  out.session_id = std::move(best_id);
  return true;
}

// /clear, /resume and /fork move to another conversation in the same process.
// The hook says so for /clear only (agy runs SessionStart for a conversation
// it makes, at its first prompt); the others show in history.jsonl, once a
// prompt is typed there: taken only while no other agy runs in the folder,
// whose prompt it could as well be. Whichever said so last is where it is.
bool AntigravityAdapter::find_replacement_transcript(const TranscriptQuery& q, FoundTranscript& out) const {
  if (q.pid <= 0) return false;
  std::string hooked, hooked_id, typed_id;
  int64_t hooked_at = 0, typed_at = 0;
  const bool hook = hooked_session("agy", q.pid, q.started_at, hooked, hooked_id, &hooked_at);
  const bool typed = last_typed_in(q.cwd, typed_id, typed_at) && typed_at >= q.started_at * 1000 &&
                     (!hook || typed_at > hooked_at) && !agent_runs_in(q.cwd, q.pid, {"agy"});
  std::string id = typed ? typed_id : hook ? hooked_id : std::string();
  if (id.empty() || id == q.session_id) return false;
  std::string path = typed ? agy_transcript_of(id) : hooked;
  if (path.empty() || q.claimed(path) || access(path.c_str(), R_OK) != 0) return false;
  out.path = std::move(path);
  out.session_id = std::move(id);
  return true;
}

}  // namespace mico
