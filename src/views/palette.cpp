#include "views/palette.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>

namespace mico::chart {
namespace {

std::string lower(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  std::string out(s);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return out;
}

// #rgb, #rrggbb (an alpha after either is let go) or rgb(r, g, b).
bool parse_rgb(std::string_view s, int (&rgb)[3]) {
  if (s.starts_with('#')) {
    s.remove_prefix(1);
    const size_t digits = s.size() == 3 || s.size() == 4 ? 1 : s.size() == 6 || s.size() == 8 ? 2 : 0;
    if (!digits) return false;
    for (size_t k = 0; k < 3; k++) {
      const char* at = s.data() + k * digits;
      const auto r = std::from_chars(at, at + digits, rgb[k], 16);
      if (r.ec != std::errc() || r.ptr != at + digits) return false;
      if (digits == 1) rgb[k] *= 17;
    }
    return true;
  }
  if (!s.starts_with("rgb")) return false;
  size_t i = s.find('(');
  for (int& v : rgb) {
    if (i == std::string_view::npos) return false;
    i = s.find_first_of("0123456789", i);
    if (i == std::string_view::npos) return false;
    const auto r = std::from_chars(s.data() + i, s.data() + s.size(), v);
    if (r.ec != std::errc()) return false;
    v = std::min(v, 255);
    i = s.find_first_of(", ", size_t(r.ptr - s.data()));
  }
  return true;
}

}  // namespace

Role role_named(std::string_view name) {
  const std::string n = lower(name);
  for (size_t k = 1; k < std::size(kRoleNames); k++)
    if (n == kRoleNames[k]) return Role(k);
  if (n == "info") return kSecondary;
  if (n == "ok") return kSuccess;
  if (n == "warn") return kWarning;
  if (n == "error") return kDanger;
  return kNoRole;
}

Role role_of(std::string_view color, float* strength) {
  if (strength) *strength = 0;
  if (const Role r = role_named(color)) {
    if (strength) *strength = 2;
    return r;
  }
  const std::string c = lower(color);
  int rgb[3];
  if (parse_rgb(c, rgb)) {
    const float r = float(rgb[0]) / 255, g = float(rgb[1]) / 255, b = float(rgb[2]) / 255;
    const float hi = std::max({r, g, b}), lo = std::min({r, g, b}), chroma = hi - lo;
    // A pale tint is still a colour; a slate or a warm white is a grey.
    const float saturation = chroma > 0 ? chroma / (1 - std::fabs(hi + lo - 1)) : 0;
    if (chroma < 0.04f || saturation < 0.25f) return kNoRole;
    if (strength) *strength = chroma;
    float hue = hi == r ? (g - b) / chroma : hi == g ? 2 + (b - r) / chroma : 4 + (r - g) / chroma;
    hue *= 60;
    if (hue < 0) hue += 360;
    return hue < 20    ? kDanger
           : hue < 70  ? kWarning
           : hue < 165 ? kSuccess
           : hue < 195 ? kPrimary
           : hue < 255 ? kSecondary
           : hue < 345 ? kTertiary
                       : kDanger;
  }
  // CSS names its shades by what they are shades of: darkgreen, hotpink.
  static constexpr struct {
    std::string_view name;
    Role role;
  } kNames[] = {
      {"red", kDanger},       {"crimson", kDanger},    {"tomato", kDanger},   {"salmon", kDanger},
      {"coral", kDanger},     {"firebrick", kDanger},  {"maroon", kDanger},   {"orange", kWarning},
      {"gold", kWarning},     {"yellow", kWarning},    {"khaki", kWarning},   {"green", kSuccess},
      {"lime", kSuccess},     {"olive", kSuccess},     {"teal", kPrimary},    {"cyan", kPrimary},
      {"aqua", kPrimary},     {"turquoise", kPrimary}, {"blue", kSecondary},  {"navy", kSecondary},
      {"purple", kTertiary},  {"violet", kTertiary},   {"indigo", kTertiary}, {"magenta", kTertiary},
      {"fuchsia", kTertiary}, {"pink", kTertiary},     {"orchid", kTertiary}, {"plum", kTertiary},
      {"lavender", kTertiary}};
  for (const auto& n : kNames)
    if (c.ends_with(n.name)) {
      if (strength) *strength = 1;
      return n.role;
    }
  return kNoRole;
}

}  // namespace mico::chart
