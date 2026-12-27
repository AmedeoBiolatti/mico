#include "views/file_preview.h"

#include <algorithm>
#include <cstdlib>

#include "base/path.h"

namespace mico {

void FilePreview::open(const std::string& url) {
  close();
  const std::string path = file_url_path(url);
  if (path.empty()) return;
  url_ = url;
  int line = 0;
  if (const size_t h = url.find("#L"); h != std::string::npos) line = std::atoi(url.c_str() + h + 2);
  text_.open(path, line);
}

void FilePreview::render(Surface& surface, Rect pane, Rect anchor, const Theme& th) {
  const int below = pane.bottom() - anchor.bottom(), above = anchor.y - pane.y;
  const int height = std::min({22, std::max(above, below), std::max(6, pane.h * 2 / 3)});
  const int width = std::min(84, pane.w - 2);
  if (height < 5 || width < 16) { rect_ = {}; return; }
  rect_ = {std::clamp(anchor.x, pane.x + 1, pane.right() - width - 1),
           below >= above ? anchor.bottom() : anchor.y - height, width, height};
  Painter p(surface, rect_);
  p.clear(Style{th.text, th.panel});
  p.box({0, 0, width, height}, Style{th.accent, th.panel, attr::kDecor});
  const std::string& path = text_.path();
  const std::string name = path.substr(path.rfind('/') + 1);
  p.text_clipped(2, 0, " " + name + " ", Style{th.heading, th.panel, attr::kBold}, width - 4);
  p.text_clipped(2, height - 1, " Wheel: scroll · Esc: close ", Style{th.dim, th.panel}, width - 4);
  Painter body = p.sub({2, 2, width - 4, height - 4});
  text_.render(body, th);
  if (!text_.note().empty()) p.text_clipped(2, 1, text_.note(), Style{th.dim, th.panel}, width - 4);
  else if (text_.rows() > text_.visible())
    p.text_clipped(2, 1, std::to_string(text_.scroll() + 1) + "–" +
        std::to_string(std::min(text_.rows(), text_.scroll() + text_.visible())) + " / " + std::to_string(text_.rows()),
        Style{th.dim, th.panel}, width - 4);
}

}  // namespace mico
