#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <iterator>

#include "adapters/cmdline.h"
#include "adapters/gemini/gemini.h"
#include "base/fs.h"
#include "base/json.h"
#include "base/path.h"

// What mico adds to a gemini it starts.
//
// gemini has no flag for an MCP server or a hook, and takes neither from a
// settings file a user can write outside ~/.gemini (its system files must be
// root's). So mico installs a gemini extension, "mico", turned off everywhere
// in gemini's own extension-enablement.json, and turns it on with `-e` for the
// sessions it starts alone: a gemini run outside mico never loads it.
//
// The extension holds mico's MCP server, which carries the hints as its
// instructions (gemini puts a server's instructions in the model's context)
// and the plot tool when mico's tools are on, and a SessionStart hook that
// tells mico the transcript each gemini is on, /clear and /resume included.
// What differs from launch to launch (the hints, whether the tool is on) goes
// by the environment, which gemini hands its MCP servers.
namespace mico {
namespace {

constexpr std::string_view kName = "mico";
// In the extension's folder: which mico wrote it, so that a folder of that
// name mico did not make is never touched.
constexpr const char* kMarker = "/.mico-extension";

std::string quote_shell(std::string_view s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') out += "'\\''";
    else out += c;
  }
  return out + "'";
}

js::Value member_of(std::string_view obj, std::string_view key) {
  js::Value found{};
  js::scan_object(obj, [&](std::string_view k, const js::Value& v) {
    if (k == key) found = v;
    return true;
  });
  return found;
}

std::string hex(uint64_t v) {
  char b[17];
  snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
  return b;
}

// Writes `data` to `path` unless it is there already.
bool keep(const std::string& path, std::string_view data) {
  std::string buf;
  if (fs::read_prefix(path, data.size() + 1, buf) == data) return true;
  fs::make_dirs(path.substr(0, path.rfind('/')));
  return write_file_atomic(path, data);
}

// gemini's rule for a folder, as its own regex reads it: "*" is anything,
// and "/*" is nothing or "/" and anything, so "/a/*" takes "/a/" and
// "/a/b/" but not "/ab/".
bool rule_matches(std::string_view rule, std::string_view path) {
  if (rule.empty()) return path.empty();
  const bool slash_star = rule.size() >= 2 && rule[0] == '/' && rule[1] == '*';
  if (slash_star || rule.front() == '*') {
    const std::string_view rest = rule.substr(slash_star ? 2 : 1);
    if (rule_matches(rest, path)) return true;  // nothing
    if (slash_star && (path.empty() || path.front() != '/')) return false;
    for (size_t i = 1; i <= path.size(); i++)
      if (rule_matches(rest, path.substr(i))) return true;
    return false;
  }
  return !path.empty() && path.front() == rule.front() && rule_matches(rule.substr(1), path.substr(1));
}

std::string slashed(std::string p) {
  if (p.empty() || p.front() != '/') p.insert(p.begin(), '/');
  if (p.back() != '/') p.push_back('/');
  return p;
}

// An extension's name, from its gemini-extension.json (the folder it links
// to, for one installed as a link).
std::string extension_name(const std::string& dir) {
  std::string buf;
  std::string where = dir;
  const std::string_view meta = fs::read_prefix(dir + "/.gemini-extension-install.json", 1u << 16, buf);
  if (member_of(meta, "type").body() == "link") {
    const js::Value source = member_of(meta, "source");
    if (source.is_string()) {
      where.clear();
      js::unescape_append(source.body(), where);
    }
  }
  std::string cbuf, name;
  const js::Value v = member_of(fs::read_prefix(where + "/gemini-extension.json", 1u << 20, cbuf), "name");
  if (v.is_string()) js::unescape_append(v.body(), name);
  return name;
}

}  // namespace

std::string gemini_extensions_dir() { return gemini_dir() + "/extensions"; }

bool gemini_extension_enabled(std::string_view enablement, std::string_view name, const std::string& cwd) {
  bool enabled = true;  // gemini's default
  js::scan_object(enablement, [&](std::string_view k, const js::Value& v) {
    std::string key;
    js::unescape_append(k, key);
    if (key != name || !v.is_object()) return true;
    js::scan_array(member_of(v.raw, "overrides").raw, [&](const js::Value& r) {
      std::string rule;
      js::unescape_append(r.body(), rule);
      const bool off = rule.starts_with('!');
      if (off) rule.erase(0, 1);
      if (rule_matches(rule, slashed(cwd))) enabled = !off;
      return true;
    });
    return false;
  });
  return enabled;
}

bool with_extension_disabled(std::string_view enablement, std::string& out) {
  std::string_view base = enablement;
  while (!base.empty() && std::string_view(" \t\r\n").find(base.front()) != std::string_view::npos) base.remove_prefix(1);
  if (base.empty()) base = "{}";
  if (base.front() != '{' || !js::scan_object(base, [](std::string_view, const js::Value&) { return true; }))
    return false;
  const std::string entry = "{\"overrides\":[\"!/*\"]}";
  const js::Value old = member_of(base, kName);
  if (!old.raw.empty()) {
    if (old.raw == entry) {
      out = std::string(base);
      return true;
    }
    const size_t at = size_t(old.raw.data() - base.data());
    out = std::string(base.substr(0, at)) + entry + std::string(base.substr(at + old.raw.size()));
    return true;
  }
  bool empty = true;
  js::scan_object(base, [&](std::string_view, const js::Value&) {
    empty = false;
    return false;
  });
  const size_t open = base.find('{');
  out = std::string(base.substr(0, open + 1)) + "\"" + std::string(kName) + "\":" + entry + (empty ? "" : ",") +
        std::string(base.substr(open + 1));
  return true;
}

bool install_gemini_extension(const std::string& exe) {
  const std::string root = gemini_extensions_dir(), dir = root + "/" + std::string(kName);
  struct stat st{};
  if (stat(dir.c_str(), &st) == 0 && access((dir + kMarker).c_str(), F_OK) != 0) return false;  // not mico's

  // Off everywhere first, so that it is never there and on.
  const std::string enablement_path = root + "/extension-enablement.json";
  std::string buf, enablement;
  if (!with_extension_disabled(fs::read_prefix(enablement_path, 1u << 20, buf), enablement)) return false;
  if (!keep(enablement_path, enablement)) return false;

  const std::string config =
      "{\n  \"name\": \"mico\",\n  \"version\": \"1.0.0\",\n"
      "  \"description\": \"mico, the terminal UI around the session: its chart tool, its hints, and a hook "
      "that tells it which session this is. mico installs it and turns it on for the sessions it starts.\",\n"
      "  \"mcpServers\": {\"mico\": {\"command\": " +
      cmdline::json_string(exe) + ", \"args\": [\"--mcp\"]}}\n}\n";
  const std::string hooks = "{\"hooks\":{\"SessionStart\":[{\"hooks\":[{\"type\":\"command\",\"name\":\"mico\",\"command\":" +
                            cmdline::json_string(quote_shell(exe) + " --gemini-hook") + ",\"timeout\":5000}]}]}}\n";
  return keep(dir + kMarker, exe + "\n") && keep(dir + "/gemini-extension.json", config) &&
         keep(dir + "/hooks/hooks.json", hooks);
}

std::vector<std::string> gemini_active_extensions(const std::string& cwd) {
  const std::string root = gemini_extensions_dir();
  std::string buf;
  const std::string enablement(fs::read_prefix(root + "/extension-enablement.json", 1u << 20, buf));
  std::vector<std::string> out;
  fs::list_dir(root, true, [&](const std::string& sub) {
    const std::string name = extension_name(root + "/" + sub);
    if (name.empty() || name == kName) return;
    if (gemini_extension_enabled(enablement, name, cwd)) out.push_back(name);
  });
  return out;
}

void add_gemini_extension(Launch& l, const LaunchExtras& x) {
  const std::string exe = !x.mcp_exe.empty() ? x.mcp_exe : x.mico_exe;
  if (exe.empty() || l.argv.empty() || !install_gemini_extension(exe)) return;

  // The user's own choice of extensions keeps theirs; -e adds up.
  bool chose = false, none = false;
  for (size_t i = 1; i < l.argv.size(); i++) {
    std::string_view a = l.argv[i], value;
    if (a == "-e" || a == "--extensions") {
      chose = true;
      if (i + 1 < l.argv.size()) value = l.argv[i + 1];
    } else if (a.starts_with("--extensions=") || a.starts_with("-e=")) {
      chose = true;
      value = a.substr(a.find('=') + 1);
    }
    none |= value == "none";
  }
  if (none) return;
  std::string list(kName);
  if (!chose)
    for (const std::string& name : gemini_active_extensions(l.cwd)) list += "," + name;
  l.argv.insert(l.argv.begin() + 1, {"-e", list});

  const std::string hints = x.hints.empty() ? std::string() : x.hints + x.mcp_hint;
  if (!hints.empty()) {
    const std::string file = state_dir() + "/gemini/hints-" + hex(hash_id(hints)) + ".md";
    if (keep(file, hints)) l.env.push_back("MICO_MCP_INSTRUCTIONS_FILE=" + file);
  }
  if (x.mcp_exe.empty()) l.env.push_back("MICO_MCP_TOOLS=0");
}

std::string gemini_hook_file(long session_leader) {
  return state_dir() + "/gemini/sessions/" + std::to_string(session_leader);
}

// The hook: what gemini says on stdin, kept for the terminal session it runs
// in, which is the one mico started the agent in.
int run_gemini_hook() {
  const std::string in((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
  std::string path, id;
  js::scan_object(in, [&](std::string_view k, const js::Value& v) {
    if (k == "transcript_path" && v.is_string()) js::unescape_append(v.body(), path);
    else if (k == "session_id" && v.is_string()) js::unescape_append(v.body(), id);
    return true;
  });
  if (!id.empty()) {
    const std::string file = gemini_hook_file(long(getsid(0)));
    const std::string dir = file.substr(0, file.rfind('/'));
    fs::make_dirs(dir);
    write_file_atomic(file, path + "\n" + id + "\n");
    // Those of sessions long gone.
    const time_t old = time(nullptr) - 7 * 24 * 3600;
    fs::list_dir(dir, false, [&](const std::string& name) {
      struct stat st{};
      const std::string p = dir + "/" + name;
      if (stat(p.c_str(), &st) == 0 && st.st_mtime < old) unlink(p.c_str());
    });
  }
  fputs("{}\n", stdout);
  return 0;
}

bool gemini_hooked_session(long session_leader, int64_t since, std::string& path, std::string& id) {
  const std::string file = gemini_hook_file(session_leader);
  struct stat st{};
  // A file from before this agent started is another's, whose process
  // number this one has been given again.
  if (session_leader <= 0 || stat(file.c_str(), &st) != 0 || int64_t(st.st_mtime) + 5 < since) return false;
  std::string buf;
  const std::string_view s = fs::read_prefix(file, 8192, buf);
  const size_t nl = s.find('\n');
  if (nl == std::string_view::npos) return false;
  path = std::string(s.substr(0, nl));
  id = std::string(s.substr(nl + 1));
  while (!id.empty() && id.back() == '\n') id.pop_back();
  return !id.empty();
}

}  // namespace mico
