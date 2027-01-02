#pragma once
#include "views/markdown.h"
#include "ui/theme.h"
#include "vt/surface.h"

namespace mico {
// Apply a Markdown segment's ink to its surrounding text style.
Style ink_style(Style base, md::Ink ink, const Theme& th);
// Gives `st` the exact colours of a segment's `paint`, if any. Those that are
// palette colours are the theme's.
void apply_paint(Style& st, uint16_t paint, const Theme& th);
}  // namespace mico
