#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "adapters/adapter.h"

namespace mico {

// The adapters mico ships with, one per agent. pi and omp share a parser but
// are separate agents, so each has its own entry.
const Adapter& claude_adapter();
const Adapter& codex_adapter();
const Adapter& pi_adapter();
const Adapter& omp_adapter();
const Adapter& gemini_adapter();
const Adapter& agy_adapter();

// Every agent mico has an adapter for, in the order menus list them.
const std::vector<const Adapter*>& all_adapters();

// The adapter for an agent named as its command is ("claude", "codex",
// "gemini", "agy", "pi", "omp"), or null for one mico has no adapter for: that agent still gets a
// pane, just no chat view.
const Adapter* adapter_for(std::string_view agent);

// `mico --claude-status`: claude's status line command. Keeps the usage
// limits claude passes it for ClaudeAdapter::plan_limits(), runs the user's
// own status line if they set one, and prints what that prints.
int claude_status_line();

// The defaults alone, for a command mico has no adapter for: how to tell when
// it is working or waiting, without a transcript to read.
const Adapter& plain_adapter();

// Codex's reply to an optional question (see is_async_question_tool) is an
// envelope of AsyncReply. One answer in it:
//   <send_user_message_question_reply>
//   [{"answer":…,"question":…,"questionItemId":"[\"request_user_input_async\",\"<call>\",0]"}]
//   </send_user_message_question_reply>
// Codex matches questionItemId byte for byte to clear its own pending
// question, so it is written exactly as Codex writes it.
std::string async_reply_envelope(const std::vector<AsyncReply>& replies);
// The replies in a message that is such an envelope; false for any other.
bool parse_async_reply(std::string_view text, std::vector<AsyncReply>& out);

}  // namespace mico
