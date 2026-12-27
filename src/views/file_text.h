#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "ui/theme.h"
#include "views/markdown.h"
#include "vt/surface.h"

namespace mico {

// A local text file laid out to be read: markdown rendered, code coloured. It
// keeps the text itself, so nothing that happens to the file or to the chat
// it was opened from can invalidate what is drawn.
class FileText {
 public:
  // Reads the first 256 KiB of `path`; note() says when there is nothing to
  // show, or more. `line` (from 1) is put at the top.
  void open(const std::string& path, int line = 0);
  void close();
  // Reads it again when it has changed on disk, staying at the same row.
  void refresh();

  const std::string& path() const { return path_; }
  const std::string& note() const { return note_; }
  int rows() const { return int(rows_.size()); }
  int scroll() const { return scroll_; }
  int visible() const { return visible_; }

  void scroll(int delta);
  // Scrolls source line `line` (from 1) into view, if it is out of it.
  void reveal(int line) { reveal_ = line; }
  // Fills `p`, laid out to its width.
  void render(Painter& p, const Theme& th);

 private:
  void read();
  void layout(int width);
  int row_of(int line) const;
  bool changed();  // on disk, since this was last asked

  std::string path_, content_, note_;
  bool markdown_ = false;
  int width_ = 0, scroll_ = 0, visible_ = 0, line_ = 0, reveal_ = 0;
  int64_t mtime_ns_ = 0, size_ = -1;
  Arena scratch_;
  md::ChartEnv env_;
  md::Work work_;
  std::vector<md::Seg> segs_, inline_;
  std::vector<md::Line> rows_;
  std::vector<text::Span> spans_;
};

}  // namespace mico
