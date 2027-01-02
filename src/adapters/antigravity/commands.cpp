#include <algorithm>

#include "adapters/antigravity/antigravity.h"
#include "adapters/command_table.h"
#include "base/fs.h"

namespace mico {
namespace {

// agy 1.5's "/" menu: its commands and the skills it ships with.
constexpr Row kAgy[] = {
    {"add-dir", "Add a directory to the workspace", "<path>"},
    {"agents", "List available custom agents", ""},
    {"agy-customizations", "Guide and reference for the Antigravity Customization System", ""},
    {"antigravity-guide", "Guide, quick reference, and sitemap for Google Antigravity", ""},
    {"artifact", "View and review artifacts", ""},
    {"browser", "Invoke a browser agent for web tasks", "<task>"},
    {"btw", "Ask a side question without interrupting the current task", "<question>"},
    {"changelog", "Show release notes and changes", ""},
    {"clear", "Clear conversation and start a new one", ""},
    {"compact", "Compact the conversation now (summarize history to free up the context window)", ""},
    {"config", "Open settings panel", ""},
    {"context", "Visualize current context usage", ""},
    {"copy", "Copy the last planner response to the clipboard", "[n|btw]"},
    {"credits", "Show remaining G1 credits and purchase link", ""},
    {"diff", "View uncommitted changes and per-turn diffs", ""},
    {"effort", "Set the reasoning effort", "<level>"},
    {"exit", "Exit the CLI", ""},
    {"feedback", "Submit qualitative feedback to improve the agent", ""},
    {"fork", "Create a branch of the current conversation at this point", "[project]"},
    {"goal", "Run until the specified goal is completely finished", "<goal>"},
    {"grill-me", "Interview me to align on a plan", ""},
    {"help", "Show available commands and keybindings", ""},
    {"hooks", "Manage hook configurations for tool events", ""},
    {"keybindings", "Set custom keybindings", ""},
    {"learn", "Reflect on recent successes or corrections to capture reusable skills or rules", ""},
    {"logout", "Log out", ""},
    {"mcp", "Manage MCP servers", ""},
    {"model", "Set a model, or run a single prompt on another model", "[model]"},
    {"new", "Clear conversation and start a new one", ""},
    {"open", "Open a file or view opened/edited files", "[file]"},
    {"permissions", "Manage tool permissions", ""},
    {"plan", "Plan carefully before executing a task", "<task>"},
    {"plugin", "Manage, discover, install, uninstall, enable, and disable plugins", ""},
    {"projects", "Create and edit projects", ""},
    {"quit", "Exit the CLI", ""},
    {"record", "Dictate a prompt using your microphone", ""},
    {"remote-control", "Turn on remote control for this session (off to disable)", "[off]"},
    {"rename", "Rename the current conversation", "<title>"},
    {"resume", "Browse and resume past conversations", ""},
    {"rewind", "Rewind conversation to a previous message", ""},
    {"run-workflow", "Write and run a dynamic workflow script with the run_workflow tool", ""},
    {"schedule", "Run an instruction on a recurring schedule or as a one-time timer", "<instruction>"},
    {"settings", "Open settings panel", ""},
    {"skills", "List available skills", ""},
    {"statusline", "Toggle the statusline", ""},
    {"swarm", "Run a swarm: several agents working in parallel on one task", "<task>"},
    {"tasks", "View background tasks", ""},
    {"theme", "Select the CLI color scheme", ""},
    {"thinking", "Toggle streaming the model's full thinking in the transcript", ""},
    {"title", "Toggle custom terminal window title", ""},
    {"undo", "Rewind conversation to a previous message", ""},
    {"usage", "View model quota usage", ""},
    {"voice", "Dictate a prompt or talk with the agent by voice", ""},
};

// A skill's description: its SKILL.md's front matter, `description: …`.
std::string skill_description(const std::string& path) {
  std::string buf;
  const std::string_view s = fs::read_prefix(path, 16u << 10, buf);
  if (!s.starts_with("---")) return {};
  std::string out;
  fs::for_each_line(s.substr(3), [&](std::string_view line) {
    if (line.starts_with("---")) return false;
    if (!line.starts_with("description:")) return true;
    line.remove_prefix(12);
    while (!line.empty() && line.front() == ' ') line.remove_prefix(1);
    if (line.size() >= 2 && (line.front() == '"' || line.front() == '\'') && line.back() == line.front())
      line = line.substr(1, line.size() - 2);
    out = std::string(line);
    return false;
  });
  return out;
}

// Each <dir>/<name>/SKILL.md: a skill, typed as /<name>.
void skills_in(const std::string& dir, std::vector<SlashCommand>& out) {
  fs::list_dir(dir, true, [&](const std::string& name) {
    const std::string file = dir + "/" + name + "/SKILL.md";
    if (name.starts_with('.') || !fs::exists(file)) return;
    if (std::any_of(out.begin(), out.end(), [&](const SlashCommand& c) { return c.name == name; })) return;
    out.push_back({name, skill_description(file), ""});
  });
}

}  // namespace

std::vector<SlashCommand> AntigravityAdapter::builtin_commands() const { return copy(kAgy); }

// The project's skills first: agy lets them override the user's.
void AntigravityAdapter::file_commands(const std::string& cwd, const std::string& home,
                                       std::vector<SlashCommand>& out) const {
  if (!cwd.empty())
    for (std::string_view d : {"/.agents/skills", "/.agent/skills", "/_agents/skills", "/_agent/skills"})
      skills_in(cwd + std::string(d), out);
  skills_in(home + "/.gemini/config/skills", out);
}

ChipControl AntigravityAdapter::chip_control(std::string_view key) const {
  ChipControl c;
  if (key == "mode") {
    // agy cycles default -> accept-edits -> plan with Shift+Tab, and drops
    // duplicate presses arriving in one burst, so each step is paced.
    c.ring = {{"default", "default"}, {"accept-edits", "accept edits"}, {"plan", "plan mode"}};
    c.ring_key = "\x1b[Z";
    c.ring_paced = true;
  } else {
    return Adapter::chip_control(key);
  }
  return c;
}

}  // namespace mico
