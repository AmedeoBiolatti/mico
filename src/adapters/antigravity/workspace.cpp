#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <iterator>

#include "adapters/antigravity/antigravity.h"
#include "adapters/cmdline.h"
#include "adapters/hooked.h"
#include "base/path.h"

// What mico adds to an agy it starts.
//
// agy takes no MCP server, hook or instructions on its command line, and its
// --settings has no key for them. What it does take is another folder for its
// workspace (--add-dir), and it loads a workspace folder's .agents/ as it
// loads the project's: its rules, its MCP servers, its hooks. So mico keeps a
// folder of its own, under its state directory, and adds it to the sessions it
// starts; nothing goes into ~/.gemini, and an agy run outside mico never sees
// it. The folder holds:
//   .agents/rules/mico.md     the hints, as a rule that is always on
//   .agents/mcp_config.json   mico's MCP server, for the plot tool
//   .agents/hooks.json        a SessionStart hook: `mico --agy-hook`, which
//                             tells mico the conversation, /clear included
// One folder per content, named by its hash: sessions started with different
// settings each keep theirs.
namespace mico {
namespace {

std::string quote_shell(std::string_view s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') out += "'\\''";
    else out += c;
  }
  return out + "'";
}

std::string hex(uint64_t v) {
  char b[17];
  snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
  return b;
}

}  // namespace

void add_agy_workspace(Launch& l, const LaunchExtras& x) {
  // agy reports what it is doing over OSC 7501 to a terminal that answers its
  // check for it; mico's does not answer, so it is told.
  l.env.push_back("AGY_CLI_OSC7501=on");
  const std::string exe = !x.mcp_exe.empty() ? x.mcp_exe : x.mico_exe;
  if (exe.empty() || l.argv.empty()) return;

  const std::string hooks = "{\n  \"mico\": {\n    \"SessionStart\": [\n      {\"type\": \"command\", \"command\": " +
                            cmdline::json_string(quote_shell(exe) + " --agy-hook") + ", \"timeout\": 5}\n    ]\n  }\n}\n";
  const std::string mcp = x.mcp_exe.empty() ? std::string()
                                            : "{\"mcpServers\": {\"mico\": {\"command\": " +
                                                  cmdline::json_string(x.mcp_exe) + ", \"args\": [\"--mcp\"]}}}\n";
  const std::string hints = x.hints.empty() ? std::string() : x.hints + x.mcp_hint;
  const std::string rule = hints.empty() ? std::string() : "---\ntrigger: always_on\n---\n" + hints + "\n";

  const std::string dir = state_dir() + "/agy/workspace-" + hex(hash_id(hooks + "\n" + mcp + "\n" + rule));
  const std::string agents = dir + "/.agents";
  if (!keep_file(agents + "/hooks.json", hooks)) return;
  if (!mcp.empty() && !keep_file(agents + "/mcp_config.json", mcp)) return;
  if (!rule.empty() && !keep_file(agents + "/rules/mico.md", rule)) return;
  l.argv.insert(l.argv.begin() + 1, {"--add-dir", dir});
}

// The hook: what agy says on stdin, kept for the terminal session it runs
// in, which is the one mico started the agent in.
int run_agy_hook() {
  const std::string in((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
  std::string path, id, root;
  js::scan_object(in, [&](std::string_view k, const js::Value& v) {
    if (!v.is_string()) return true;
    if (k == "transcriptPath") js::unescape_append(v.body(), path);
    else if (k == "conversationId") js::unescape_append(v.body(), id);
    else if (k == "rootConversationId") js::unescape_append(v.body(), root);
    return true;
  });
  // A subagent's conversation starts in the same process: the session stays
  // on its parent's.
  if (root.empty() || root == id) record_hooked_session("agy", path, id);
  fputs("{}\n", stdout);
  return 0;
}

}  // namespace mico
