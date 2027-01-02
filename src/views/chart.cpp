#include "views/chart.h"

#include <sys/stat.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <sstream>

#include "base/json.h"
#include "base/text.h"

namespace mico::chart {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

double number(const js::Value& v) {
  if (v.type == js::Type::Number) {
    double d = kNaN;
    std::from_chars(v.raw.data(), v.raw.data() + v.raw.size(), d);
    return d;
  }
  // "1.5" as a string still plots; anything else is a gap.
  if (v.is_string()) {
    std::string s;
    js::unescape_append(v.body(), s);
    char* end = nullptr;
    const double d = strtod(s.c_str(), &end);
    return end && end != s.c_str() ? d : kNaN;
  }
  return kNaN;
}

std::string str(const js::Value& v) {
  std::string s;
  if (v.is_string()) js::unescape_append(v.body(), s);
  else s = std::string(v.raw);
  return s;
}

// Whether all of `s` is a number, and not only its start: "3" but not "3-layer"
// or "2024-01-05".
bool is_number(std::string_view s) {
  double d;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), d);
  return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

// Numbers into `nums`; strings, when every entry is one, into `labels`.
void values(const js::Value& arr, std::vector<double>& nums, std::vector<std::string>* labels) {
  bool all_strings = labels != nullptr;
  std::vector<std::string> strs;
  js::scan_array(arr.raw, [&](const js::Value& v) {
    nums.push_back(number(v));
    if (v.is_string()) strs.push_back(str(v));
    else all_strings = false;
    return nums.size() < 1000000;
  });
  if (all_strings && !std::all_of(strs.begin(), strs.end(), is_number)) {
    *labels = std::move(strs);
    nums.clear();
  }
}

// "danger", or an array of them.
std::vector<Role> colors(const js::Value& v) {
  std::vector<Role> out;
  if (v.is_string()) out.push_back(role_of(str(v)));
  else if (v.is_array())
    js::scan_array(v.raw, [&](const js::Value& e) { out.push_back(role_of(str(e))); return out.size() < 1000; });
  return out;
}

// Bars given numbers for x are named by them.
void name_bars(Spec& s) {
  if (s.kind != Spec::Kind::Bar || !s.labels.empty() || s.series.empty()) return;
  const auto& x = s.series.front().x;
  for (size_t i = 0; i < x.size() && i < 200; i++) s.labels.push_back(value_label(x[i]));
}

// The chart's own colours to its series: a lone one takes them all (a bar
// each), several take one each. A series that names its own keeps it.
void share_colors(Spec& s) {
  for (size_t k = 0; k < s.series.size(); k++) {
    auto& own = s.series[k].colors;
    if (!own.empty()) continue;
    if (s.series.size() == 1) own = s.colors;
    else if (k < s.colors.size()) own = {s.colors[k]};
  }
}

}  // namespace

uint8_t series_ink(const Spec& s, size_t k, size_t i) {
  const auto& c = s.series[k].colors;
  const Role r = c.size() == 1 ? c[0] : i < c.size() ? c[i] : kNoRole;
  return r ? kRoleInk[r] : uint8_t(kInkSeries + k % kSeriesColors);
}

double bar_value(const Series& s, size_t i) { return i < s.y.size() && std::isfinite(s.y[i]) ? s.y[i] : kNaN; }

BarRange bar_range(const Spec& s, size_t n) {
  BarRange r;
  for (const auto& ser : s.series)
    for (size_t i = 0; i < n && i < ser.y.size(); i++)
      if (std::isfinite(ser.y[i])) r.lo = std::min(r.lo, ser.y[i]), r.hi = std::max(r.hi, ser.y[i]);
  return r;
}

double XAxis::at(double v) const {
  if (!log) return v;
  return v > 0 ? base == 2 ? std::log2(v) : std::log10(v) : kNaN;
}

double XAxis::value(double at) const { return log ? std::pow(double(base), at) : at; }

std::string XAxis::label(double at) const {
  if (names) {
    const long i = std::lround(at);
    return i >= 0 && size_t(i) < names->size() ? text::ellipsize((*names)[size_t(i)], 16) : std::string();
  }
  // Decades too small or large for a plain number: 1e-5.
  if (log && base == 10 && at == std::round(at) && (at < -3 || at >= 12)) return "1e" + std::to_string(int(at));
  return format_number(value(at));
}

XAxis x_axis(const Spec& s) {
  XAxis a;
  a.log = s.log_x;
  if (s.kind == Spec::Kind::Hist) return a;
  const bool numbered = std::any_of(s.series.begin(), s.series.end(), [](const Series& ser) { return !ser.x.empty(); });
  if (!numbered && !s.labels.empty()) {
    a.log = false;
    a.names = &s.labels;
  }
  if (!a.log || !numbered) return a;
  bool twos = true, several = false;
  double first = 0;
  for (const auto& ser : s.series) {
    twos &= !ser.x.empty();
    for (double x : ser.x) {
      if (!(x > 0) || !std::isfinite(x)) continue;
      int e;
      twos &= std::frexp(x, &e) == 0.5;
      several |= first > 0 && x != first;
      first = x;
    }
  }
  if (twos && several) a.base = 2;
  return a;
}

bool parse(std::string_view json, Spec& out, std::string* error) {
  out = Spec{};
  size_t a = json.find_first_not_of(" \t\r\n");
  if (a == std::string_view::npos || json[a] != '{') {
    if (error) *error = "a chart is a JSON object";
    return false;
  }
  js::Value x{}, y{}, series{}, labels{}, subplots{};
  bool ok = js::scan_object(json.substr(a), [&](std::string_view k, const js::Value& v) {
    if (k == "type" || k == "kind") {
      const std::string t = str(v);
      if (t == "line") out.kind = Spec::Kind::Line;
      else if (t == "scatter") out.kind = Spec::Kind::Scatter;
      else if (t == "bar" || t == "barh") out.kind = Spec::Kind::Bar;
      else if (t == "hist" || t == "histogram") out.kind = Spec::Kind::Hist;
      else if (t == "spark" || t == "sparkline") out.kind = Spec::Kind::Spark;
      else if (t == "heatmap" || t == "heat") out.kind = Spec::Kind::Heatmap;
    } else if (k == "title") out.title = str(v);
    else if (k == "xlabel") out.xlabel = str(v);
    else if (k == "ylabel") out.ylabel = str(v);
    else if (k == "log_x" || k == "logx") out.log_x = v.is_true();
    else if (k == "log_y" || k == "logy") out.log_y = v.is_true();
    else if (k == "show_values") out.show_values = v.is_true();
    else if (k == "height") out.height = int(number(v));
    else if (k == "marker") {
      const std::string m = str(v);
      if (m == "line") out.marker = Spec::Marker::Line;
      else if (m == "block" || m == "blocks") out.marker = Spec::Marker::Block;
      else if (m == "braille" || m == "dots") out.marker = Spec::Marker::Braille;
    }
    else if (k == "file") out.file = str(v);
    else if (k == "font") {
      const std::string f = str(v);
      out.font = (f == "math" || f == "latex" || f == "serif" || f == "tex") ? Spec::Font::Math
                                                                           : Spec::Font::Terminal;
      out.font_set = true;
    }
    else if (k == "subplots" || k == "charts" || k == "panels") subplots = v;
    else if (k == "columns" || k == "cols") out.columns = int(number(v));
    else if (k == "x") x = v;
    else if (k == "y") y = v;
    else if (k == "series") series = v;
    else if (k == "color" || k == "colors") out.colors = colors(v);
    else if (k == "labels" || k == "xlabels") labels = v;
    else if (k == "values" || k == "data") y = v;
    else if (k == "bins") out.bins = int(number(v));
    else if (k == "ylabels") {
      js::scan_array(v.raw, [&](const js::Value& e) { out.ylabels.push_back(str(e)); return out.ylabels.size() < 200; });
    } else if (k == "z") {
      js::scan_array(v.raw, [&](const js::Value& row) {
        std::vector<double> r;
        if (row.is_array()) values(row, r, nullptr);
        out.z.push_back(std::move(r));
        return out.z.size() < 200;
      });
    }
    return true;
  });
  if (!ok) {
    if (error) *error = "not valid JSON";
    return false;
  }
  if (!(out.height >= 3)) out.height = 12;
  out.height = std::min(out.height, 40);
  if (!(out.columns >= 0)) out.columns = 0;

  // A figure: its charts, each parsed as one. They take the figure's font
  // unless they name their own.
  if (subplots.is_array()) {
    std::string why;
    int i = 0;
    bool good = true;
    js::scan_array(subplots.raw, [&](const js::Value& v) {
      i++;
      Spec sub;
      if (!parse(v.raw, sub, &why)) {
        if (error) *error = "subplot " + std::to_string(i) + ": " + why;
        good = false;
        return false;
      }
      if (!sub.font_set) sub.font = out.font;
      out.subplots.push_back(std::move(sub));
      return out.subplots.size() < 12;
    });
    if (!good) return false;
    if (out.subplots.empty()) {
      if (error) *error = "\"subplots\" is empty";
      return false;
    }
    return true;
  }

  if (!out.file.empty()) {
    // Columns by name: "x": "step", "y": "loss" or ["loss", "val_loss"].
    if (x.is_string()) out.xcol = str(x);
    if (y.is_string()) out.ycols.push_back(str(y));
    else if (y.is_array())
      js::scan_array(y.raw, [&](const js::Value& v) { out.ycols.push_back(str(v)); return true; });
    if (out.ycols.empty() && out.kind != Spec::Kind::Heatmap) {  // a heatmap takes every column
      if (error) *error = "a chart from a file needs \"y\": the column(s) to plot";
      return false;
    }
    return true;
  }

  std::vector<double> xs;
  if (labels.is_array()) {
    js::scan_array(labels.raw, [&](const js::Value& v) { out.labels.push_back(str(v)); return true; });
  }
  if (x.is_array()) values(x, xs, &out.labels);
  if (series.is_array()) {
    js::scan_array(series.raw, [&](const js::Value& sv) {
      Series s;
      if (sv.is_array()) {
        values(sv, s.y, nullptr);
      } else if (sv.is_object()) {
        js::scan_object(sv.raw, [&](std::string_view k, const js::Value& v) {
          if (k == "name" || k == "label") s.name = str(v);
          else if (k == "y" || k == "values" || k == "data") values(v, s.y, nullptr);
          else if (k == "x") values(v, s.x, nullptr);
          else if (k == "color" || k == "colors") s.colors = colors(v);
          return true;
        });
      }
      if (s.x.empty()) s.x = xs;
      if (!s.y.empty()) out.series.push_back(std::move(s));
      return out.series.size() < 16;
    });
  } else if (y.is_array()) {
    Series s;
    values(y, s.y, nullptr);
    s.x = xs;
    if (!s.y.empty()) out.series.push_back(std::move(s));
  }
  share_colors(out);
  name_bars(out);
  if (out.kind == Spec::Kind::Heatmap) {
    if (out.z.empty() || out.z.front().empty()) {
      if (error) *error = "a heatmap needs \"z\": rows of values";
      return false;
    }
    return true;
  }
  if (out.series.empty()) {
    if (error) *error = "a chart needs data: \"y\" or \"series\"";
    return false;
  }
  return true;
}

Spec binned(const Spec& s) {
  if (s.kind != Spec::Kind::Hist || s.series.empty()) return s;
  Spec out = s;
  // Along the axis, so bins on a log one are as wide as each other.
  const XAxis axis = x_axis(s);
  std::vector<double> v;
  for (const auto& ser : s.series)
    for (double y : ser.y)
      if (const double x = axis.at(y); std::isfinite(x)) v.push_back(x);
  out.series.assign(1, Series{});
  out.series[0].name = s.series[0].name;
  out.series[0].colors = s.series[0].colors;
  if (v.empty()) return out;
  const auto [lo_it, hi_it] = std::minmax_element(v.begin(), v.end());
  double lo = *lo_it, hi = *hi_it;
  // All one value: room on either side of it, and more for one so large that
  // half is lost in its rounding.
  if (hi == lo) {
    const double room = std::max(0.5, std::fabs(lo) * 1e-6);
    lo -= room, hi += room;
  }
  // Square-root choice, kept to a readable number of columns.
  const int bins = s.bins > 0 ? std::min(s.bins, 200) : std::clamp(int(std::sqrt(double(v.size()))), 5, 30);
  out.bin0 = lo;
  out.binw = (hi - lo) / bins;
  std::vector<double> counts(size_t(bins), 0);
  for (double x : v) {
    const double at = (x - lo) / out.binw;
    counts[at > 0 ? size_t(std::min(at, double(bins - 1))) : 0] += 1;
  }
  for (int i = 0; i < bins; i++) {
    out.series[0].x.push_back(lo + (i + 0.5) * out.binw);
    out.series[0].y.push_back(counts[size_t(i)]);
  }
  return out;
}

namespace {

struct Table {
  int64_t mtime = 0;
  int64_t size = -1;
  std::vector<std::string> names;
  std::vector<std::vector<double>> cols;
  std::vector<char> numbers;  // whether a column has any
  // The x column's cells as written, once one of them is not a number. Only
  // that column's: a log's messages are not worth keeping.
  std::string xcol;
  int x = -1;
  std::vector<std::string> text;
};

// A few recently read files. A chat redraws its charts on every relayout
// (a resize, a density change), and a metrics file can be large. One each for
// the x columns it is read with.
struct Cache {
  std::string path;
  Table table;
};
std::vector<Cache>& cache() {
  static std::vector<Cache> c;
  return c;
}

int column(Table& t, const std::string& name) {
  for (size_t i = 0; i < t.names.size(); i++)
    if (t.names[i] == name) return int(i);
  if (name == t.xcol) t.x = int(t.names.size());
  t.names.push_back(name);
  t.cols.emplace_back();
  t.numbers.push_back(0);
  return int(t.names.size() - 1);
}

// Puts a cell, as written, at `row` of column `c`; rows it missed are gaps.
// "12ms" still plots as 12.
void set_cell(Table& t, int c, size_t row, std::string_view cell) {
  double d = kNaN;
  const auto r = std::from_chars(cell.data(), cell.data() + cell.size(), d);
  if (r.ec != std::errc()) d = kNaN;
  const bool number = is_number(cell);
  auto& col = t.cols[size_t(c)];
  col.resize(row, kNaN);
  col.push_back(d);
  if (number && std::isfinite(d)) t.numbers[size_t(c)] = 1;
  if (c != t.x) return;
  if (t.text.empty()) {
    if (number || cell.empty()) return;
    for (size_t i = 0; i < row; i++) t.text.push_back(value_label(col[i]));
  }
  t.text.resize(row);
  std::string& s = t.text.emplace_back();
  for (size_t i = 0; i < cell.size() && s.size() < 200; i++) {
    s += uint8_t(cell[i]) < 0x20 ? ' ' : cell[i];
    if (cell.substr(i, 2) == "\"\"") i++;  // a quote in a quoted cell
  }
}

// One line's cells. Those in quotes may hold the separator.
void split(std::string_view line, char sep, std::vector<std::string_view>& cells) {
  const auto trim = [](std::string_view s) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
  };
  cells.clear();
  for (size_t a = 0;;) {
    while (a < line.size() && line[a] == ' ') a++;
    size_t end = a;
    if (a < line.size() && line[a] == '"') {
      end = ++a;
      while (end < line.size() && (line[end] != '"' || line.substr(end + 1, 1) == "\""))
        end += line[end] == '"' ? 2 : 1;  // "" is a quote within
      cells.push_back(trim(line.substr(a, end - a)));
      end = line.find(sep, std::min(end, line.size()));
    } else {
      end = line.find(sep, a);
      cells.push_back(trim(line.substr(a, end == std::string_view::npos ? end : end - a)));
    }
    if (end == std::string_view::npos) break;
    a = end + 1;
  }
}

void read_csv(std::string_view data, Table& t) {
  char sep = 0;  // as the header has it
  std::vector<int> idx;
  std::vector<std::string_view> cells;
  size_t row = 0;
  for (size_t pos = 0; pos < data.size();) {
    size_t nl = data.find('\n', pos);
    if (nl == std::string_view::npos) nl = data.size();
    std::string_view line = data.substr(pos, nl - pos);
    pos = nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    if (!sep) {
      sep = line.find('\t') != std::string_view::npos && line.find(',') == std::string_view::npos ? '\t' : ',';
      split(line, sep, cells);
      for (auto c : cells) idx.push_back(column(t, std::string(c)));
      continue;
    }
    split(line, sep, cells);
    for (size_t i = 0; i < idx.size(); i++) set_cell(t, idx[i], row, i < cells.size() ? cells[i] : std::string_view());
    row++;
  }
  for (auto& c : t.cols) c.resize(row, kNaN);
}

void read_jsonl(std::string_view data, Table& t) {
  size_t row = 0;
  std::string s;
  for (size_t pos = 0; pos < data.size();) {
    size_t nl = data.find('\n', pos);
    if (nl == std::string_view::npos) nl = data.size();
    const std::string_view line = data.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.find('{') == std::string_view::npos) continue;
    bool any = false;
    js::scan_object(line, [&](std::string_view k, const js::Value& v) {
      const bool number = v.type == js::Type::Number || v.type == js::Type::Null;
      if (!number && !v.is_string()) return true;
      any |= number;
      if (!number && k != t.xcol) return true;  // text is only for naming x
      s = v.is_string() ? str(v) : v.type == js::Type::Null ? std::string() : std::string(v.raw);
      set_cell(t, column(t, std::string(k)), row, s);
      return true;
    });
    if (any) row++;
    else if (t.text.size() > row) t.text.resize(row);  // a line with nothing to plot has no name either
  }
  for (auto& c : t.cols) c.resize(row, kNaN);
  if (!t.text.empty()) t.text.resize(row);
}

}  // namespace

bool load_file(Spec& s, const std::string& base_dir, std::string* error, int64_t* mtime_ns,
               std::string* abs_path) {
  std::string path = s.file;
  if (!path.empty() && path[0] == '~') {
    if (const char* h = getenv("HOME")) path = std::string(h) + path.substr(1);
  } else if (!path.empty() && path[0] != '/' && !base_dir.empty()) {
    path = base_dir + "/" + path;
  }
  if (abs_path) *abs_path = path;
  struct stat st{};
  if (stat(path.c_str(), &st) != 0) {
    if (error) *error = "no such file: " + s.file;
    return false;
  }
  const int64_t mtime = int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
  if (mtime_ns) *mtime_ns = mtime;
  constexpr int64_t kMaxBytes = 64ll << 20;
  if (st.st_size > kMaxBytes) {
    if (error) *error = "file too large to chart (over 64 MB): " + s.file;
    return false;
  }

  auto& c = cache();
  Table* t = nullptr;
  for (auto& e : c)
    if (e.path == path && e.table.xcol == s.xcol) t = &e.table;
  if (!t || t->mtime != mtime || t->size != int64_t(st.st_size)) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string data = ss.str();
    Table fresh;
    fresh.mtime = mtime;
    fresh.size = int64_t(st.st_size);
    fresh.xcol = s.xcol;
    const size_t first = data.find_first_not_of(" \t\r\n");
    if (first != std::string::npos && data[first] == '{') read_jsonl(data, fresh);
    else read_csv(data, fresh);
    if (!t) {
      if (c.size() >= 8) c.erase(c.begin());
      c.push_back(Cache{path, {}});
      t = &c.back().table;
    }
    *t = std::move(fresh);
  }

  const auto find = [&](const std::string& name) -> const std::vector<double>* {
    for (size_t i = 0; i < t->names.size(); i++)
      if (t->names[i] == name) return &t->cols[i];
    if (error) *error = "no column \"" + name + "\" in " + s.file;
    return nullptr;
  };
  const std::vector<double>* xs = s.xcol.empty() ? nullptr : find(s.xcol);
  if (!s.xcol.empty() && !xs) return false;
  s.series.clear();
  s.labels.clear();

  if (s.kind == Spec::Kind::Heatmap) {
    // A row for each of the file's, named by x; a column for each of y, or
    // for every other column of numbers.
    if (s.ycols.empty())
      for (size_t i = 0; i < t->names.size(); i++)
        if (int(i) != t->x && t->numbers[i]) s.ycols.push_back(t->names[i]);
    s.z.clear();
    s.ylabels.clear();
    for (const auto& name : s.ycols) {
      const std::vector<double>* ys = find(name);
      if (!ys) return false;
      s.z.resize(std::min<size_t>(ys->size(), 200));
      for (size_t i = 0; i < s.z.size(); i++) s.z[i].push_back((*ys)[i]);
    }
    for (size_t i = 0; xs && i < s.z.size(); i++)
      s.ylabels.push_back(t->text.empty() ? value_label((*xs)[i]) : t->text[i]);
    s.labels = s.ycols;
    if (s.ylabel.empty()) s.ylabel = s.xcol;
    return true;
  }

  // Text names the bars, or the points of a line. One with numbers in it too
  // names bars all the same, but along a line is numbers with gaps.
  if (xs && !t->text.empty() && (s.kind == Spec::Kind::Bar || !t->numbers[size_t(t->x)])) {
    s.labels = t->text;
    xs = nullptr;
  }
  for (const auto& name : s.ycols) {
    const std::vector<double>* ys = find(name);
    if (!ys) return false;
    Series ser;
    ser.name = name;
    ser.y = *ys;
    if (xs) ser.x = *xs;
    s.series.push_back(std::move(ser));
  }
  share_colors(s);
  name_bars(s);
  if (s.xlabel.empty()) s.xlabel = s.xcol;
  return true;
}

bool load_files(Spec& s, const std::string& base_dir, std::string* error,
                std::vector<std::pair<std::string, int64_t>>* watched) {
  if (!s.file.empty()) {
    int64_t mtime = 0;
    std::string path;
    const bool ok = load_file(s, base_dir, error, &mtime, &path);
    // Watched even when missing: a run may not have written it yet.
    if (watched) watched->emplace_back(path, ok ? mtime : 0);
    if (!ok) return false;
  }
  for (size_t i = 0; i < s.subplots.size(); i++) {
    std::string why;
    if (!load_files(s.subplots[i], base_dir, &why, watched)) {
      if (error) *error = "subplot " + std::to_string(i + 1) + ": " + why;
      return false;
    }
  }
  return true;
}

std::string format_number(double v) {
  if (std::isnan(v)) return "";
  char b[32];
  const double a = std::fabs(v);
  if (a == 0) return "0";
  if (a >= 1e9) snprintf(b, sizeof b, "%.3gG", v / 1e9);
  else if (a >= 1e6) snprintf(b, sizeof b, "%.3gM", v / 1e6);
  else if (a >= 1e4) snprintf(b, sizeof b, "%.3gk", v / 1e3);
  else if (a >= 1e3) snprintf(b, sizeof b, "%.0f", v);  // %.3g would say 1e+03
  else if (a < 1e-3) snprintf(b, sizeof b, "%.1e", v);
  else snprintf(b, sizeof b, "%.3g", v);
  return b;
}

std::string value_label(double v) {
  if (v != std::trunc(v) || std::fabs(v) >= 1e6) return format_number(v);
  return std::to_string(long(v));
}

namespace {

void put(Canvas& c, int x, int y, std::string_view s, uint8_t ink) {
  for (size_t i = 0; i < s.size() && x < c.w;) {
    const char32_t cp = text::decode(s, i);
    const int w = std::max(1, text::cp_width(cp));
    for (int k = 0; k < w && x + w <= c.w; k++)
      if (x >= 0 && y >= 0 && y < c.h) {
        c.at(x + k, y) = k ? 0 : cp;  // 0: covered by the wide one before it
        c.ink_at(x + k, y) = ink;
      }
    x += w;
  }
}

void legend(const Spec& s, Canvas& c, int y, int x0) {
  int x = x0;
  for (size_t i = 0; i < s.series.size(); i++) {
    const std::string name = s.series[i].name.empty() ? "series " + std::to_string(i + 1) : s.series[i].name;
    if (x + text::str_width(name) + 3 > c.w) break;
    put(c, x, y, "\xE2\x97\x8F", series_ink(s, i));  // ●
    put(c, x + 2, y, name, kInkText);
    x += text::str_width(name) + 4;
  }
}

void draw_bars(const Spec& s, int cols, Canvas& c) {
  // One row per category and series: label, bar in eighths, value. With values
  // below zero the axis moves in from the left: those bars end at it, their
  // value before them.
  size_t n = s.labels.size();
  for (const auto& ser : s.series) n = std::max(n, ser.y.size());
  n = std::min<size_t>(n, 200);
  const bool multi = s.series.size() > 1;
  int lw = 0;
  for (size_t i = 0; i < n; i++)
    lw = std::max(lw, text::str_width(i < s.labels.size() ? s.labels[i] : std::to_string(i)));
  lw = std::min(lw, std::max(4, cols / 3));
  const BarRange range = bar_range(s, n);
  int vw = 0, below = 0;  // the widest value after a bar, and before one
  for (const auto& ser : s.series)
    for (size_t i = 0; i < n && i < ser.y.size(); i++)
      if (std::isfinite(ser.y[i])) {
        int& w = ser.y[i] < 0 ? below : vw;
        w = std::max(w, text::str_width(format_number(ser.y[i])));
      }
  const int top = (s.title.empty() ? 0 : 1) + (multi ? 1 : 0);
  const int rows = int(n * s.series.size()) + (multi ? int(n) - 1 : 0);
  c.w = cols;
  c.h = top + std::max(1, rows);
  c.cp.assign(size_t(c.w) * size_t(c.h), U' ');
  c.ink.assign(c.cp.size(), kInkText);
  if (!s.title.empty()) put(c, 0, 0, s.title, kInkTitle);
  if (multi) legend(s, c, s.title.empty() ? 0 : 1, 0);
  const int margin = lw + (below ? below + 2 : 0);
  const int barw = std::max(2, cols - margin - vw - 3);
  const double scale = barw / range.span();
  const int left = range.lo < 0 ? std::clamp(int(std::lround(-range.lo * scale)), 1, range.hi > 0 ? barw - 1 : barw) : 0;
  const int axis = margin + left;
  static const char32_t kEighths[] = {U' ', U'▏', U'▎', U'▍', U'▌',
                                      U'▋', U'▊', U'▉', U'█'};
  int y = top;
  for (size_t i = 0; i < n; i++) {
    for (size_t k = 0; k < s.series.size(); k++, y++) {
      if (k == 0) {
        std::string label = i < s.labels.size() ? s.labels[i] : std::to_string(i);
        if (text::str_width(label) > lw) {
          std::string cut;
          int w = 0;
          for (size_t j = 0; j < label.size();) {
            const size_t at = j;
            const char32_t cp = text::decode(label, j);
            if (w + text::cp_width(cp) > lw - 1) break;
            w += text::cp_width(cp);
            cut.append(label, at, j - at);
          }
          label = cut + "\xE2\x80\xA6";
        }
        put(c, lw - text::str_width(label), y, label, kInkText);
      }
      put(c, axis, y, "\xE2\x94\x82", kInkAxis);  // │
      const double v = bar_value(s.series[k], i);
      const uint8_t ink = series_ink(s, k, i);
      if (v < 0) {
        // Few fonts have blocks that fill from the right, but for the half
        // and the thinnest: a bar this way is good to half a cell.
        const int halves = std::min(int(std::lround(-v * scale * 2)), left * 2);
        int x = axis;
        for (int h = halves; h >= 2; h -= 2) put(c, --x, y, "\xE2\x96\x88", ink);  // █
        if (halves % 2 || !halves) put(c, --x, y, halves ? "\xE2\x96\x90" : "\xE2\x96\x95", ink);  // ▐ ▕
        const std::string value = format_number(v);
        put(c, x - 1 - text::str_width(value), y, value, kInkAxis);
        continue;
      }
      int eighths = std::isfinite(v) ? std::min(int(std::lround(v * scale * 8)), (barw - left) * 8) : 0;
      int x = axis + 1;
      for (; eighths > 0; eighths -= 8) {
        std::string block;
        text::encode(kEighths[std::min(eighths, 8)], block);
        put(c, x++, y, block, ink);
      }
      put(c, x + 1, y, format_number(v), kInkAxis);
    }
    if (multi) y++;  // a gap between categories
  }
}

}  // namespace

// A line chart drawn with box-drawing characters, one value per column, the
// way asciichart draws: ─ along, ╭╮╰╯ at the turns, │ for the climb. The
// terminal draws these itself, so the line is whole whatever the font.
// Several points in one column are averaged; columns between points are
// interpolated; a gap in the data stays a gap.
template <class F>
void draw_line(const Spec& s, const XAxis& axis, F ty, double xmin, double xmax, double ymin, double ymax, int x0, int top,
               int W, int H, Canvas& c) {
  const auto col_of = [&](double x) {
    return std::clamp(int(std::lround((x - xmin) / (xmax - xmin) * (W - 1))), 0, W - 1);
  };
  const auto row_of = [&](double y) {
    return std::clamp(int(std::lround((ymax - y) / (ymax - ymin) * (H - 1))), 0, H - 1);
  };
  std::vector<double> sum(static_cast<size_t>(W)), val(static_cast<size_t>(W));
  std::vector<int> n(static_cast<size_t>(W));
  for (size_t k = 0; k < s.series.size(); k++) {
    const Series& ser = s.series[k];
    const uint8_t ink = series_ink(s, k);
    std::fill(sum.begin(), sum.end(), 0.0);
    std::fill(n.begin(), n.end(), 0);
    std::fill(val.begin(), val.end(), kNaN);
    // Averages per column, then straight lines between consecutive points.
    bool have = false;
    int lc = 0;
    for (size_t i = 0; i < ser.y.size(); i++) {
      const double x = axis.at(i < ser.x.size() ? ser.x[i] : double(i));
      const double y = ty(ser.y[i]);
      if (!std::isfinite(x) || !std::isfinite(y)) { have = false; continue; }
      const int col = col_of(x);
      sum[size_t(col)] += y;
      n[size_t(col)]++;
      if (have && col > lc + 1) {
        // Filled in below, once both ends' averages are known.
        for (int j = lc + 1; j < col; j++) val[size_t(j)] = -INFINITY;
      }
      have = true;
      lc = col;
    }
    for (int j = 0; j < W; j++)
      if (n[size_t(j)]) val[size_t(j)] = sum[size_t(j)] / n[size_t(j)];
    for (int j = 0; j < W; j++) {
      if (val[size_t(j)] != -INFINITY) continue;
      int a = j - 1, b = j;
      while (b < W && val[size_t(b)] == -INFINITY) b++;
      for (int t = j; t < b; t++)
        val[size_t(t)] = b < W && a >= 0 ? val[size_t(a)] + (val[size_t(b)] - val[size_t(a)]) * double(t - a) / double(b - a) : kNaN;
      j = b;
    }
    const auto set = [&](int col, int row, char32_t g) {
      c.at(x0 + col, top + row) = g;
      c.ink_at(x0 + col, top + row) = ink;
    };
    int prev = -1;
    for (int j = 0; j < W; j++) {
      if (!std::isfinite(val[size_t(j)])) { prev = -1; continue; }
      const int r = row_of(val[size_t(j)]);
      if (prev < 0 || r == prev) {
        set(j, r, U'─');  // ─
      } else if (r < prev) {   // up
        set(j, prev, U'╯');  // ╯
        for (int k2 = r + 1; k2 < prev; k2++) set(j, k2, U'│');
        set(j, r, U'╭');  // ╭
      } else {                 // down
        set(j, prev, U'╮');  // ╮
        for (int k2 = prev + 1; k2 < r; k2++) set(j, k2, U'│');
        set(j, r, U'╰');  // ╰
      }
      prev = r;
    }
  }
}

void draw(const Spec& s, int cols, Canvas& c) {
  cols = std::max(cols, 20);
  if (s.kind == Spec::Kind::Bar) {
    draw_bars(s, cols, c);
    return;
  }
  if (s.kind == Spec::Kind::Hist) {
    // Without pictures, a histogram is its bins as labelled bars.
    Spec b = binned(s);
    const XAxis axis = x_axis(b);
    const auto edge = [&](size_t i) { return format_number(axis.value(b.bin0 + double(i) * b.binw)); };
    b.kind = Spec::Kind::Bar;
    b.labels.clear();
    for (size_t i = 0; i < b.series[0].y.size(); i++) b.labels.push_back(edge(i) + "\xE2\x80\x93" + edge(i + 1));
    draw_bars(b, cols, c);
    return;
  }

  // The data's extent. A log axis plots logarithms, and skips what has none.
  const XAxis axis = x_axis(s);
  const auto ty = [&](double v) { return s.log_y ? (v > 0 ? std::log10(v) : kNaN) : v; };
  double xmin = INFINITY, xmax = -INFINITY, ymin = INFINITY, ymax = -INFINITY;
  for (const auto& ser : s.series)
    for (size_t i = 0; i < ser.y.size(); i++) {
      const double x = axis.at(i < ser.x.size() ? ser.x[i] : double(i));
      const double y = ty(ser.y[i]);
      if (!std::isfinite(x) || !std::isfinite(y)) continue;
      xmin = std::min(xmin, x), xmax = std::max(xmax, x);
      ymin = std::min(ymin, y), ymax = std::max(ymax, y);
    }
  const bool empty = !(xmin <= xmax);
  if (empty) xmin = 0, xmax = 1, ymin = 0, ymax = 1;
  if (xmax == xmin) xmin -= 0.5, xmax += 0.5;
  if (ymax == ymin) {
    const double pad = std::max(std::fabs(ymax) * 0.1, 1e-9);
    ymin -= pad, ymax += pad;
  }
  const auto label_y = [&](double v) { return format_number(s.log_y ? std::pow(10.0, v) : v); };

  const int H = s.height;
  const bool multi = s.series.size() > 1 || !s.series.front().name.empty();
  const int top = (s.title.empty() ? 0 : 1) + (multi || !s.ylabel.empty() ? 1 : 0);
  const std::string ytop = label_y(ymax), ymid = label_y((ymin + ymax) / 2), ybot = label_y(ymin);
  const int lw = std::max({text::str_width(ytop), text::str_width(ymid), text::str_width(ybot)});
  const int W = std::max(8, cols - lw - 1);
  c.w = lw + 1 + W;
  c.h = top + H + 2;
  c.cp.assign(size_t(c.w) * size_t(c.h), U' ');
  c.ink.assign(c.cp.size(), kInkText);

  if (!s.title.empty()) put(c, 0, 0, s.title, kInkTitle);
  if (top > (s.title.empty() ? 0 : 1)) {
    const int ly = s.title.empty() ? 0 : 1;
    int x = 0;
    if (!s.ylabel.empty()) {
      put(c, 0, ly, s.ylabel + (s.log_y ? " (log)" : ""), kInkAxis);
      x = text::str_width(s.ylabel) + (s.log_y ? 6 : 0) + 3;
    }
    if (multi) legend(s, c, ly, x);
  }

  // The y axis, with its three labels, and the x axis under the plot.
  for (int r = 0; r < H; r++) {
    const bool tick = r == 0 || r == H - 1 || r == H / 2;
    put(c, lw, top + r, tick ? "\xE2\x94\xA4" : "\xE2\x94\x82", kInkAxis);  // ┤ │
  }
  put(c, lw - text::str_width(ytop), top, ytop, kInkAxis);
  put(c, lw - text::str_width(ymid), top + H / 2, ymid, kInkAxis);
  put(c, lw - text::str_width(ybot), top + H - 1, ybot, kInkAxis);
  put(c, lw, top + H, "\xE2\x94\x94", kInkAxis);  // └
  for (int x = 0; x < W; x++) put(c, lw + 1 + x, top + H, "\xE2\x94\x80", kInkAxis);
  const std::string xl = axis.label(xmin), xr = axis.label(xmax);
  // The axis's name, when it has one, sits in the middle; else the midpoint.
  const std::string xm = s.xlabel.empty() ? axis.label((xmin + xmax) / 2) : s.xlabel + (axis.log ? " (log)" : "");
  if (W > text::str_width(xl) + text::str_width(xr)) put(c, lw + 1, top + H + 1, xl, kInkAxis);
  if (W > text::str_width(xl) + text::str_width(xr) + text::str_width(xm) + 6)
    put(c, lw + 1 + (W - text::str_width(xm)) / 2, top + H + 1, xm, kInkAxis);
  put(c, lw + 1 + W - text::str_width(xr), top + H + 1, xr, kInkAxis);
  if (empty) {
    put(c, lw + 3, top + H / 2, "no data", kInkAxis);
    return;
  }

  // Where the values change sign, zero has a line of its own across the plot.
  if (!s.log_y && ymin < 0 && ymax > 0) {
    const int r = int(std::lround(ymax / (ymax - ymin) * (H - 1)));
    if (r > 0 && r < H - 1) {  // on the first or last row, that row's label says enough
      put(c, 0, top + r, std::string(size_t(lw - 1), ' ') + "0\xE2\x94\xA4", kInkAxis);  // ┤
      for (int x = 0; x < W; x++) put(c, lw + 1 + x, top + r, "\xE2\x94\x84", kInkAxis);  // ┄
    }
  }

  // Braille by default: the finest detail, and what the user prefers. Line
  // and block are there for terminals whose font draws braille poorly.
  Spec::Marker marker = s.marker == Spec::Marker::Auto ? Spec::Marker::Braille : s.marker;
  if (marker == Spec::Marker::Line && s.kind == Spec::Kind::Scatter) marker = Spec::Marker::Block;

  if (marker == Spec::Marker::Line) {
    draw_line(s, axis, ty, xmin, xmax, ymin, ymax, lw + 1, top, W, H, c);
    return;
  }

  // Dots on a grid finer than the cells: braille, 2x4 per cell, or block
  // quadrants, 2x2. Lines between points are drawn dot by dot.
  const bool braille = marker == Spec::Marker::Braille;
  const int sw = 2, sh = braille ? 4 : 2;
  const int DW = W * sw, DH = H * sh;
  std::vector<uint8_t> dots(size_t(W) * size_t(H), 0);
  std::vector<uint8_t> owner(size_t(W) * size_t(H), 0);
  static const uint8_t kBraille[4][2] = {{0x01, 0x08}, {0x02, 0x10}, {0x04, 0x20}, {0x40, 0x80}};
  static const uint8_t kQuad[2][2] = {{0x1, 0x2}, {0x4, 0x8}};
  const auto plot = [&](int px, int py, uint8_t ink) {
    if (px < 0 || py < 0 || px >= DW || py >= DH) return;
    const size_t cell = size_t(py / sh) * size_t(W) + size_t(px / sw);
    dots[cell] |= braille ? kBraille[py % 4][px % 2] : kQuad[py % 2][px % 2];
    owner[cell] = ink;
  };
  const auto to_dot = [&](double x, double y, int* px, int* py) {
    *px = int(std::lround((x - xmin) / (xmax - xmin) * (DW - 1)));
    *py = int(std::lround((ymax - y) / (ymax - ymin) * (DH - 1)));
  };
  for (size_t k = 0; k < s.series.size(); k++) {
    const Series& ser = s.series[k];
    const uint8_t ink = series_ink(s, k);
    bool have = false;
    int lx = 0, ly = 0;
    for (size_t i = 0; i < ser.y.size(); i++) {
      const double x = axis.at(i < ser.x.size() ? ser.x[i] : double(i));
      const double y = ty(ser.y[i]);
      if (!std::isfinite(x) || !std::isfinite(y)) { have = false; continue; }  // a gap
      int px, py;
      to_dot(x, y, &px, &py);
      if (s.kind == Spec::Kind::Line && have) {
        // Bresenham from the last point.
        int x0 = lx, y0 = ly;
        const int dx = std::abs(px - x0), sx = x0 < px ? 1 : -1;
        const int dy = -std::abs(py - y0), sy = y0 < py ? 1 : -1;
        int err = dx + dy;
        for (;;) {
          plot(x0, y0, ink);
          if (x0 == px && y0 == py) break;
          const int e2 = 2 * err;
          if (e2 >= dy) { err += dy; x0 += sx; }
          if (e2 <= dx) { err += dx; y0 += sy; }
        }
      } else {
        plot(px, py, ink);
      }
      have = true;
      lx = px, ly = py;
    }
  }
  // ▘▝▀▖▌▞▛▗▚▐▜▄▙▟█ by quadrant bits: top-left 1, top-right 2, bottom-left 4, bottom-right 8.
  static const char32_t kQuadGlyph[16] = {U' ',      U'▘', U'▝', U'▀', U'▖', U'▌',
                                          U'▞', U'▛', U'▗', U'▚', U'▐', U'▜',
                                          U'▄', U'▙', U'▟', U'█'};
  for (int r = 0; r < H; r++)
    for (int col = 0; col < W; col++) {
      const size_t cell = size_t(r) * size_t(W) + size_t(col);
      if (!dots[cell]) continue;
      c.at(lw + 1 + col, top + r) = braille ? char32_t(0x2800 + dots[cell]) : kQuadGlyph[dots[cell] & 0xF];
      c.ink_at(lw + 1 + col, top + r) = owner[cell];
    }
}

}  // namespace mico::chart
