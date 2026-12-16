#pragma once
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

// Agents whose own hooks tell mico which transcript a session is on.
//
// mico gives such an agent a hook that runs `mico --<agent>-hook` when a
// session starts, /clear and /resume included. The hook keeps what the agent
// said for the terminal session it runs in: the agent spawns its hooks in its
// own process session, which mico started it as the leader of. mico then
// reads it back by that leader's pid.
namespace mico {

// Where the hook keeps the transcript of the agent leading `session_leader`.
std::string hook_session_file(std::string_view agent, long session_leader);
// From within the hook: keeps `path` and `id` for this terminal session, and
// clears out what sessions long gone left.
void record_hooked_session(std::string_view agent, const std::string& path, const std::string& id);
// What the hook last kept for `session_leader`, if it wrote it since `since`
// (unix seconds).
bool hooked_session(std::string_view agent, long session_leader, int64_t since, std::string& path, std::string& id,
                    int64_t* at_ms = nullptr);

// True when a program named one of `names` (the base name of an argument
// of its command line, as for an agent run as a script by node) runs in `cwd`
// outside the process session `leader` leads: one started elsewhere, by mico
// or not. An agent that holds no transcript open between writes cannot be told
// apart from another by its files.
bool agent_runs_in(const std::string& cwd, long leader, std::initializer_list<std::string_view> names);

// Writes `data` to `path`, its folders made, unless it holds that already.
bool keep_file(const std::string& path, std::string_view data);

}  // namespace mico
