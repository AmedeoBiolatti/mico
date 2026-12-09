#include <algorithm>

#include "adapters/command_table.h"
#include "adapters/gemini/gemini.h"
#include "base/fs.h"

namespace mico {
namespace {

// gemini 0.73's BuiltinCommandLoader, as its "/" menu lists them.
constexpr Row kGemini[] = {
    {"about", "Show version info", ""},
    {"agents", "Manage agents", ""},
    {"auth", "Manage authentication", ""},
    {"bug", "Submit a bug report", "<description>"},
    {"chat", "Browse auto-saved conversations and manage chat checkpoints", ""},
    {"clear", "Clear the screen and start a new session", ""},
    {"commands", "Manage custom slash commands", "[list|reload]"},
    {"compress", "Compresses the context by replacing it with a summary", ""},
    {"copy", "Copy the last result or code snippet to clipboard", ""},
    {"directory", "Manage workspace directories", "add|show"},
    {"docs", "Open full Gemini CLI documentation in your browser", ""},
    {"editor", "Set external editor preference", ""},
    {"export-session", "Export the current session to a JSON file", ""},
    {"extensions", "Manage extensions", ""},
    {"footer", "Configure which items appear in the footer (statusline)", ""},
    {"help", "For help on gemini-cli", ""},
    {"hooks", "Manage hooks", ""},
    {"ide", "Manage IDE integration", ""},
    {"init", "Analyzes the project and creates a tailored GEMINI.md file", ""},
    {"mcp", "Manage configured Model Context Protocol (MCP) servers", ""},
    {"memory", "Commands for interacting with memory", "show|add|refresh|list"},
    {"model", "Manage model configuration", ""},
    {"permissions", "Manage folder trust settings and other permissions", ""},
    {"plan", "Switch to Plan Mode and view current plan", ""},
    {"policies", "Manage policies", ""},
    {"privacy", "Display the privacy notice", ""},
    {"quit", "Exit the cli", ""},
    {"restore", "Restore a tool call's checkpoint", "[tool_call_id]"},
    {"resume", "Browse auto-saved conversations and manage chat checkpoints", ""},
    {"rewind", "Jump back to a specific message and restart the conversation", ""},
    {"settings", "View and edit Gemini CLI settings", ""},
    {"setup-github", "Set up GitHub Actions", ""},
    {"shortcuts", "Toggle the shortcuts panel above the input", ""},
    {"skills", "List, enable, disable, or reload Gemini CLI agent skills", "[list|disable|enable|reload]"},
    {"stats", "Check session stats", "[session|model|tools|heatmap]"},
    {"tasks", "Toggle background tasks view", ""},
    {"terminal-setup", "Configure terminal keybindings for multiline input", ""},
    {"theme", "Change the theme", ""},
    {"tools", "List available Gemini CLI tools", "[desc]"},
    {"vim", "Toggle vim mode on/off", ""},
};

// A command file's description = "…", the first line of it.
std::string toml_description(const std::string& path) {
  std::string buf;
  const std::string_view s = fs::read_prefix(path, 16u << 10, buf);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t nl = s.find('\n', pos);
    if (nl == std::string_view::npos) nl = s.size();
    std::string_view line = s.substr(pos, nl - pos);
    pos = nl + 1;
    const size_t a = line.find_first_not_of(" \t");
    if (a == std::string_view::npos) continue;
    line.remove_prefix(a);
    if (!line.starts_with("description")) continue;
    line.remove_prefix(11);
    const size_t eq = line.find_first_not_of(" \t");
    if (eq == std::string_view::npos || line[eq] != '=') continue;
    return one_line(line.substr(eq + 1));
  }
  return {};
}

// <dir>/**/*.toml, each named by its path with ':' between folders:
// commands/git/commit.toml is /git:commit.
void toml_commands(const std::string& dir, const std::string& prefix, int depth, std::vector<SlashCommand>& out) {
  if (depth > 4) return;
  fs::list_dir(dir, false, [&](const std::string& name) {
    if (!fs::has_suffix(name, ".toml") || name.size() <= 5) return;
    const std::string cmd = prefix + name.substr(0, name.size() - 5);
    if (std::any_of(out.begin(), out.end(), [&](const SlashCommand& c) { return c.name == cmd; })) return;
    out.push_back({cmd, toml_description(dir + "/" + name), ""});
  });
  fs::list_dir(dir, true, [&](const std::string& name) {
    if (!name.starts_with('.')) toml_commands(dir + "/" + name, prefix + name + ":", depth + 1, out);
  });
}

}  // namespace

std::vector<SlashCommand> GeminiAdapter::builtin_commands() const { return copy(kGemini); }

// The project's own commands first: gemini lets them override the user's.
void GeminiAdapter::file_commands(const std::string& cwd, const std::string& home,
                                  std::vector<SlashCommand>& out) const {
  if (!cwd.empty()) toml_commands(cwd + "/.gemini/commands", "", 0, out);
  const char* gh = getenv("GEMINI_CLI_HOME");
  toml_commands((gh && *gh ? std::string(gh) : home) + "/.gemini/commands", "", 0, out);
}

}  // namespace mico
