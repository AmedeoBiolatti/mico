#pragma once
#include "ui/theme.h"
#include "views/file_text.h"
#include "vt/surface.h"

namespace mico {

// A read-only, bounded local-file preview, floating by the link it is of.
class FilePreview {
 public:
  void open(const std::string& url);
  void close() { url_.clear(); rect_ = {}; }
  bool active() const { return !url_.empty(); }
  Rect rect() const { return rect_; }
  void scroll(int delta) { text_.scroll(delta); }
  void render(Surface& surface, Rect pane, Rect anchor, const Theme& th);

 private:
  std::string url_;
  FileText text_;
  Rect rect_{};
};

}  // namespace mico
