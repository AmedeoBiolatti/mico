#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include "adapters/adapters.h"
#include "core/usage.h"
#include "base/text.h"
#include "ui/app.h"
#include "views/views.h"

namespace mico {
namespace {

std::string tok(uint64_t n) {
  if (n == 0) return "—";
  char b[24];
  if (n >= 1000000) snprintf(b, sizeof b, "%.1fM", double(n) / 1e6);
  else if (n >= 1000) snprintf(b, sizeof b, "%.0fk", double(n) / 1e3);
  else snprintf(b, sizeof b, "%llu", (unsigned long long)n);
  return b;
}

std::string money(const UsageStat& s) {
  if (!s.has_cost) return "—";
  char b[24];
  snprintf(b, sizeof b, "$%.2f", s.cost_usd);
  return b;
}

std::string pct(double v) {
  char b[16];
  snprintf(b, sizeof b, "%.0f%%", v);
  return b;
}

std::string ago(int64_t sec) {
  if (sec <= 0) return "never";
  const int64_t d = int64_t(time(nullptr)) - sec;
  if (d < 2) return "just now";
  char b[24];
  if (d < 60) snprintf(b, sizeof b, "%llds ago", (long long)d);
  else if (d < 3600) snprintf(b, sizeof b, "%lldm ago", (long long)(d / 60));
  else if (d < 86400) snprintf(b, sizeof b, "%lldh ago", (long long)(d / 3600));
  else snprintf(b, sizeof b, "%lldd ago", (long long)(d / 86400));
  return b;
}

std::string reset_in(int64_t when) {
  const int64_t d = when - int64_t(time(nullptr));
  if (d <= 0) return "now";
  char b[32];
  if (d >= 86400)
    snprintf(b, sizeof b, "%lldd %lldh", (long long)(d / 86400), (long long)((d % 86400) / 3600));
  else if (d >= 3600)
    snprintf(b, sizeof b, "%lldh %lldm", (long long)(d / 3600), (long long)((d % 3600) / 60));
  else if (d >= 60)
    snprintf(b, sizeof b, "%lldm", (long long)(d / 60));
  else return "<1m";
  return b;
}

std::string trunc(std::string_view s, int w) {
  std::string out;
  int used = 0;
  for (size_t i = 0; i < s.size();) {
    int cw;
    const size_t j = text::glyph_end(s, i, &cw);
    cw = std::max(1, cw);
    if (used + cw > w) break;
    out.append(s.substr(i, j - i));
    used += cw;
    i = j;
  }
  return out;
}

std::string pad_left(const std::string& s, int w) {
  const int n = w - text::str_width(s);  // columns, not bytes: "—" is three

  return n > 0 ? std::string(size_t(n), ' ') + s : s;
}

// A table row: name on the left, then fixed right-aligned numeric columns.
std::string row(const std::string& name, int width, const std::string& sessions,
                const std::string& cost, const std::string& prompt,
                const std::string& output, const std::string& cached) {
  const int gap = width >= 64 ? 2 : 1;
  const int num = width >= 64 ? 9 : 7;
  std::string cells;
  auto cell = [&](const std::string& s, int n) { cells += std::string(gap, ' ') + pad_left(s, n); };
  if (!sessions.empty() && width >= 50) cell(sessions, 8);
  if (!cost.empty() && width >= 34) cell(cost, 9);
  cell(prompt, num);
  cell(output, num);
  if (width >= 40) cell(cached, 6);
  const int name_w = std::max(1, width - text::str_width(cells));
  std::string out = trunc(name, name_w);
  out += std::string(size_t(std::max(0, name_w - text::str_width(out))), ' ');
  return out + cells;
}

struct Group {
  std::string name;
  UsageStat stat;
  int sessions = 0;
};

void add_group(std::vector<Group>& gs, const std::string& name, const UsageStat& s) {
  for (auto& g : gs)
    if (g.name == name) { g.stat.add(s); g.sessions++; return; }
  gs.push_back(Group{name, s, 1});
}

// Cost first when any of it is known, then raw volume. A project with no
// dollars (codex-only) still sorts by tokens below the ones that have them.
void sort_groups(std::vector<Group>& gs) {
  std::stable_sort(gs.begin(), gs.end(), [](const Group& a, const Group& b) {
    if (a.stat.has_cost != b.stat.has_cost) return a.stat.has_cost;
    if (a.stat.has_cost && a.stat.cost_usd != b.stat.cost_usd)
      return a.stat.cost_usd > b.stat.cost_usd;
    return a.stat.total > b.stat.total;
  });
}

class UsageView final : public Pane {
 public:
  explicit UsageView(UsageIndex& index) : index_(index) {}
  std::string title() const override { return "Usage"; }

  void render(Painter& p, bool focused) override {
    poll();
    const Theme& th = app_->theme();
    p.clear(Style{th.text, th.bg});

    const auto& es = index_.entries();
    UsageStat total;
    std::vector<Group> projects, models;
    std::vector<PlanLimit> limits;
    for (const Adapter* a : all_adapters()) a->plan_limits(limits);
    const int64_t now = int64_t(time(nullptr));
    // What the sidebar selects: every folder, one, or one chat in it. The
    // rate limit is the account's, whichever chat reported it.
    const App::ViewFilter f = app_->view_filter();
    int counted = 0;
    for (const auto& e : es) {
      for (const auto& l : e.limits) update_limit(limits, l);
      if (f.project && e.project != f.project->name) continue;
      if (!f.chat_path.empty()) {
        if (e.path != f.chat_path) continue;
      } else if (f.sub && !sub_within(e.sub, f.sub->name)) continue;
      counted++;
      total.add(e.stat);
      add_group(projects, e.project.empty() ? "(unknown)" : e.project, e.stat);
      // A model named but never billed for is only noise in the table.
      for (const auto& m : e.models)
        if (m.stat.prompt_tokens() + m.stat.output > 0 || m.stat.cost_usd > 0)
          add_group(models, m.model, m.stat);
    }
    sort_groups(projects);
    sort_groups(models);

    const int w = p.width();
    const std::string key = w >= 38 ? "r Refresh" : "r";
    std::string state = index_.complete()
        ? (w >= 56 ? "Files checked " : "Checked ") + ago(index_.last_complete())
        : "Checking " + std::to_string(index_.done()) + "/" + std::to_string(index_.total());
    if (int(state.size() + key.size()) + 12 > w)
      state = index_.complete() ? ago(index_.last_complete()) : "Checking";
    if (index_.paused()) state = "Paused (low RAM)";
    refresh_x_ = std::max(1, w - 1 - int(key.size()));
    p.text(refresh_x_, 0, key, Style{th.accent, th.bg});
    const int right = refresh_x_ - int(state.size()) - 2;
    if (right >= 8) p.text(right, 0, state, Style{th.dim, th.bg});
    p.text_clipped(1, 0, f.label, Style{th.text, th.bg, attr::kBold}, std::max(0, right - 3));
    p.hline(1, 1, std::max(0, w - 2), U'─', Style{th.border, th.bg});

    // Expired percentages are unknown until the agent reports another window.
    std::erase_if(limits, [&](const PlanLimit& l) { return l.resets_at <= now; });
    int y = render_limits(p, th, 2, limits);

    if (y < p.height() && counted > 0) {
      const std::string summary = (total.has_cost ? money(total) + "  ·  " : "") +
          tok(total.prompt_tokens()) + " in / " + tok(total.output) + " out";
      const std::string detail = pct(total.cached_pct()) + " cached  ·  " +
          std::to_string(counted) + (counted == 1 ? " session" : " sessions");
      const std::string line = summary + "  ·  " + detail;
      const bool wrap = text::str_width(line) > w - 2;
      p.text_clipped(1, y++, wrap ? summary : line, Style{th.text, th.bg, attr::kBold}, std::max(0, w - 2));
      if (wrap && y < p.height())
        p.text_clipped(1, y++, detail, Style{th.text, th.bg}, std::max(0, w - 2));
      if (p.height() - y > 8) ++y;
    }
    y = render_table(p, th, y, projects, true, "project");
    y = render_table(p, th, y, models, false, "model");

    if (projects.empty() && index_.complete())
      p.text(1, std::min(y + 1, p.height() - 1),
             es.empty() ? "no usage found — start an agent, or press r to refresh"
                        : "no usage in " + f.label + " — pick another folder or chat on the left",
             Style{th.dim, th.bg});
  }

  bool on_key(const KeyEvent& k) override {
    if (k.is('r')) { rescan(); return true; }
    return false;
  }

  bool on_mouse(const MouseEvent& m, Point at) override {
    if (m.kind != MouseKind::Press || m.button != MouseButton::Left || at.y != 0 || at.x < refresh_x_)
      return false;
    rescan();
    return true;
  }

  std::vector<MenuItem> context_menu(Point) override {
    return {MenuItem{"Refresh usage", "rescan"}};
  }
  void on_action(const std::string& a) override {
    if (a == "rescan") rescan();
  }

 private:
  // Check on entry and while visible. A manual refresh also discovers
  // sessions started outside mico. Do not cancel an in-flight read.
  using Clock = std::chrono::steady_clock;
  void poll() {
    if (index_.paused() || !index_.complete()) return;
    if (Clock::now() < next_pass_ && store_version_ == app_->store().version()) return;
    std::vector<UsageIndex::Source> live;
    for (const auto* s : app_->live_sessions()) {
      if (s->transcript().empty()) continue;
      if (const auto* p = app_->store().project_for(s->cwd()))
        live.push_back({s->transcript(), s->agent(), s->cwd(), p->name, app_->live_sub(*s)});
    }
    store_version_ = app_->store().version();
    next_pass_ = Clock::now() + std::chrono::seconds(4);
    index_.start(app_->store().projects(), live);
    // Let small updates land on this frame. Workspace collects the rest.
    index_.step(index_.last_complete() ? 2 : 12);
  }

  void rescan() {
    if (index_.paused()) return;
    app_->store().scan();
    next_pass_ = {};
    poll();
  }

  // Keep the age of the agent's reading visible even in a narrow pane.
  // Refreshing local files does not refresh the account at the provider.
  int render_limits(Painter& p, const Theme& th, int y, const std::vector<PlanLimit>& limits) {
    if (limits.empty()) return y;
    const int w = p.width();
    const int64_t now = int64_t(time(nullptr));
    const int left = w >= 56 ? 17 : 12;
    const int age_w = w >= 75 ? 17 : 8;
    const int reset_w = w >= 60 ? 17 : 13;
    const int bar_w = std::min(24, w - 1 - age_w - left - 12 - reset_w);
    for (const auto& l : limits) {
      if (y >= p.height()) return y;
      const int64_t at = l.as_of_ms / 1000;
      const bool old = now - at >= 600;
      const std::string age = (w >= 75 ? "reported " : "") + ago(at);
      const std::string window = w >= 56 ? l.window :
          l.window == "5 hours" ? "5h" : l.window == "week" ? "7d" : l.window;
      const std::string reset = (w >= 60 ? "resets in " : "reset ") + reset_in(l.resets_at);
      const int age_x = w - 1 - int(age.size());
      p.text(1, y, l.agent, Style{th.accent, th.bg, attr::kBold});
      p.text_clipped(8, y, window, Style{th.dim, th.bg}, left - 9);
      int x = left;
      if (bar_w >= 5) {
        const double frac = std::clamp(l.used_pct / 100.0, 0.0, 1.0);
        const int filled = int(frac * bar_w + 0.5);
        for (int i = 0; i < bar_w; i++)
          p.put(x + i, y, i < filled ? U'█' : U'░',
                Style{i < filled ? (frac > 0.85 ? th.err : th.accent) : th.border, th.bg});
        x += bar_w + 2;
      }
      char buf[40];
      snprintf(buf, sizeof buf, "%5.1f%%", l.used_pct);
      x += p.text(x, y, buf, Style{th.text, th.bg, attr::kBold}) + 2;
      if (x + int(reset.size()) < age_x)
        p.text(x, y, reset, Style{th.dim, th.bg});
      if (age_x >= x - 1)
        p.text(age_x, y, age, Style{old ? th.warn : th.dim, th.bg});
      ++y;
    }
    return y + 1;
  }

  int render_table(Painter& p, const Theme& th, int y, const std::vector<Group>& gs,
                   bool with_sessions, const char* label) {
    if (gs.empty() || y + 1 >= p.height()) return y;
    const int width = p.width() - 2;
    const bool show_cost = gs.front().stat.has_cost;  // priced rows sort first
    p.text_clipped(1, y, row(label, width, with_sessions ? "sessions" : "", show_cost ? "cost" : "",
                             "in", "out", "cached"),
                   Style{th.dim, th.bg, attr::kBold}, std::max(0, p.width() - 2));
    y++;
    for (const auto& g : gs) {
      if (y >= p.height()) break;
      std::string sc = with_sessions ? std::to_string(g.sessions) : std::string();
      p.text_clipped(1, y,
                     row(g.name, width, sc, show_cost ? money(g.stat) : "",
                         tok(g.stat.prompt_tokens()), tok(g.stat.output),
                         pct(g.stat.cached_pct())),
                     Style{th.text, th.bg}, std::max(0, p.width() - 2));
      y++;
    }
    return y + 1;
  }

  UsageIndex& index_;
  Clock::time_point next_pass_{};
  uint64_t store_version_ = 0;
  int refresh_x_ = 0;
};

}  // namespace

PanePtr make_usage_view(UsageIndex& index) { return std::make_unique<UsageView>(index); }

}  // namespace mico
