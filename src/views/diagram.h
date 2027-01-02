#pragma once
#include <string_view>

#include "views/chart.h"

// Mermaid diagrams an agent writes in a ```mermaid block, drawn with box-drawing
// characters: flowcharts (graph / flowchart, TD or LR), state diagrams,
// sequence diagrams, and pies (as a bar chart). Text cells, so they work in
// every terminal and copy as text. Not all of Mermaid: what agents draw to
// explain a design.
//
// Mermaid's own styling colours a box, a subgraph or an arrow: `A:::danger`,
// `class A,B success`, `style A stroke:warning`, `linkStyle 0 stroke:danger`,
// `class e1 danger` for an arrow written `e1@-->`. In a sequence, `box` colours
// the participants in it and `rect` the messages. A colour is a role the
// theme has a colour for (see palette.h); a CSS colour takes the nearest.
namespace mico::diagram {

// The diagram at most `cols` wide, as a figure of text rows. False when it is
// a kind this does not draw, does not parse, or cannot fit: the block then
// shows as code.
bool draw(std::string_view src, int cols, chart::Figure& out);

}  // namespace mico::diagram
