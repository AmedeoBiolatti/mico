#include "views/file_text.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "views/markdown_style.h"

namespace mico {

void FileText::close() {
  path_.clear();
  content_.clear();
  note_.clear();
  segs_.clear();
  rows_.clear();
  scratch_.clear();
  width_ = scroll_ = line_ = reveal_ = 0;
}

void FileText::open(const std::string& path, int line) {
  close();
  path_ = path;
  line_ = line;
  env_.base_dir = path_.substr(0, path_.rfind('/'));
  markdown_ = path_.ends_with(".md") || path_.ends_with(".markdown") || path_.ends_with(".MD");
  changed();
  read();
}

bool FileText::changed() {
  struct stat st{};
  const bool there = stat(path_.c_str(), &st) == 0;
  const int64_t ns = there ? int64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec : 0;
  const int64_t size = there ? int64_t(st.st_size) : -1;
  if (ns == mtime_ns_ && size == size_) return false;
  mtime_ns_ = ns;
  size_ = size;
  return true;
}

void FileText::refresh() {
  if (path_.empty() || !changed()) return;
  read();
  width_ = 0;
}

void FileText::read() {
  content_.clear();
  note_.clear();
  // Nonblocking open plus fstat prevents a link to a pipe/device from hanging
  // the UI. Large files are sampled, never read wholesale on mouse movement.
  const int fd = ::open(path_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  struct stat st{};
  if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    if (fd >= 0) ::close(fd);
    note_ = "Cannot preview this file.";
    return;
  }
  constexpr size_t limit = 256 * 1024;
  content_.resize(size_t(std::min<int64_t>(std::max<int64_t>(0, st.st_size), limit)));
  size_t at = 0;
  while (at < content_.size()) {
    const ssize_t n = ::read(fd, content_.data() + at, content_.size() - at);
    if (n > 0) at += size_t(n);
    else if (n < 0 && errno == EINTR) continue;
    else break;
  }
  ::close(fd);
  content_.resize(at);
  for (unsigned char c : content_) {
    if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c == 0x7F) {
      content_.clear();
      note_ = "No text preview available.";
      return;
    }
  }
  if (st.st_size > int64_t(limit)) note_ = "Preview limited to the first 256 KiB.";
  if (content_.empty()) note_ = "Empty file.";
}

// The first row showing text at or after the start of source line `line`; -1
// when there is none.
int FileText::row_of(int line) const {
  size_t offset = 0;
  for (int n = 1; n < line && offset < content_.size(); n++) {
    const size_t end = content_.find('\n', offset);
    offset = end == std::string::npos ? content_.size() : end + 1;
  }
  for (size_t i = 0; i < rows_.size(); i++) {
    const auto& row = rows_[i];
    for (uint16_t k = 0; k < row.seg_count; k++) {
      const auto& seg = segs_[row.seg_first + k];
      if (!(seg.off & md::kScratchBit) && seg.off + seg.len > offset) return int(i);
    }
  }
  return -1;
}

void FileText::layout(int width) {
  if (width == width_) return;
  width_ = width;
  segs_.clear();
  rows_.clear();
  scratch_.clear();
  md::Out out{10000, &scratch_, &segs_, &rows_, &spans_, &inline_, &work_, &env_};
  if (markdown_) md::render(content_, 0, false, width, out);
  else md::render_output(content_, 0, false, width, out, code::lang_of_path(path_), true);
  if (line_ > 1) {
    const int row = row_of(line_);
    scroll_ = row >= 0 ? row : std::min(line_ - 1, std::max(0, int(rows_.size()) - 1));
    line_ = 0;
  }
}

void FileText::scroll(int delta) {
  scroll_ = std::clamp(scroll_ + delta, 0, std::max(0, int(rows_.size()) - visible_));
}

void FileText::render(Painter& p, const Theme& th) {
  layout(p.width());
  visible_ = p.height();
  if (reveal_ > 0) {
    const int row = row_of(reveal_);
    if (row >= 0 && (row < scroll_ || row >= scroll_ + visible_)) scroll_ = row - visible_ / 3;
    reveal_ = 0;
  }
  scroll(0);
  for (int y = 0; y < visible_ && scroll_ + y < int(rows_.size()); y++) {
    const auto& row = rows_[size_t(scroll_ + y)];
    int x = row.indent;
    const Color bg = row.flags & md::kCodeRow ? th.code_bg : th.panel;
    p.fill({0, y, p.width(), 1}, Style{th.text, bg});
    for (uint16_t k = 0; k < row.seg_count; k++) {
      const auto& seg = segs_[row.seg_first + k];
      uint32_t image;
      int image_row, image_cols, first_col;
      if (md::image_ref(scratch_, seg, &image, &image_row, &image_cols, &first_col)) {
        const Style style{Color(image), bg, attr::kImage};
        for (int col = 0; col < image_cols && x + col < p.width(); col++)
          p.put(x + col, y, char32_t(uint32_t(image_row) << 16 | uint32_t(first_col + col)), style);
        x += image_cols;
        continue;
      }
      const std::string_view text = seg.off & md::kScratchBit
          ? scratch_.view({seg.off & ~md::kScratchBit, seg.len})
          : std::string_view(content_).substr(seg.off, seg.len);
      Style style = ink_style(Style{th.text, bg}, seg.ink, th);
      if (seg.attr & md::kAttrBold) style.a |= attr::kBold;
      if (seg.attr & md::kAttrItalic) style.a |= attr::kItalic;
      if (seg.attr & md::kAttrDim) style.a |= attr::kDim;
      if (seg.attr & md::kAttrStrike) style.a |= attr::kStrike;
      apply_paint(style, seg.paint, th);
      // To be read, not clicked: its links never join the chat's hit map.
      x += p.text_clipped(x, y, text, style, std::max(0, p.width() - x));
    }
  }
}

}  // namespace mico
