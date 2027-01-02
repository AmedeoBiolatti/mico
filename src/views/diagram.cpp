#include "views/diagram.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "base/text.h"

namespace mico::diagram {
namespace {

using chart::Figure;
using chart::Piece;
using chart::Role;
using chart::with_role;

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == ';' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

std::vector<std::string_view> lines_of(std::string_view src) {
  std::vector<std::string_view> out;
  size_t pos = 0;
  while (pos <= src.size()) {
    size_t nl = src.find('\n', pos);
    if (nl == std::string_view::npos) nl = src.size();
    std::string_view l = trim(src.substr(pos, nl - pos));
    if (!l.empty() && !l.starts_with("%%")) out.push_back(l);
    pos = nl + 1;
  }
  return out;
}

// A label as shown: quotes off, <br> and \n as spaces, markdown backticks off.
std::string clean(std::string_view t) {
  t = trim(t);
  if (t.size() >= 2 && t.front() == '"' && t.back() == '"') t = t.substr(1, t.size() - 2);
  if (t.size() >= 2 && t.front() == '`' && t.back() == '`') t = t.substr(1, t.size() - 2);
  std::string out;
  for (size_t i = 0; i < t.size(); i++) {
    if (t.compare(i, 3, "<br") == 0) {
      const size_t e = t.find('>', i);
      if (e != std::string_view::npos) {
        out += ' ';
        i = e;
        continue;
      }
    }
    if (t.compare(i, 2, "\\n") == 0) { out += ' '; i++; continue; }
    if (t.compare(i, 6, "&quot;") == 0) { out += '"'; i += 5; continue; }
    if (t.compare(i, 5, "&amp;") == 0) { out += '&'; i += 4; continue; }
    if (t.compare(i, 4, "&lt;") == 0) { out += '<'; i += 3; continue; }
    if (t.compare(i, 4, "&gt;") == 0) { out += '>'; i += 3; continue; }
    out += t[i] == '\t' || t[i] == '\r' ? ' ' : t[i];
  }
  return std::string(trim(out));
}

// Words to lines of at most `max` columns (a longer word keeps its own line).
std::vector<std::string> wrap(const std::string& s, int max) {
  std::vector<std::string> out;
  std::string line;
  size_t i = 0;
  while (i <= s.size()) {
    size_t j = s.find(' ', i);
    if (j == std::string::npos) j = s.size();
    const std::string word = s.substr(i, j - i);
    i = j + 1;
    if (word.empty()) continue;
    if (!line.empty() && text::str_width(line) + 1 + text::str_width(word) > max) {
      out.push_back(line);
      line.clear();
    }
    if (!line.empty()) line += ' ';
    line += word;
  }
  if (!line.empty() || out.empty()) out.push_back(line);
  return out;
}

int widest(const std::vector<std::string>& lines) {
  int w = 0;
  for (const auto& l : lines) w = std::max(w, text::str_width(l));
  return w;
}

// The colour a list of styles asks for ("fill:#f9f,stroke:#333"): the most
// colourful of its stroke and its fill, or else its text's. A role may stand
// where CSS has a colour (stroke:danger), or alone.
Role styled(std::string_view css) {
  Role best = chart::kNoRole, text = chart::kNoRole;
  float most = 0;
  int depth = 0;
  size_t from = 0;
  for (size_t i = 0; i <= css.size(); i++) {
    if (i < css.size()) {
      if (css[i] == '(') depth++;
      if (css[i] == ')') depth--;
      if ((css[i] != ',' && css[i] != ';') || depth > 0) continue;
    }
    std::string_view item = trim(css.substr(from, i - from));
    from = i + 1;
    const size_t colon = item.find(':');
    const std::string_view key = colon == std::string_view::npos ? std::string_view{} : trim(item.substr(0, colon));
    if (colon != std::string_view::npos) item = trim(item.substr(colon + 1));
    float strength = 0;
    const Role r = key.empty() ? chart::role_named(item) : chart::role_of(item, &strength);
    if (key == "color") text = r;
    else if (key.empty() && r) return r;
    else if ((key == "stroke" || key == "fill") && strength > most) best = r, most = strength;
  }
  return best ? best : text;
}

// A colon on its own, not the ":::" before a class.
size_t single_colon(std::string_view s, size_t from) {
  for (size_t i = s.find(':', from); i != std::string_view::npos; i = s.find(':', i)) {
    size_t n = 0;
    while (i + n < s.size() && s[i + n] == ':') n++;
    if (n == 1) return i;
    i += n;
  }
  return std::string_view::npos;
}

// --- a grid of cells, lines drawn as masks so junctions join ------------

enum : uint8_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kEndpoint = 16 };
enum : uint8_t { kInkText = chart::kInkText, kInkLine = chart::kInkAxis, kInkBox = chart::kInkSeries,
                 kInkTitle = chart::kInkTitle };

struct Grid {
  int w = 0, h = 0;
  std::vector<char32_t> cp;
  std::vector<uint8_t> ink, mask, style;  // style: 1 dotted, 2 solid, 3 thick (0: none yet)
  std::vector<uint8_t> role;              // a line's colour, until finish() draws it
  // Keep labels intact. Their cells (including spaces) are occupied, even
  // when a glyph takes two cells or consists of several code points.
  std::map<size_t, std::string> labels;
  void resize(int w_, int h_) {
    w = w_, h = h_;
    labels.clear();
    cp.assign(size_t(w) * size_t(h), U' ');
    ink.assign(cp.size(), kInkText);
    mask.assign(cp.size(), 0);
    style.assign(cp.size(), 0);
    role.assign(cp.size(), 0);
  }
  bool in(int x, int y) const { return x >= 0 && y >= 0 && x < w && y < h; }
  size_t at(int x, int y) const { return size_t(y) * size_t(w) + size_t(x); }
  bool blank(int x, int y) const { return in(x, y) && cp[at(x, y)] == U' ' && mask[at(x, y)] == 0; }
  void put(int x, int y, char32_t c, uint8_t k) {
    if (!in(x, y)) return;
    cp[at(x, y)] = c;
    ink[at(x, y)] = k;
    mask[at(x, y)] = 0;
  }
  void text(int x, int y, std::string_view s, uint8_t k) {
    const int width = text::str_width(s);
    if (!width || !in(x, y) || !in(x + width - 1, y)) return;
    labels[at(x, y)] = s;
    for (int i = 0; i < width; i++) put(x + i, y, 0, k);
  }
  void link(int x, int y, uint8_t m, uint8_t st, uint8_t r) {
    if (!in(x, y) || (cp[at(x, y)] != U' ' && mask[at(x, y)] == 0)) return;  // never through text or a box
    mask[at(x, y)] |= m;
    if (std::has_single_bit(m)) mask[at(x, y)] |= kEndpoint;
    // Where lines share cells, thick beats solid beats dotted.
    static constexpr uint8_t kRank[3] = {2, 1, 3};
    if (kRank[st] > style[at(x, y)]) style[at(x, y)] = kRank[st];
    if (r) role[at(x, y)] = r;  // and a colour beats none
  }
  void hline(int x0, int x1, int y, uint8_t st, uint8_t r) {
    if (x0 > x1) std::swap(x0, x1);
    for (int x = x0; x <= x1; x++)
      link(x, y, uint8_t((x > x0 ? kLeft : 0) | (x < x1 ? kRight : 0)), st, r);
  }
  void vline(int x, int y0, int y1, uint8_t st, uint8_t r) {
    if (y0 > y1) std::swap(y0, y1);
    for (int y = y0; y <= y1; y++)
      link(x, y, uint8_t((y > y0 ? kUp : 0) | (y < y1 ? kDown : 0)), st, r);
  }
  // Lines become box-drawing characters, joined where they meet.
  void finish() {
    static const char32_t kSolid[16] = {U' ', U'│', U'│', U'│', U'─', U'┘', U'┐', U'┤',
                                        U'─', U'└', U'┌', U'├', U'─', U'┴', U'┬', U'┼'};
    for (size_t i = 0; i < cp.size(); i++) {
      const uint8_t m = mask[i] & 15;
      if (!m) continue;
      char32_t c = kSolid[m];
      // Two uninterrupted strokes pass over one another. Only a real
      // four-way junction, where a segment ends, gets a joining cross.
      if (m == 15 && !(mask[i] & kEndpoint)) c = U'╪';
      if (m == (kUp | kDown) || m == kUp || m == kDown) c = style[i] == 1 ? U'┆' : style[i] == 3 ? U'┃' : U'│';
      if (m == (kLeft | kRight) || m == kLeft || m == kRight) c = style[i] == 1 ? U'┄' : style[i] == 3 ? U'━' : U'─';
      cp[i] = c;
      ink[i] = with_role(kInkLine, role[i]);
    }
  }
  // In the colour of `r`; among boxes that have one, a box without is grey.
  void box(int x, int y, int bw, int bh, char shape, const std::vector<std::string>& lines, uint8_t r, bool among) {
    const uint8_t edge = with_role(kInkBox, r || !among ? r : uint8_t(chart::kMuted));
    // [ ] square, ( ) rounded, { } a decision (double).
    static const char32_t kSq[6] = {U'┌', U'┐', U'└', U'┘', U'─', U'│'};
    static const char32_t kRound[6] = {U'╭', U'╮', U'╰', U'╯', U'─', U'│'};
    static const char32_t kDouble[6] = {U'╔', U'╗', U'╚', U'╝', U'═', U'║'};
    const char32_t* c = shape == '(' ? kRound : shape == '{' ? kDouble : kSq;
    put(x, y, c[0], edge);
    put(x + bw - 1, y, c[1], edge);
    put(x, y + bh - 1, c[2], edge);
    put(x + bw - 1, y + bh - 1, c[3], edge);
    for (int i = 1; i < bw - 1; i++) put(x + i, y, c[4], edge), put(x + i, y + bh - 1, c[4], edge);
    for (int j = 1; j < bh - 1; j++) put(x, y + j, c[5], edge), put(x + bw - 1, y + j, c[5], edge);
    const int top = (bh - int(lines.size())) / 2;
    for (int j = 1; j < bh - 1; j++) {
      const std::string_view line = j >= top && j - top < int(lines.size()) ? lines[size_t(j - top)] : std::string_view{};
      const int pad = bw - 2 - text::str_width(line);
      std::string inside(size_t(pad / 2), ' ');
      inside += line;
      inside.append(size_t(pad - pad / 2), ' ');
      text(x + 1, y + j, inside, with_role(kInkText, r));
    }
  }
  void to_figure(Figure& f) const {
    f.rows.clear();
    f.width = 0;
    int last_row = h - 1;
    const auto empty_row = [&](int y) {
      for (int x = 0; x < w; x++)
        if (cp[at(x, y)] != U' ') return false;
      return true;
    };
    while (last_row >= 0 && empty_row(last_row)) last_row--;
    // Columns blank in every row, on the left, are not part of the drawing.
    int first = w;
    for (int y = 0; y <= last_row; y++)
      for (int x = 0; x < first; x++)
        if (cp[at(x, y)] != U' ') {
          first = x;
          break;
        }
    auto label = labels.begin();
    for (int y = 0; y <= last_row; y++) {
      std::vector<Piece> row;
      int last = w - 1;
      while (last >= 0 && cp[at(last, y)] == U' ') last--;
      for (int x = first; x <= last;) {
        const uint8_t k = ink[at(x, y)];
        // Keep the gap beside an edge label separate. The browser positions
        // each run on the grid, even if a fallback font has narrow spaces.
        const bool padding = cp[at(x, y)] == U' ';
        Piece p;
        p.ink = k;
        while (x <= last && ink[at(x, y)] == k) {
          const size_t i = at(x, y);
          if ((cp[i] == U' ') != padding) break;
          if (cp[i]) text::encode(cp[i], p.text);
          else if (label != labels.end() && label->first == i) p.text += (label++)->second;
          x++;
        }
        row.push_back(std::move(p));
      }
      f.width = std::max(f.width, last + 1 - first);
      f.rows.push_back(std::move(row));
    }
  }
};

// --- flowcharts and state diagrams -------------------------------------
//
// Layered (Sugiyama-style): edges that close a cycle are turned around,
// nodes go in layers by longest path, edges longer than a layer pass through
// stand-ins, layers are ordered to reduce crossings, and nodes are placed
// near their neighbours. Related edges can share a fork or a join between
// layers. Worked out in (u, v): u along a layer,
// v across layers, so one layout serves both top-down and left-right.

constexpr int kWrap = 24;  // a node's label wraps at this many columns

struct Port {
  std::vector<size_t> edges;
  std::vector<std::string> label;
  int left = 0, right = 0;  // room beside the drop for its label, in cells
  int u = 0;
  int via = -1, return_lane = -1;  // only when a stem blocks this drop
};

struct Node {
  std::string id, label;
  std::vector<std::string> lines;
  std::vector<Port> in, out;
  char shape = '[';
  std::string cls;     // its class, as :::name or a class statement gave it
  uint8_t role = 0;    // its colour
  bool dummy = false;
  int cluster = -1;       // the (outermost) subgraph it is in
  int layer = 0, order = 0;
  int u = 0, ulen = 1, v = 0, vlen = 1;
  int before = 0, after = 0;  // label overhang on either side of the box
};
struct Edge {
  int from = 0, to = 0;
  std::string label, id;
  uint8_t style = 0;  // 0 solid, 1 dotted, 2 thick
  uint8_t role = 0;   // its colour
  bool head_to = true, head_from = false;
  bool rev = false;  // turned around to keep the layers acyclic: drawn upwards
  size_t out = 0, in = 0;  // port at either end
  int lane = -1;
};

struct Cluster {
  std::string title, id;
  uint8_t role = 0;
};

struct Graph {
  std::vector<Node> nodes;
  std::vector<Edge> edges;
  std::map<std::string, int> index;
  std::vector<Cluster> clusters;      // subgraphs; nested ones count as their outermost
  int open_cluster = -1;              // while inside a subgraph block
  bool lr = false;
  Port& start(const Edge& e) { return nodes[size_t(e.from)].out[e.out]; }
  Port& end(const Edge& e) { return nodes[size_t(e.to)].in[e.in]; }
  int node(const std::string& id) {
    auto it = index.find(id);
    int n;
    if (it != index.end()) {
      n = it->second;
    } else {
      Node nd;
      nd.id = id;
      nd.label = id;
      nodes.push_back(nd);
      n = int(nodes.size()) - 1;
      index[id] = n;
    }
    // Named inside a subgraph: it belongs there (unless already elsewhere).
    if (open_cluster >= 0 && nodes[size_t(n)].cluster < 0) nodes[size_t(n)].cluster = open_cluster;
    return n;
  }
};

bool id_char(char c) { return std::isalnum(uint8_t(c)) || c == '_' || c == '-' || c == '.' || uint8_t(c) >= 0x80; }

// Reads "id", "id[label]", "id(label)", "id{label}"… at i. Returns -1 if
// none. In a state diagram [*] is the start as a source, the end as a target.
int read_node(Graph& g, std::string_view s, size_t& i, bool state, bool target) {
  while (i < s.size() && s[i] == ' ') i++;
  if (state && s.compare(i, 3, "[*]") == 0) {
    i += 3;
    const int n = g.node(target ? "[*]end" : "[*]");
    g.nodes[size_t(n)].label = target ? "\xE2\x97\x89" : "\xE2\x97\x8F";  // ◉ ●
    g.nodes[size_t(n)].shape = '(';
    return n;
  }
  size_t j = i;
  while (j < s.size() && id_char(s[j])) {
    // "-->" begins an edge, not more of the id.
    if ((s[j] == '-' || s[j] == '.') && (s.compare(j, 2, "--") == 0 || s.compare(j, 2, "-.") == 0)) break;
    j++;
  }
  if (j == i) return -1;
  const int n = g.node(std::string(s.substr(i, j - i)));
  i = j;
  if (i < s.size() && std::strchr("[({>", s[i])) {
    static constexpr std::pair<std::string_view, std::string_view> kShapes[] = {
        {"(((", ")))"}, {"((", "))"}, {"([", "])"}, {"[[", "]]"}, {"[(", ")]"}, {"{{", "}}"}, {"[/", "/]"},
        {"[\\", "\\]"}, {"[/", "\\]"}, {"[\\", "/]"}, {"[", "]"},  {"(", ")"},   {"{", "}"},   {">", "]"}};
    for (const auto& [open, close] : kShapes) {
      if (s.compare(i, open.size(), open) != 0) continue;
      const size_t e = s.find(close, i + open.size());
      if (e == std::string_view::npos) continue;
      g.nodes[size_t(n)].label = clean(s.substr(i + open.size(), e - i - open.size()));
      g.nodes[size_t(n)].shape = open[0] == '{' ? '{' : open[0] == '(' || open == "([" ? '(' : '[';
      i = e + close.size();
      break;
    }
  }
  if (s.compare(i, 3, ":::") == 0) {
    const size_t at = i += 3;
    while (i < s.size() && id_char(s[i])) i++;
    g.nodes[size_t(n)].cls = s.substr(at, i - at);
  }
  return n;
}

// Reads an edge operator at i: -->, ---, -.->, ==>, -->|label|, -- label -->…,
// after the edge's own id when it has one (e1@-->).
bool read_edge(std::string_view s, size_t& i, Edge& e) {
  while (i < s.size() && s[i] == ' ') i++;
  const size_t start = i;
  size_t name = i;
  while (name < s.size() && id_char(s[name])) name++;
  if (name > i && s.compare(name, 1, "@") == 0) {
    e.id = s.substr(i, name - i);
    i = name + 1;
  }
  bool back_head = false;
  if (i < s.size() && (s[i] == '<' || ((s[i] == 'x' || s[i] == 'o') && i + 1 < s.size() && s[i + 1] == '-'))) {
    back_head = true;
    i++;
  }
  const size_t op_at = i;
  while (i < s.size() && (s[i] == '-' || s[i] == '=' || s[i] == '.')) i++;
  if (i == op_at || i - op_at < 2) {
    i = start;
    return false;
  }
  const std::string_view op = s.substr(op_at, i - op_at);
  e.style = op.find('.') != std::string_view::npos ? 1 : op.find('=') != std::string_view::npos ? 2 : 0;
  e.head_to = false;
  if (i < s.size() && (s[i] == '>' || ((s[i] == 'x' || s[i] == 'o') && (i + 1 == s.size() || !id_char(s[i + 1]))))) {
    e.head_to = true;
    i++;
  } else if (op == "--" || op == "==" || op == "-.") {
    // "-- label -->": the label runs to the closing half of the arrow.
    size_t close = std::string_view::npos;
    for (std::string_view c : {"-->", "---", "==>", "===", ".->", ".-"}) {
      const size_t k = s.find(c, i);
      if (k < close) close = k;
    }
    if (close != std::string_view::npos) {
      e.label = clean(s.substr(i, close - i));
      i = close;
      while (i < s.size() && (s[i] == '-' || s[i] == '=' || s[i] == '.')) i++;
      if (i < s.size() && s[i] == '>') { e.head_to = true; i++; }
    }
  }
  e.head_from = back_head;
  while (i < s.size() && s[i] == ' ') i++;
  if (i < s.size() && s[i] == '|') {
    const size_t close = s.find('|', i + 1);
    if (close != std::string_view::npos) {
      e.label = clean(s.substr(i + 1, close - i - 1));
      i = close + 1;
    }
  }
  return true;
}

bool parse_flow(const std::vector<std::string_view>& lines, Graph& g, bool state) {
  const std::string_view head = lines.front();
  g.lr = head.find("LR") != std::string_view::npos || head.find("RL") != std::string_view::npos;
  int depth = 0;  // subgraphs open
  // What the styling statements ask for, in order. They may come before what
  // they style, so they are applied at the end.
  std::map<std::string, Role, std::less<>> classes;
  std::vector<std::pair<std::string, std::string>> classed;  // id, class
  std::vector<std::pair<std::string, Role>> styles;          // id, colour
  std::vector<std::pair<int, Role>> link_styles;             // which edge (-1: all), colour
  // "a, b rest": calls f(name) for each, and returns the rest.
  const auto each_name = [](std::string_view s, auto f) {
    for (;;) {
      s = trim(s);
      const size_t end = std::min(s.find_first_of(", \t"), s.size());
      if (end) f(std::string(s.substr(0, end)));
      s = trim(s.substr(end));
      if (!s.starts_with(',')) return s;
      s.remove_prefix(1);
    }
  };
  const auto open = [&](std::string title, std::string_view id) {
    if (depth++ == 0) {
      g.clusters.push_back({std::move(title), std::string(id)});
      g.open_cluster = int(g.clusters.size()) - 1;
    }
  };
  const auto close = [&] {
    if (depth > 0 && --depth == 0) g.open_cluster = -1;
  };
  for (size_t li = 1; li < lines.size(); li++) {
    const std::string_view l = lines[li];
    if (!state && (l == "subgraph" || l.starts_with("subgraph "))) {
      // subgraph id, subgraph id [Title], subgraph "Title"
      std::string_view rest = trim(l.substr(8));
      std::string title(rest);
      if (const size_t b = rest.find('['); b != std::string_view::npos && rest.ends_with("]")) {
        title = clean(rest.substr(b + 1, rest.size() - b - 2));
        rest = trim(rest.substr(0, b));
      } else {
        title = clean(rest);
      }
      open(title, rest);
      continue;
    }
    if (!state && l == "end") {
      close();
      continue;
    }
    if (state && l.starts_with("state ") && l.ends_with("{")) {
      // A composite state: its states drawn inside a box named for it.
      std::string_view name = trim(l.substr(6, l.size() - 7)), id = name;
      if (const size_t as = name.find(" as "); as != std::string_view::npos) {
        id = trim(name.substr(as + 4));
        name = name.substr(0, as);
      }
      open(clean(name), id);
      continue;
    }
    if (state && l == "}") {
      close();
      continue;
    }
    const size_t word_end = std::min(l.find_first_of(" \t"), l.size());
    const std::string_view word = l.substr(0, word_end), args = l.substr(word_end);
    if (word == "classDef") {
      std::vector<std::string> names;
      const std::string_view css = each_name(args, [&](std::string n) { names.push_back(std::move(n)); });
      for (const auto& n : names) classes[n] = styled(css);
      continue;
    }
    if (word == "class") {
      std::vector<std::string> ids;
      const std::string_view cls = each_name(args, [&](std::string n) { ids.push_back(std::move(n)); });
      for (const auto& id : ids) classed.emplace_back(id, std::string(cls));
      continue;
    }
    if (word == "style") {
      std::vector<std::string> ids;
      const std::string_view css = each_name(args, [&](std::string n) { ids.push_back(std::move(n)); });
      for (const auto& id : ids) styles.emplace_back(id, styled(css));
      continue;
    }
    if (word == "linkStyle") {
      std::vector<int> which;
      std::string_view css = each_name(args, [&](const std::string& n) {
        which.push_back(n == "default" ? -1 : std::isdigit(uint8_t(n[0])) ? std::atoi(n.c_str()) : INT32_MAX);
      });
      if (css.starts_with("interpolate ")) css = each_name(css.substr(12), [](const std::string&) {});
      for (int k : which) link_styles.emplace_back(k, styled(css));
      continue;
    }
    if (l.starts_with("subgraph") || l == "end" || l.starts_with("click") || l.starts_with("direction") ||
        l.starts_with("note") || l.starts_with("accTitle") || l.starts_with("accDescr") || l == "}" || l == "--")
      continue;
    // "S:::class": the id, its class kept in `cls`.
    std::string_view cls;
    const auto take_class = [&cls](std::string_view s) {
      const size_t at = s.find(":::");
      if (at != std::string_view::npos) cls = trim(s.substr(at + 3)), s = s.substr(0, at);
      return trim(s);
    };
    if (state && l.starts_with("state ")) {
      // state "Long name" as S, or state S { … }
      std::string_view rest = trim(l.substr(6));
      if (rest.ends_with("{")) rest = trim(rest.substr(0, rest.size() - 1));
      const size_t as = rest.find(" as ");
      if (as != std::string_view::npos) {
        const int n = g.node(std::string(take_class(rest.substr(as + 4))));
        if (!cls.empty()) g.nodes[size_t(n)].cls = cls;
        g.nodes[size_t(n)].label = clean(rest.substr(0, as));
        g.nodes[size_t(n)].shape = '(';
      }
      continue;
    }
    // A state diagram's "A : description" names a state.
    if (state && l.find("-->") == std::string_view::npos) {
      const size_t colon = single_colon(l, 0);
      if (colon == std::string_view::npos && !id_char(l[0])) continue;
      Node& nd = g.nodes[size_t(g.node(std::string(take_class(l.substr(0, colon)))))];
      if (colon != std::string_view::npos) nd.label = clean(l.substr(colon + 1));
      if (!cls.empty()) nd.cls = cls;
      nd.shape = '(';
      continue;
    }
    std::string_view rest = l;
    std::string state_label;
    if (state) {
      const size_t colon = single_colon(l, l.find("-->"));
      if (colon != std::string_view::npos) {
        state_label = clean(l.substr(colon + 1));
        rest = trim(l.substr(0, colon));
      }
    }
    size_t i = 0;
    const auto read_group = [&](bool target) {
      std::vector<int> out;
      for (;;) {
        const int n = read_node(g, rest, i, state, target);
        if (n < 0) break;
        if (state && g.nodes[size_t(n)].id.substr(0, 3) != "[*]") g.nodes[size_t(n)].shape = '(';
        out.push_back(n);
        while (i < rest.size() && rest[i] == ' ') i++;
        if (i < rest.size() && rest[i] == '&') { i++; continue; }
        break;
      }
      return out;
    };
    std::vector<int> from = read_group(false);
    if (from.empty()) continue;
    for (;;) {
      Edge e{};
      if (!read_edge(rest, i, e)) break;
      std::vector<int> to = read_group(true);
      if (to.empty()) break;
      if (!state_label.empty()) e.label = state_label;
      for (int a : from)
        for (int b : to) {
          Edge x = e;
          x.from = a;
          x.to = b;
          g.edges.push_back(x);
        }
      from = to;
    }
  }

  // A class is the colour its definition asks for, or the one it is named
  // for: A:::danger needs no classDef. A class statement is over `:::`, and a
  // style over both.
  const auto class_role = [&](std::string_view name) {
    const auto it = classes.find(name);
    return it != classes.end() && it->second ? it->second : chart::role_named(name);
  };
  const auto colour = [&](const std::string& id, Role r) {
    if (!r) return;
    if (const auto it = g.index.find(id); it != g.index.end()) g.nodes[size_t(it->second)].role = r;
    for (Cluster& c : g.clusters)
      if (c.id == id) c.role = r;
    for (Edge& e : g.edges)
      if (e.id == id) e.role = r;
  };
  const auto every = classes.find("default");
  for (Node& nd : g.nodes) {
    if (every != classes.end()) nd.role = every->second;
    if (const Role r = class_role(nd.cls)) nd.role = r;
  }
  for (const bool all : {true, false})
    for (const auto& [k, r] : link_styles)
      for (size_t e = 0; r && e < g.edges.size(); e++)
        if (all ? k == -1 : k == int(e)) g.edges[e].role = r;
  for (const auto& [id, name] : classed) colour(id, class_role(name));
  for (const auto& [id, r] : styles) colour(id, r);
  return !g.nodes.empty() && g.nodes.size() <= 150 && g.edges.size() <= 400;
}

using Layers = std::vector<std::vector<int>>;

// A sweep can undo the improvement of the previous one. Keep the best
// ordering seen, measured by actual inversions between consecutive layers.
// Edges sharing a node don't cross. On ties prefer shorter connections.
void order_layers(Graph& g, Layers& by_layer, const Layers& up, const Layers& down) {
  const int layers = int(by_layer.size());
  const auto order = [&](int v) -> int& { return g.nodes[size_t(v)].order; };
  const auto number = [&](const std::vector<int>& layer) {
    for (size_t i = 0; i < layer.size(); i++) order(layer[i]) = int(i);
  };
  const auto group = [&](std::vector<int>& layer) {
    if (g.clusters.empty()) return;
    // Keep members of a subgraph together at their mean position.
    std::map<int, std::pair<int, int>> mean;
    for (size_t i = 0; i < layer.size(); i++) {
      const int c = g.nodes[size_t(layer[i])].cluster;
      if (c >= 0) mean[c].first += int(i), mean[c].second++;
    }
    number(layer);
    const auto key = [&](int v) {
      const int c = g.nodes[size_t(v)].cluster;
      return std::pair{c < 0 ? double(order(v)) : double(mean[c].first) / mean[c].second, c};
    };
    std::stable_sort(layer.begin(), layer.end(), [&](int a, int b) { return key(a) < key(b); });
  };
  for (auto& layer : by_layer) {
    group(layer);
    number(layer);
  }

  const auto inversions = [&](int a, int b, const Layers& side) {
    int count = 0;
    for (int x : side[size_t(a)])
      for (int y : side[size_t(b)]) count += order(x) > order(y);
    return count;
  };
  const auto score = [&] {
    int crossings = 0, span = 0;
    for (int l = 0; l + 1 < layers; l++) {
      const auto& layer = by_layer[size_t(l)];
      const int next = int(by_layer[size_t(l + 1)].size());
      for (size_t i = 0; i < layer.size(); i++) {
        const int a = layer[i];
        for (size_t j = i + 1; j < layer.size(); j++) crossings += inversions(a, layer[j], down);
        for (int b : down[size_t(a)])
          span += std::abs((2 * order(a) + 1) * next - (2 * order(b) + 1) * int(layer.size()));
      }
    }
    return std::pair{crossings, span};
  };

  Layers best = by_layer, previous;
  auto least = score();
  std::vector<std::pair<double, int>> key(g.nodes.size());
  for (int sweep = 0; sweep < 8 && least.first; sweep++) {
    const bool dn = sweep % 2 == 0;
    if (dn) previous = by_layer;
    for (int l = dn ? 1 : layers - 2; dn ? l < layers : l >= 0; l += dn ? 1 : -1) {
      auto& layer = by_layer[size_t(l)];
      if (layer.size() < 2) continue;
      for (int v : layer) {
        const auto& nb = (dn ? up : down)[size_t(v)];
        double sum = 0;
        int first = INT32_MAX;
        for (int o : nb) sum += order(o), first = std::min(first, order(o));
        key[size_t(v)] = {nb.empty() ? order(v) : sum / double(nb.size()), first};
      }
      std::stable_sort(layer.begin(), layer.end(), [&](int a, int b) { return key[size_t(a)] < key[size_t(b)]; });
      group(layer);
      number(layer);
    }

    // Try inserting a node at each position in its group. A single
    // adjacent swap may be neutral even when moving two places helps.
    // Only the edges of the pair changing order affect the cost.
    for (auto& layer : by_layer) {
      if (layer.size() < 2) continue;
      const auto original = layer;
      for (int v : original) {
        const int from = order(v);
        int target = from, gain = 0;
        for (int step : {-1, 1}) {
          int delta = 0;
          for (int i = from + step; i >= 0 && i < int(layer.size()); i += step) {
            const int w = layer[size_t(i)];
            if (g.nodes[size_t(v)].cluster != g.nodes[size_t(w)].cluster) break;
            delta += step * (inversions(v, w, up) + inversions(v, w, down) -
                             inversions(w, v, up) - inversions(w, v, down));
            if (delta > gain) gain = delta, target = i;
          }
        }
        if (target == from) continue;
        layer.erase(layer.begin() + from);
        layer.insert(layer.begin() + target, v);
        number(layer);
      }
    }
    if (!dn && previous == by_layer) break;
    const auto cost = score();
    if (cost < least) least = cost, best = by_layer;
  }
  by_layer = std::move(best);
  for (const auto& layer : by_layer) number(layer);
}

// Allocate ports in the order of the opposite endpoints. A fork shares a
// stem. Sharing a drop as well is safe only when every input goes to every
// output (A & B --> C & D). Labels always get a drop of their own.
void make_ports(Graph& g) {
  for (bool outgoing : {true, false}) {
    std::vector<std::vector<size_t>> incident(g.nodes.size());
    for (size_t k = 0; k < g.edges.size(); k++) {
      const Edge& e = g.edges[k];
      incident[size_t(outgoing ? e.from : e.to)].push_back(k);
    }
    const auto other = [outgoing](const Edge& e) { return outgoing ? e.to : e.from; };
    const auto key = [&](size_t k) {
      const Edge& e = g.edges[k];
      return std::pair{g.nodes[size_t(other(e))].order, e.rev};
    };
    const auto share = [&](const Edge& a, const Edge& b) {
      if (other(a) == other(b) || a.rev != b.rev || a.style != b.style || a.role != b.role) return false;
      if (outgoing) return a.head_from == b.head_from;
      if (a.head_to != b.head_to || !a.label.empty() || !b.label.empty()) return false;
      const auto &x = g.start(a).edges, &y = g.start(b).edges;
      if (x.size() == 1 && y.size() == 1) return true;
      const Node &u = g.nodes[size_t(a.from)], &v = g.nodes[size_t(b.from)];
      if (u.out.size() != 1 || v.out.size() != 1 || u.order + 1 != v.order || x.size() != y.size()) return false;
      for (size_t i = 0; i < x.size(); i++) {
        const Edge &p = g.edges[x[i]], &q = g.edges[y[i]];
        if (p.to != q.to || p.head_to != q.head_to || !p.label.empty() || !q.label.empty()) return false;
      }
      return true;
    };
    for (size_t v = 0; v < incident.size(); v++) {
      auto& ports = outgoing ? g.nodes[v].out : g.nodes[v].in;
      auto& edges = incident[v];
      std::stable_sort(edges.begin(), edges.end(), [&](size_t a, size_t b) { return key(a) < key(b); });
      for (size_t k : edges) {
        Edge& e = g.edges[k];
        if (ports.empty() || !share(g.edges[ports.back().edges.back()], e)) ports.emplace_back();
        ports.back().edges.push_back(k);
        (outgoing ? e.out : e.in) = ports.size() - 1;
      }
    }
  }
}

// Plan the labels before placing the boxes. In a vertical drawing each
// drop has a side for its label. Reserve that interval even when it extends
// past the box, so another drop or label can never pass through it.
int separation(const Port& a, const Port& b, int spacing) {
  return std::max(spacing, a.right + b.left + (a.right || b.left ? 2 : 1));
}

void size_ports(Node& nd, int spacing) {
  for (auto* ports : {&nd.in, &nd.out}) {
    for (size_t i = 1; i < ports->size(); i++) {
      const Port& prev = (*ports)[i - 1];
      Port& p = (*ports)[i];
      p.u = prev.u + separation(prev, p, spacing);
    }
    if (!ports->empty()) nd.ulen = std::max(nd.ulen, ports->back().u + 3);
  }
  for (auto* ports : {&nd.in, &nd.out}) {
    if (ports->empty()) continue;
    const int spare = nd.ulen - 3 - ports->back().u;
    for (int i = 0; i < int(ports->size()); i++)
      (*ports)[size_t(i)].u += 1 + spare * (2 * i + 1) / (2 * int(ports->size()));
  }
  if (!nd.in.empty()) {
    nd.before = std::max(0, nd.in.front().left - nd.in.front().u);
    nd.after = std::max(0, nd.in.back().u + nd.in.back().right + 1 - nd.ulen);
  }
}

void place_ports(Graph& g, int spacing) {
  for (Node& nd : g.nodes) {
    for (Port& p : nd.in) p.u += nd.u;
    for (Port& p : nd.out) p.u += nd.u;
  }
  // An unshared connection may slide along the face of its box to meet
  // the other end exactly, without moving a fork or reordering the ports.
  const auto slide = [spacing](Node& n, std::vector<Port>& ports, size_t i, int u) {
    Port& p = ports[i];
    if (p.edges.size() > 1 || u <= n.u || u >= n.u + n.ulen - 1) return false;
    if (ports.size() == 1 && std::abs(u - p.u) > std::max(1, n.ulen / 4)) return false;
    if (i ? u < ports[i - 1].u + separation(ports[i - 1], p, spacing) : u - p.left < n.u - n.before) return false;
    if (i + 1 < ports.size() ? u > ports[i + 1].u - separation(p, ports[i + 1], spacing)
                             : u + p.right >= n.u + n.ulen + n.after) return false;
    p.u = u;
    return true;
  };
  for (const Edge& e : g.edges) {
    Node &a = g.nodes[size_t(e.from)], &b = g.nodes[size_t(e.to)];
    if (!slide(b, b.in, e.in, g.start(e).u)) slide(a, a.out, e.out, g.end(e).u);
  }
}

// A bend, fork or join takes one lane across the gap. If a goes above b,
// a's horizontal bar crosses b's stems and b's bar crosses a's drops.
// Choose the cheaper order, strongly preferring to avoid superimposed
// stems and drops. Non-overlapping bars can use the same lane.
int route_gap(Graph& g, const std::vector<int>& layer, int& width) {
  struct Bar {
    std::vector<size_t> edges;
    std::vector<int> stems, drops;
    int lo = INT32_MAX, hi = INT32_MIN;
    int lane = -1;
    bool overlaps(const Bar& b) const { return lo <= b.hi + 1 && b.lo <= hi + 1; }
    int cuts(int u) const { return lo < u && u < hi; }
    int before(const Bar& b) const {
      // Sharing a column would hide a connection and require a detour.
      constexpr int kOverlapPenalty = 10000;
      int cost = 0;
      for (int u : drops) {
        cost += b.cuts(u);
        for (int v : b.stems)
          if (u == v) cost += kOverlapPenalty;
      }
      for (int u : b.stems) cost += cuts(u);
      return cost;
    }
  };
  std::vector<Bar> bars;
  for (int v : layer) {
    for (const Port& start : g.nodes[size_t(v)].out) {
      const size_t first = start.edges.front();
      const Port& end = g.end(g.edges[first]);
      if (end.edges.front() != first) continue;
      Bar bar;
      for (size_t k : end.edges) {
        const Port& p = g.start(g.edges[k]);
        bar.stems.push_back(p.u);
        bar.edges.insert(bar.edges.end(), p.edges.begin(), p.edges.end());
      }
      for (size_t k : start.edges) bar.drops.push_back(g.end(g.edges[k]).u);
      bar.lo = std::min(bar.stems.front(), bar.drops.front());
      bar.hi = std::max(bar.stems.back(), bar.drops.back());
      if (bar.lo != bar.hi) bars.push_back(std::move(bar));
    }
  }
  if (bars.empty()) return 0;
  const size_t n = bars.size();
  std::vector<int> penalty(n);
  const auto excess = [](const Bar& a, const Bar& b) {
    return a.overlaps(b) ? std::max(0, a.before(b) - b.before(a)) : 0;
  };
  for (size_t i = 0; i < n; i++)
    for (size_t j = 0; j < n; j++)
      if (i != j) penalty[i] += excess(bars[i], bars[j]);

  // If two bars each need to be above the other, there is no safe order.
  // Take the blocked drop down a free column, returning to the port in
  // one last lane. Include straight lines when reserving columns.
  std::vector<bool> used(size_t(width), false), waiting(size_t(width), false);
  for (int v : layer) {
    for (const Port& p : g.nodes[size_t(v)].out) {
      used[size_t(p.u)] = waiting[size_t(p.u)] = true;
      for (size_t k : p.edges) used[size_t(g.end(g.edges[k]).u)] = true;
    }
  }
  std::vector<Port*> detours;
  int lanes = 0;
  for (size_t placed = 0; placed < n; placed++) {
    // Place the next bar with the least extra crossings, then remove its
    // cost from the ones still to come. This also handles cyclic preferences.
    const size_t at = size_t(std::min_element(penalty.begin(), penalty.end()) - penalty.begin());
    Bar& bar = bars[at];
    penalty[at] = INT32_MAX;
    for (int u : bar.stems) waiting[size_t(u)] = false;
    for (size_t i = 0; i < n; i++)
      if (i != at && bars[i].lane < 0) penalty[i] -= excess(bars[i], bar);
    for (size_t k : bar.edges) {
      Port& p = g.end(g.edges[k]);
      if (!waiting[size_t(p.u)] || p.via >= 0) continue;
      for (int d = 1; p.via < 0; d++) {
        if (p.u >= d && !used[size_t(p.u - d)]) p.via = p.u - d;
        else if (p.u + d == width || !used[size_t(p.u + d)]) p.via = p.u + d;
      }
      if (p.via == width) {
        used.push_back(true);
        width++;
      } else {
        used[size_t(p.via)] = true;
      }
      bar.lo = std::min(bar.lo, p.via);
      bar.hi = std::max(bar.hi, p.via);
      detours.push_back(&p);
    }
    bar.lane = 0;
    for (size_t i = 0; i < n; i++) {
      if (i == at) continue;
      const Bar& other = bars[i];
      if (other.lane >= 0 && bar.overlaps(other)) bar.lane = std::max(bar.lane, other.lane + 1);
    }
    for (size_t k : bar.edges) g.edges[k].lane = bar.lane;
    lanes = std::max(lanes, bar.lane + 1);
  }
  for (Port* p : detours) p->return_lane = lanes++;
  return lanes;
}

// Do the work independent of the drawing width just once, even when
// the chat is narrow enough that we have to try both orientations.
bool layer_flow(Graph& g, Layers& by_layer) {
  const int n0 = int(g.nodes.size());
  for (Node& nd : g.nodes) nd.lines = wrap(nd.label, kWrap);
  // A self-loop sits inside its node, so a nearby box or stem cannot hide it.
  std::erase_if(g.edges, [&](const Edge& e) {
    if (e.from != e.to) return false;
    auto& lines = g.nodes[size_t(e.from)].lines;
    for (const auto& line : wrap("↺ " + e.label, kWrap)) lines.push_back(line);
    return true;
  });

  // Cycles: an edge back to a node still on the depth-first path turns around.
  {
    std::vector<std::vector<int>> out(static_cast<size_t>(n0));
    for (size_t k = 0; k < g.edges.size(); k++) out[size_t(g.edges[k].from)].push_back(int(k));
    std::vector<int> mark(static_cast<size_t>(n0), 0);
    std::vector<int> back;
    const std::function<void(int)> dfs = [&](int v) {
      mark[size_t(v)] = 1;
      for (int k : out[size_t(v)]) {
        const int t = g.edges[size_t(k)].to;
        if (mark[size_t(t)] == 1) back.push_back(k);
        else if (mark[size_t(t)] == 0) dfs(t);
      }
      mark[size_t(v)] = 2;
    };
    for (int v = 0; v < n0; v++)
      if (!mark[size_t(v)]) dfs(v);
    for (int k : back) {
      Edge& e = g.edges[size_t(k)];
      std::swap(e.from, e.to);
      std::swap(e.head_to, e.head_from);
      e.rev = true;
    }
  }

  // Layers by longest path, in topological order; then a source with only
  // far-off children moves down next to them.
  {
    std::vector<int> indeg(static_cast<size_t>(n0), 0), topo;
    for (const Edge& e : g.edges) indeg[size_t(e.to)]++;
    std::vector<int> left = indeg;
    for (int v = 0; v < n0; v++)
      if (!left[size_t(v)]) topo.push_back(v);
    for (size_t k = 0; k < topo.size(); k++)
      for (const Edge& e : g.edges)
        if (e.from == topo[k] && --left[size_t(e.to)] == 0) topo.push_back(e.to);
    if (int(topo.size()) != n0) return false;  // cannot happen once cycles are turned
    for (int v : topo)
      for (const Edge& e : g.edges)
        if (e.from == v) g.nodes[size_t(e.to)].layer = std::max(g.nodes[size_t(e.to)].layer, g.nodes[size_t(v)].layer + 1);
    for (auto it = topo.rbegin(); it != topo.rend(); ++it) {
      if (indeg[size_t(*it)]) continue;
      int lowest = INT32_MAX;
      for (const Edge& e : g.edges)
        if (e.from == *it) lowest = std::min(lowest, g.nodes[size_t(e.to)].layer);
      if (lowest != INT32_MAX) g.nodes[size_t(*it)].layer = lowest - 1;
    }
  }

  // Edges longer than one layer pass through stand-ins.
  {
    std::vector<Edge> edges;
    for (const Edge& e : g.edges) {
      const int span = g.nodes[size_t(e.to)].layer - g.nodes[size_t(e.from)].layer;
      if (span <= 1) {
        edges.push_back(e);
        continue;
      }
      if (g.nodes.size() > 3000) return false;
      int prev = e.from;
      for (int L = g.nodes[size_t(e.from)].layer + 1; L < g.nodes[size_t(e.to)].layer; L++) {
        Node d;
        d.dummy = true;
        d.layer = L;
        if (g.nodes[size_t(e.from)].cluster == g.nodes[size_t(e.to)].cluster) d.cluster = g.nodes[size_t(e.from)].cluster;
        g.nodes.push_back(d);
        Edge part = e;
        part.from = prev;
        part.to = int(g.nodes.size()) - 1;
        part.head_to = false;
        if (prev != e.from) part.head_from = false;
        part.label.clear();
        edges.push_back(part);
        prev = part.to;
      }
      Edge last = e;
      last.from = prev;
      last.head_from = false;
      edges.push_back(last);
    }
    g.edges = std::move(edges);
  }
  const int N = int(g.nodes.size());
  int layers = 0;
  for (const Node& nd : g.nodes) layers = std::max(layers, nd.layer + 1);
  by_layer.resize(size_t(layers));
  for (int v = 0; v < N; v++) by_layer[size_t(g.nodes[size_t(v)].layer)].push_back(v);
  std::vector<std::vector<int>> up(static_cast<size_t>(N)), down(static_cast<size_t>(N));
  for (const Edge& e : g.edges) {
    down[size_t(e.from)].push_back(e.to);
    up[size_t(e.to)].push_back(e.from);
  }

  order_layers(g, by_layer, up, down);
  make_ports(g);
  return true;
}

// Place the nodes near their neighbours, or pack them tightly on a narrow
// screen. Each attempt starts with the same ordering and port assignments.
bool layout_flow(Graph g, const Layers& by_layer, int cols, bool compact, Grid& grid) {
  const bool lr = g.lr;
  const int layers = int(by_layer.size());
  const int spacing = compact ? 1 : 2;
  for (Node& nd : g.nodes) {
    if (nd.dummy) continue;
    const int tw = std::max(1, widest(nd.lines)) + 4, th = int(nd.lines.size()) + 2;
    nd.ulen = lr ? th : tw;
    nd.vlen = lr ? tw : th;
    if (!lr) {
      for (size_t i = 0; i < nd.in.size(); i++) {
        Port& p = nd.in[i];
        const Edge& e = g.edges[p.edges.front()];
        if (e.label.empty()) continue;
        p.label = wrap(e.label, compact ? std::max(6, std::min(kWrap / 2, cols / 2)) : kWrap);
        const auto& fork = g.start(e).edges;
        const bool left = nd.in.size() > 1 ? i < nd.in.size() / 2 :
                          fork.size() > 1 ? nd.order < g.nodes[size_t(g.edges[fork[fork.size() / 2]].to)].order :
                          nd.order < int(by_layer[size_t(nd.layer)].size() / 2);
        (left ? p.left : p.right) = widest(p.label) + 1;
      }
    }
    size_ports(nd, spacing);
  }
  // A subgraph's box stands `margin` from its members; neighbours outside
  // it keep their distance from the box.
  const int margin = lr ? 1 : 2;
  const auto gap_between = [&](int a, int b) {
    const Node &na = g.nodes[size_t(a)], &nb = g.nodes[size_t(b)];
    const bool real = !na.dummy && !nb.dummy;
    int gap = lr ? 1 : real ? 3 : 2;
    if (na.cluster != nb.cluster) gap += (na.cluster >= 0 ? margin + 1 : 0) + (nb.cluster >= 0 ? margin + 1 : 0);
    return std::max(gap, na.after + nb.before + 1);
  };

  // Places along u: packed, then (unless compact) pulled towards the centres
  // of the neighbours, keeping order and spacing.
  for (auto& L : by_layer) {
    int u = 0;
    for (size_t i = 0; i < L.size(); i++) {
      if (i) u += gap_between(L[i - 1], L[i]);
      g.nodes[size_t(L[i])].u = u;
      u += g.nodes[size_t(L[i])].ulen;
    }
  }
  if (!compact) {
    // Layers start centred on the widest.
    int widest_layer = 0;
    for (auto& L : by_layer)
      if (!L.empty()) widest_layer = std::max(widest_layer, g.nodes[size_t(L.back())].u + g.nodes[size_t(L.back())].ulen);
    for (auto& L : by_layer) {
      if (L.empty()) continue;
      const int shift = (widest_layer - (g.nodes[size_t(L.back())].u + g.nodes[size_t(L.back())].ulen)) / 2;
      for (int v : L) g.nodes[size_t(v)].u += shift;
    }
    // Align the actual ports. Averaging box centres instead makes a chain
    // drift sideways by a cell at each change between odd and even widths.
    const auto aligned = [&](const Node& nd, bool dn) {
      int sum = 0, count = 0, best = -1;
      for (const Port& port : dn ? nd.in : nd.out) {
        for (size_t k : port.edges) {
          const Edge& e = g.edges[k];
          const Node& other = g.nodes[size_t(dn ? e.from : e.to)];
          // Keep the main path straight and a subgraph's members together.
          const int priority = 2 * (nd.cluster >= 0 && nd.cluster == other.cluster) + !e.rev;
          if (priority < best) continue;
          if (priority > best) sum = count = 0, best = priority;
          sum += other.u + (dn ? g.start(e) : g.end(e)).u - port.u;
          count++;
        }
      }
      return count ? double(sum) / count : double(nd.u);
    };
    for (int iter = 0; iter < 6; iter++) {
      const bool dn = iter % 2 == 0;
      for (int Li = dn ? 1 : layers - 2; dn ? Li < layers : Li >= 0; Li += dn ? 1 : -1) {
        auto& L = by_layer[size_t(Li)];
        const size_t m = L.size();
        std::vector<double> want(m), a(m), b(m);
        for (size_t i = 0; i < m; i++) want[i] = aligned(g.nodes[size_t(L[i])], dn);
        for (size_t i = 0; i < m; i++)
          a[i] = i ? std::max(want[i], a[i - 1] + g.nodes[size_t(L[i - 1])].ulen + gap_between(L[i - 1], L[i])) : want[i];
        for (size_t i = m; i-- > 0;)
          b[i] = i + 1 < m ? std::min(want[i], b[i + 1] - g.nodes[size_t(L[i])].ulen - gap_between(L[i], L[i + 1])) : want[i];
        for (size_t i = 0; i < m; i++) g.nodes[size_t(L[i])].u = int(std::floor((a[i] + b[i]) / 2));
      }
    }
  }
  // A subgraph has one rectangular frame across several layers. Align its
  // rows in the space available to all of them, so an external edge can't
  // pull just the last member over the neighbouring subgraph.
  for (int c = 0; c < int(g.clusters.size()); c++) {
    struct Slice {
      const std::vector<int>& layer;
      size_t first, last;
      int width;
    };
    std::vector<Slice> slices;
    int lo = INT32_MIN, hi = INT32_MAX, width = 0, centres = 0;
    for (const auto& layer : by_layer) {
      size_t first = 0;
      while (first < layer.size() && g.nodes[size_t(layer[first])].cluster != c) first++;
      if (first == layer.size()) continue;
      size_t last = first;
      while (last + 1 < layer.size() && g.nodes[size_t(layer[last + 1])].cluster == c) last++;
      const Node &a = g.nodes[size_t(layer[first])], &b = g.nodes[size_t(layer[last])];
      const int span = b.u + b.ulen - a.u;
      width = std::max(width, span);
      centres += a.u + span / 2;
      slices.push_back({layer, first, last, span});
      if (first > 0) {
        const Node& prev = g.nodes[size_t(layer[first - 1])];
        lo = std::max(lo, prev.u + prev.ulen + gap_between(layer[first - 1], layer[first]));
      }
      if (last + 1 < layer.size())
        hi = std::min(hi, g.nodes[size_t(layer[last + 1])].u - gap_between(layer[last], layer[last + 1]));
    }
    if (slices.size() < 2 || lo > hi - width) continue;
    const int left = std::clamp(centres / int(slices.size()) - width / 2, lo, hi - width);
    for (const Slice& s : slices) {
      const int delta = left + (width - s.width) / 2 - g.nodes[size_t(s.layer[s.first])].u;
      for (size_t i = s.first; i <= s.last; i++) g.nodes[size_t(s.layer[i])].u += delta;
    }
  }
  {
    int lo = INT32_MAX;
    for (const Node& nd : g.nodes) lo = std::min(lo, nd.u - std::max(nd.before, nd.cluster >= 0 ? margin : 0));
    for (Node& nd : g.nodes) nd.u -= lo;
  }
  int U = 0;
  for (const Node& nd : g.nodes) U = std::max(U, nd.u + nd.ulen + std::max(nd.after, nd.cluster >= 0 ? margin : 0));

  if (!lr && U > cols) return false;
  place_ports(g, spacing);

  // Across layers: each layer as thick as its thickest node, then a gap with
  // a stem, lanes for bends, room for labels, and the arrow.
  std::vector<int> V(static_cast<size_t>(layers), g.clusters.empty() ? 0 : 1), T(static_cast<size_t>(layers), 1),
      lane0(static_cast<size_t>(layers), 0);
  for (const Node& nd : g.nodes)
    if (!nd.dummy) T[size_t(nd.layer)] = std::max(T[size_t(nd.layer)], nd.vlen);
  std::vector<int> room(size_t(layers), 0);
  for (const Edge& e : g.edges) {
    if (e.label.empty()) continue;
    int& space = room[size_t(g.nodes[size_t(e.from)].layer)];
    space = std::max(space, lr ? text::str_width(e.label) + 2 : int(g.end(e).label.size()));
  }
  for (size_t l = 0; l + 1 < by_layer.size(); l++) {
    const int lanes = route_gap(g, by_layer[l], U);
    const int stem = lr ? 2 : 1, arrow = lr ? 2 : 1;
    lane0[l] = V[l] + T[l] + stem;
    V[l + 1] = lane0[l] + lanes + room[l] + arrow;
  }
  const int Vend = V[size_t(layers - 1)] + T[size_t(layers - 1)] + (g.clusters.empty() ? 0 : 1);
  for (Node& nd : g.nodes) {
    const int L = nd.layer;
    if (nd.dummy) {
      nd.v = V[size_t(L)];
      nd.vlen = T[size_t(L)];
    } else {
      nd.v = lr ? V[size_t(L)] + (T[size_t(L)] - nd.vlen) / 2 : V[size_t(L)];
    }
  }

  if ((lr ? Vend : U) > cols) return false;
  grid.resize(lr ? Vend : U, lr ? U : Vend);

  // In screen terms: L runs across layers, O along one.
  const auto Lline = [&](int u, int v0, int v1, const Edge& e) {
    lr ? grid.hline(v0, v1, u, e.style, e.role) : grid.vline(u, v0, v1, e.style, e.role);
  };
  const auto Oline = [&](int u0, int u1, int v, const Edge& e) {
    lr ? grid.vline(v, u0, u1, e.style, e.role) : grid.hline(u0, u1, v, e.style, e.role);
  };
  const auto sx = [&](int u, int v) { return lr ? v : u; };
  const auto sy = [&](int u, int v) { return lr ? u : v; };

  const bool coloured = std::any_of(g.nodes.begin(), g.nodes.end(), [](const Node& nd) { return nd.role != 0; });
  for (const Node& nd : g.nodes)
    if (!nd.dummy)
      grid.box(sx(nd.u, nd.v), sy(nd.u, nd.v), lr ? nd.vlen : nd.ulen, lr ? nd.ulen : nd.vlen, nd.shape, nd.lines,
               nd.role, coloured);
  for (const Edge& e : g.edges) {
    const Node &a = g.nodes[size_t(e.from)], &b = g.nodes[size_t(e.to)];
    const int s0 = a.v + a.vlen, ar = b.v - 1;
    const Port &start = g.start(e), &end = g.end(e);
    if (start.u == end.u) {
      Lline(start.u, s0, ar, e);
    } else {
      const int base = lane0[size_t(a.layer)];
      int vl = base + e.lane;
      Lline(start.u, s0, vl, e);
      Oline(start.u, end.via < 0 ? end.u : end.via, vl, e);
      if (end.via >= 0) {
        Lline(end.via, vl, base + end.return_lane, e);
        vl = base + end.return_lane;
        Oline(end.via, end.u, vl, e);
      }
      Lline(end.u, vl, ar, e);
    }
    if (b.dummy) Lline(b.u, b.v - 1, b.v + b.vlen, e);
  }
  grid.finish();

  // The last lane is followed only by the labelled drops and arrows.
  for (const Edge& e : g.edges) {
    const Node &a = g.nodes[size_t(e.from)], &b = g.nodes[size_t(e.to)];
    const Port& p = g.end(e);
    const int ar = b.v - 1;
    const uint8_t line = with_role(kInkLine, e.role), label = with_role(kInkText, e.role);
    if (e.head_to) grid.put(sx(p.u, ar), sy(p.u, ar), lr ? U'▶' : U'▼', line);
    if (e.head_from) {
      const int u = g.start(e).u, v = a.v + a.vlen;
      grid.put(sx(u, v), sy(u, v), lr ? U'◀' : U'▲', line);
    }
    if (e.label.empty()) continue;
    if (lr) {
      grid.text(ar - 3 - text::str_width(e.label), p.u, " " + e.label + " ", label);
    } else {
      int y = ar - int(p.label.size());
      for (const std::string& text : p.label) {
        const int x = p.left ? p.u - text::str_width(text) - 1 : p.u + 2;
        grid.text(x, y++, text, label);
      }
    }
  }

  // Subgraph boxes, dashed, on the cells the drawing left blank: edges that
  // leave a subgraph pass through its border, and a label may sit on it. The title sits in the top edge.
  for (int c = 0; c < int(g.clusters.size()); c++) {
    int u0 = INT32_MAX, u1 = INT32_MIN, v0 = INT32_MAX, v1 = INT32_MIN;
    for (const Node& nd : g.nodes) {
      if (nd.cluster != c || nd.dummy) continue;
      u0 = std::min(u0, nd.u - margin);
      u1 = std::max(u1, nd.u + nd.ulen - 1 + margin);
      v0 = std::min(v0, nd.v - 1);
      v1 = std::max(v1, nd.v + nd.vlen);
    }
    if (u0 == INT32_MAX) continue;
    const int x0 = sx(u0, v0), y0 = sy(u0, v0), x1b = sx(u1, v1), y1b = sy(u1, v1);
    const uint8_t frame = with_role(kInkLine, g.clusters[size_t(c)].role);
    const uint8_t heading = with_role(kInkTitle, g.clusters[size_t(c)].role);
    const auto mark = [&](int x, int y, char32_t ch) {
      if (grid.blank(x, y)) grid.put(x, y, ch, frame);
    };
    for (int x = x0 + 1; x < x1b; x++) mark(x, y0, U'╌'), mark(x, y1b, U'╌');
    for (int y = y0 + 1; y < y1b; y++) mark(x0, y, U'╎'), mark(x1b, y, U'╎');
    mark(x0, y0, U'┌');
    mark(x1b, y0, U'┐');
    mark(x0, y1b, U'└');
    mark(x1b, y1b, U'┘');
    // Fit the title between arrows. Prefer the top edge, then the bottom,
    // and give up padding before shortening the title.
    const std::string& title = g.clusters[size_t(c)].title;
    if (title.empty()) continue;
    const int tw = text::str_width(title);
    const auto stretch = [&](int y, int* best_len) {
      int best_at = -1;
      *best_len = 0;
      for (int at = x0 + 1; at < x1b;) {
        if (grid.cp[grid.at(at, y)] != U'╌') { at++; continue; }
        int len = 0;
        while (at + len < x1b && grid.cp[grid.at(at + len, y)] == U'╌') len++;
        if (len >= tw + 2) { *best_len = len; return at; }
        if (len > *best_len) best_at = at, *best_len = len;
        at += len;
      }
      return best_at;
    };
    int top_len = 0, bottom_len = 0;
    const int top_at = stretch(y0, &top_len), bottom_at = stretch(y1b, &bottom_len);
    const bool top = top_len >= tw + 2 || top_len >= bottom_len;
    const int at = top ? top_at : bottom_at, len = top ? top_len : bottom_len, y = top ? y0 : y1b;
    if (at < 0) continue;
    if (len >= tw + 2) grid.text(at, y, " " + title + " ", heading);
    else if (len == tw + 1) grid.text(at, y, at == x0 + 1 ? title + " " : " " + title, heading);
    else if (len == tw) grid.text(at, y, title, heading);
    else if (len >= 6) grid.text(at, y, " " + text::ellipsize(title, len - 2) + " ", heading);
  }
  return true;
}

// --- sequence diagrams --------------------------------------------------

bool draw_sequence(const std::vector<std::string_view>& lines, int cols, Grid& grid) {
  struct Msg {
    int a = -1, b = -1;
    std::string text;
    bool dashed = false, note = false, block = false;
    uint8_t role = 0;
  };
  // Blocks open, for `end` to close. A rect or a box draws no rule: it
  // colours the messages, or the participants, inside it.
  struct Open {
    bool rule = true;
    uint8_t rect = 0;  // the colour to go back to after it
  };
  std::vector<Open> open;
  uint8_t rect = 0, box = 0;
  const auto colour_of = [](std::string_view s) {
    s = trim(s);
    return uint8_t(chart::role_of(s.substr(0, s.starts_with("rgb") ? s.find(')') : s.find(' '))));
  };
  std::vector<std::string> names, labels;
  std::vector<uint8_t> roles;  // a participant's colour
  const auto who = [&](std::string_view id) {
    id = trim(id);
    for (size_t i = 0; i < names.size(); i++)
      if (names[i] == id) return int(i);
    names.emplace_back(id);
    labels.emplace_back(id);
    roles.push_back(box);
    return int(names.size()) - 1;
  };
  std::vector<Msg> msgs;
  for (size_t li = 1; li < lines.size(); li++) {
    const std::string_view l = lines[li];
    if (l.starts_with("participant ") || l.starts_with("actor ")) {
      std::string_view rest = trim(l.substr(l.find(' ') + 1));
      const size_t as = rest.find(" as ");
      const int i = who(as == std::string_view::npos ? rest : rest.substr(0, as));
      if (as != std::string_view::npos) labels[size_t(i)] = clean(rest.substr(as + 4));
      continue;
    }
    if (l.starts_with("autonumber") || l.starts_with("activate") || l.starts_with("deactivate") ||
        l.starts_with("title") || l.starts_with("create ") || l.starts_with("destroy "))
      continue;
    if (l == "box" || l.starts_with("box ")) {
      open.push_back({false, rect});
      box = colour_of(l.substr(3));
      continue;
    }
    bool block = false;
    for (std::string_view kw : {"loop", "alt", "else", "opt", "par", "and", "critical", "option", "break", "rect", "end"}) {
      if (l == kw || (l.starts_with(kw) && l.size() > kw.size() && l[kw.size()] == ' ')) {
        block = true;
        Msg m;
        m.block = true;
        if (kw == "rect") {
          open.push_back({false, rect});
          if (const uint8_t r = colour_of(l.substr(4))) rect = r;
          break;
        }
        if (kw == "end") {
          const Open was = open.empty() ? Open{true, rect} : open.back();
          if (!open.empty()) open.pop_back();
          rect = was.rect;
          box = 0;
          if (!was.rule) break;
        } else {
          if (kw != "else" && kw != "and" && kw != "option") open.push_back({true, rect});
          m.text = std::string(l);
        }
        msgs.push_back(m);
        break;
      }
    }
    if (block) continue;
    if (l.starts_with("Note ") || l.starts_with("note ")) {
      const size_t colon = l.find(':');
      if (colon == std::string_view::npos) continue;
      std::string_view where = trim(l.substr(5, colon - 5));
      for (std::string_view p : {"over ", "left of ", "right of "})
        if (where.starts_with(p)) where.remove_prefix(p.size());
      Msg m;
      m.note = true;
      const size_t comma = where.find(',');
      m.a = who(comma == std::string_view::npos ? where : where.substr(0, comma));
      m.b = comma == std::string_view::npos ? m.a : who(where.substr(comma + 1));
      m.text = clean(l.substr(colon + 1));
      m.role = rect;
      msgs.push_back(m);
      continue;
    }
    // A->>B: text, A-->>B, A->B, A-xB, A-)B
    static constexpr std::string_view kOps[] = {"-->>", "->>", "-->", "->", "--x", "-x", "--)", "-)"};
    for (std::string_view op : kOps) {
      const size_t k = l.find(op);
      if (k == std::string_view::npos || k == 0) continue;
      const size_t colon = l.find(':', k + op.size());
      Msg m;
      m.a = who(l.substr(0, k));
      std::string_view to = l.substr(k + op.size(), (colon == std::string_view::npos ? l.size() : colon) - k - op.size());
      while (!to.empty() && (to.front() == '+' || to.front() == '-')) to.remove_prefix(1);  // activation marks
      m.b = who(to);
      m.dashed = op.starts_with("--");
      m.text = colon == std::string_view::npos ? std::string() : clean(l.substr(colon + 1));
      m.role = rect;
      msgs.push_back(m);
      break;
    }
  }
  const int n = int(names.size());
  if (n == 0 || n > 12) return false;
  // Columns far enough apart for each message's text between them.
  std::vector<int> gap(static_cast<size_t>(std::max(0, n - 1)), 6);
  for (const Msg& m : msgs) {
    if (m.block || m.a == m.b || m.a < 0) continue;
    const int lo = std::min(m.a, m.b), hi = std::max(m.a, m.b);
    const int need = text::str_width(m.text) + 4;
    int have = 0;
    for (int i = lo; i < hi; i++) have += gap[size_t(i)];
    if (have < need)
      for (int i = lo; i < hi; i++) gap[size_t(i)] += (need - have + (hi - lo) - 1) / (hi - lo);
  }
  const auto half = [&](int i) { return (text::str_width(labels[size_t(i)]) + 4) / 2; };
  std::vector<int> x(static_cast<size_t>(n), 0);
  x[0] = half(0);
  for (int i = 1; i < n; i++) x[size_t(i)] = x[size_t(i - 1)] + std::max(gap[size_t(i - 1)], half(i) + half(i - 1) + 2);
  int W = x[size_t(n - 1)] + half(n - 1) + 1;
  for (const Msg& m : msgs) {
    if (m.a == m.b && m.a >= 0 && !m.note) W = std::max(W, x[size_t(m.a)] + 4 + text::str_width(m.text));
    if (m.block || m.note) W = std::max(W, text::str_width(m.text) + 4);
  }
  if (W > cols) return false;
  int H = 3;
  for (const Msg& m : msgs) H += m.block || m.note ? 1 : 2;
  grid.resize(W, H + 1);
  const bool coloured = std::any_of(roles.begin(), roles.end(), [](uint8_t r) { return r != 0; });
  for (int i = 0; i < n; i++) {
    const int bw = text::str_width(labels[size_t(i)]) + 4;
    grid.box(x[size_t(i)] - bw / 2, 0, bw, 3, '[', {labels[size_t(i)]}, roles[size_t(i)], coloured);
  }
  int y = 3;
  for (const Msg& m : msgs) {
    if (m.block) {
      // A loop, alt… opens with a dotted rule carrying its text; end closes it.
      for (int i = 0; i < W; i++) grid.put(i, y, U'┄', kInkLine);
      if (!m.text.empty()) grid.text(1, y, " " + m.text + " ", kInkTitle);
      y += 1;
      continue;
    }
    if (m.note) {
      const int cx = (x[size_t(m.a)] + x[size_t(m.b)]) / 2;
      const std::string t = "\xE2\x9F\xA6 " + m.text + " \xE2\x9F\xA7";  // ⟦ ⟧
      grid.text(std::clamp(cx - text::str_width(t) / 2, 0, std::max(0, W - text::str_width(t))), y, t, with_role(kInkTitle, m.role));
      y += 1;
      continue;
    }
    const int xa = x[size_t(m.a)], xb = x[size_t(m.b)];
    const uint8_t line = with_role(kInkLine, m.role), label = with_role(kInkText, m.role);
    if (m.a == m.b) {
      grid.text(xa + 2, y, "\xE2\x86\xBA " + m.text, label);  // ↺
      y += 2;
      continue;
    }
    const int lo = std::min(xa, xb), hi = std::max(xa, xb);
    grid.text(lo + (hi - lo + 1 - text::str_width(m.text)) / 2, y, m.text, label);
    grid.put(xa, y + 1, xb > xa ? U'├' : U'┤', line);
    for (int i = lo + 1; i < hi; i++) grid.put(i, y + 1, m.dashed ? U'┄' : U'─', line);
    grid.put(xb > xa ? xb - 1 : xb + 1, y + 1, xb > xa ? U'▶' : U'◀', line);
    y += 2;
  }
  // Lifelines under every participant, behind the messages that cross them.
  for (int i = 0; i < n; i++)
    for (int r = 3; r < H; r++)
      if (grid.blank(x[size_t(i)], r)) grid.put(x[size_t(i)], r, U'│', kInkLine);
  return true;
}

}  // namespace

bool draw(std::string_view src, int cols, chart::Figure& out) {
  const std::vector<std::string_view> lines = lines_of(src);
  if (lines.empty() || cols < 8) return false;
  const std::string_view head = lines.front();
  Grid grid;
  if (head.starts_with("graph") || head.starts_with("flowchart") || head.starts_with("stateDiagram")) {
    Graph g;
    const bool state = head.starts_with("stateDiagram");
    Layers layers;
    if (!parse_flow(lines, g, state) || !layer_flow(g, layers)) return false;
    // As written, then packed tight, then the other way round.
    bool ok = layout_flow(g, layers, cols, false, grid) || layout_flow(g, layers, cols, true, grid);
    if (!ok) {
      g.lr = !g.lr;
      ok = layout_flow(g, layers, cols, false, grid) || layout_flow(g, layers, cols, true, grid);
    }
    if (!ok) return false;
    grid.to_figure(out);
    return true;
  }
  if (head.starts_with("sequenceDiagram")) {
    if (!draw_sequence(lines, cols, grid)) return false;
    grid.to_figure(out);
    return true;
  }
  if (head.starts_with("pie")) {
    // A pie is drawn as the bar chart it is easier to read as.
    chart::Spec spec;
    spec.kind = chart::Spec::Kind::Bar;
    const size_t t = head.find("title");
    if (t != std::string_view::npos) spec.title = clean(head.substr(t + 5));
    chart::Series ser;
    for (size_t i = 1; i < lines.size(); i++) {
      const std::string_view l = lines[i];
      if (l.starts_with("title")) { spec.title = clean(l.substr(5)); continue; }
      const size_t colon = l.rfind(':');
      if (colon == std::string_view::npos) continue;
      spec.labels.push_back(clean(l.substr(0, colon)));
      ser.y.push_back(std::atof(std::string(trim(l.substr(colon + 1))).c_str()));
    }
    if (ser.y.empty()) return false;
    spec.series.push_back(ser);
    chart::figure(spec, src, cols, out);
    return true;
  }
  return false;
}

}  // namespace mico::diagram
