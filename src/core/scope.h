#pragma once
#include <sys/types.h>

#include <array>
#include <string>
#include <vector>

// Each agent, and the daemon, in a systemd scope of its own.
//
// Without them everything mico starts shares the cgroup of the terminal that
// first started the daemon, and under memory pressure systemd-oomd kills a
// whole cgroup: one agent's runaway build took the daemon and every other
// agent with it. Separate scopes let a single agent be stopped independently.
// Where there is no systemd user manager, or the setting is off,
// everything runs as before.
namespace mico::scope {

// Whether processes are put in scopes: the setting allows it, MICO_SCOPES is
// not 0, systemd-run is installed and a systemd user manager answered a
// trial run. The trial runs once, the first time it is asked.
bool available();

// Agents and their probes share a soft RAM budget. Only the daemon
// requests ManagedOOMPreference=avoid, where supported.
enum class Role { Agent, Daemon };
std::string agent_slice();
// The cgroup v2 directory containing this process, or empty.
std::string current_group();
// Distinct even across concurrent probes or a daemon reload.
std::string helper_unit(const std::string& kind);
// Percentage of physical RAM, or zero to turn throttling off.
int agent_ram();
void set_agent_ram(int percent);

// Optional hard limits shared by the agents. RAM is a percentage of
// physical memory, swap is in GiB. Zero disables either independently.
enum class Ceiling { Ram, Swap };
constexpr std::array<int, 4> ceiling_values(Ceiling kind) {
  if (kind == Ceiling::Ram) return {0, 80, 90, 95};
  return {0, 1, 2, 4};
}
int ceiling(Ceiling kind);
std::string set_ceiling(Ceiling kind, int value);

// `argv` run in a transient scope named `unit` (a ".scope" is added), or
// `argv` unchanged when scopes are not available. The command keeps its
// process: systemd-run moves itself into the scope, then becomes `argv`.
std::vector<std::string> wrap(const std::vector<std::string>& argv, const std::string& unit,
                              const std::string& description, Role role);

// A unit name from free text: what systemd allows ([A-Za-z0-9:_.-]), every
// other byte a '-'. "mico-" first.
std::string unit_name(const std::string& text);

// The setting: ~/.config/mico/scopes; on unless turned off.
bool enabled();
void set_enabled(bool on);

}  // namespace mico::scope
