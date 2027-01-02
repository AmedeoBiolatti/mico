#pragma once
#include <cstdint>
#include <string_view>

// Colours by what they are for, in charts and diagrams. An agent names a role
// ("danger"), and each theme draws it in a colour of its own, so what it drew
// stays readable in all of them.
namespace mico::chart {

enum Role : uint8_t { kNoRole, kPrimary, kSecondary, kTertiary, kSuccess, kWarning, kDanger, kMuted };
inline constexpr std::string_view kRoleNames[] = {"",        "primary", "secondary", "tertiary",
                                                  "success", "warning", "danger",    "muted"};

// The role called `name` ("error" and "info" are also known), or none.
Role role_named(std::string_view name);

// The role `color` asks for: one by name, or the nearest to a CSS colour
// (#f96, rgb(…), tomato), which agents write out of habit. None for a grey, or
// for what is not a colour. `strength` tells two of them apart: how colourful
// it is, a role by name above any CSS colour.
Role role_of(std::string_view color, float* strength = nullptr);

}  // namespace mico::chart
