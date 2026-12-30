#include "math/picture.h"

#include <dlfcn.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "base/base64.h"
#include "base/parallel.h"
#include "math/deflate.h"

#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#define STBI_MAX_DIMENSIONS 16384
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "third_party/stb_image.h"
#pragma GCC diagnostic pop

namespace mico::math {
namespace {

constexpr size_t kMaxBytes = 48u << 20;     // an encoded image larger than this is not shown
constexpr uint64_t kMaxPixels = 40'000'000;  // nor one that decodes larger

bool write_all(int fd, const void* p, size_t n) {
  const char* c = static_cast<const char*>(p);
  while (n) {
    const ssize_t k = write(fd, c, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return false;
    c += k;
    n -= size_t(k);
  }
  return true;
}

// Area-averaged resize, in premultiplied alpha so transparent pixels do not
// darken the edges they border. Separable: each source row is averaged across
// once, and added into the one or two output rows it overlaps.
std::vector<uint8_t> resize(const uint8_t* src, int sw, int sh, int tw, int th) {
  // Each output column's source columns and their weights (summing to one).
  struct Tap {
    int from, n;  // source columns from..from+n-1, their weights from wts[at]
    size_t at;
  };
  std::vector<Tap> taps(static_cast<size_t>(tw));
  std::vector<float> wts;
  const double fx = double(sw) / tw, fy = double(sh) / th;
  for (int x = 0; x < tw; x++) {
    const double x0 = x * fx, x1 = (x + 1) * fx;
    const int a = int(x0), b = std::min(sw, int(std::ceil(x1)));
    taps[size_t(x)] = Tap{a, b - a, wts.size()};
    for (int sx = a; sx < b; sx++)
      wts.push_back(float((std::min(x1, double(sx + 1)) - std::max(x0, double(sx))) / fx));
  }

  std::vector<float> across(size_t(tw) * 4), acc(size_t(tw) * 4, 0.f);
  std::vector<uint8_t> out(size_t(tw) * size_t(th) * 4, 0);
  const auto emit = [&](int y) {
    uint8_t* o = &out[size_t(y) * size_t(tw) * 4];
    for (int x = 0; x < tw; x++) {
      const float* q = &acc[size_t(x) * 4];
      const float a = q[3];
      if (a > 0) {
        o[x * 4] = uint8_t(std::clamp(q[0] / a, 0.f, 255.f) + 0.5f);
        o[x * 4 + 1] = uint8_t(std::clamp(q[1] / a, 0.f, 255.f) + 0.5f);
        o[x * 4 + 2] = uint8_t(std::clamp(q[2] / a, 0.f, 255.f) + 0.5f);
      }
      o[x * 4 + 3] = uint8_t(std::clamp(a * 255.f, 0.f, 255.f) + 0.5f);
    }
    std::fill(acc.begin(), acc.end(), 0.f);
  };
  int y = 0;
  for (int sy = 0; sy < sh && y < th; sy++) {
    const uint8_t* row = &src[size_t(sy) * size_t(sw) * 4];
    for (int x = 0; x < tw; x++) {
      const Tap& t = taps[size_t(x)];
      float r = 0, g = 0, b = 0, al = 0;
      for (int k = 0; k < t.n; k++) {
        const uint8_t* px = row + size_t(t.from + k) * 4;
        const float pa = px[3] * (1.f / 255.f) * wts[t.at + size_t(k)];
        r += px[0] * pa, g += px[1] * pa, b += px[2] * pa, al += pa;
      }
      float* q = &across[size_t(x) * 4];
      q[0] = r, q[1] = g, q[2] = b, q[3] = al;
    }
    // This source row's share of each output row it overlaps.
    for (;;) {
      const double y0 = y * fy, y1 = (y + 1) * fy;
      const float wy = float((std::min(y1, double(sy + 1)) - std::max(y0, double(sy))) / fy);
      if (wy > 0)
        for (size_t i = 0; i < acc.size(); i++) acc[i] += across[i] * wy;
      if (y1 > double(sy + 1) + 1e-9) break;  // the output row goes on below
      emit(y++);
      if (y >= th || y * fy >= double(sy + 1)) break;
    }
  }
  while (y < th) emit(y++);
  return out;
}

}  // namespace

bool base64_decode(std::string_view in, std::string& out) { return mico::base64_decode(in, out); }

void base64_encode(const uint8_t* p, size_t n, std::string& out) {
  static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const size_t start = out.size();
  out.resize(start + (n + 2) / 3 * 4);
  char* o = out.data() + start;
  size_t i = 0;
  for (; i + 3 <= n; i += 3, o += 4) {
    const uint32_t v = uint32_t(p[i]) << 16 | uint32_t(p[i + 1]) << 8 | p[i + 2];
    o[0] = kB64[v >> 18], o[1] = kB64[(v >> 12) & 63], o[2] = kB64[(v >> 6) & 63], o[3] = kB64[v & 63];
  }
  if (i < n) {
    const uint32_t v = uint32_t(p[i]) << 16 | (i + 1 < n ? uint32_t(p[i + 1]) << 8 : 0);
    o[0] = kB64[v >> 18], o[1] = kB64[(v >> 12) & 63];
    o[2] = i + 1 < n ? kB64[(v >> 6) & 63] : '=';
    o[3] = '=';
  }
}

namespace {

// WebP, which stb does not read. Its size is in the header (RIFF, then a VP8,
// VP8L or VP8X chunk); the pixels come from the system's libwebp, loaded when
// there is one to load.
bool is_webp(std::string_view b) {
  return b.size() >= 30 && b.compare(0, 4, "RIFF") == 0 && b.compare(8, 4, "WEBP") == 0;
}

bool webp_size(std::string_view b, int* w, int* h) {
  if (!is_webp(b)) return false;
  const auto* p = reinterpret_cast<const uint8_t*>(b.data());
  if (b.compare(12, 4, "VP8 ") == 0) {
    // A key frame: its start code, then 14 bits of each side.
    if (p[23] != 0x9d || p[24] != 0x01 || p[25] != 0x2a) return false;
    *w = (p[26] | p[27] << 8) & 0x3fff;
    *h = (p[28] | p[29] << 8) & 0x3fff;
  } else if (b.compare(12, 4, "VP8L") == 0) {
    if (p[20] != 0x2f) return false;
    const uint32_t v = uint32_t(p[21]) | uint32_t(p[22]) << 8 | uint32_t(p[23]) << 16 | uint32_t(p[24]) << 24;
    *w = int(v & 0x3fff) + 1;
    *h = int(v >> 14 & 0x3fff) + 1;
  } else if (b.compare(12, 4, "VP8X") == 0) {
    *w = (p[24] | p[25] << 8 | p[26] << 16) + 1;
    *h = (p[27] | p[28] << 8 | p[29] << 16) + 1;
  } else {
    return false;
  }
  return *w > 0 && *h > 0;
}

// libwebp's WebPDecodeRGBAInto(data, size, output, output_size, stride): the
// decoded pixels, straight alpha, or null.
using WebPDecodeRGBAInto = uint8_t* (*)(const uint8_t*, size_t, uint8_t*, size_t, int);

WebPDecodeRGBAInto webp_decoder() {
  static const WebPDecodeRGBAInto fn = [] {
    for (const char* name : {"libwebp.so.7", "libwebp.so.6", "libwebp.so"})
      if (void* lib = dlopen(name, RTLD_NOW | RTLD_LOCAL))
        if (void* sym = dlsym(lib, "WebPDecodeRGBAInto")) return reinterpret_cast<WebPDecodeRGBAInto>(sym);
    return WebPDecodeRGBAInto(nullptr);
  }();
  return fn;
}

// Its encoder: WebPEncodeRGBA(rgba, width, height, stride, quality, output)
// gives the size of what it allocated at *output, 0 when it failed; WebPFree
// lets that go.
struct WebPEncoder {
  size_t (*encode)(const uint8_t*, int, int, int, float, uint8_t**) = nullptr;
  void (*release)(void*) = nullptr;
};

const WebPEncoder& webp_encoder() {
  static const WebPEncoder e = [] {
    WebPEncoder found;
    for (const char* name : {"libwebp.so.7", "libwebp.so.6", "libwebp.so"}) {
      void* lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
      if (!lib) continue;
      found.encode = reinterpret_cast<decltype(found.encode)>(dlsym(lib, "WebPEncodeRGBA"));
      found.release = reinterpret_cast<decltype(found.release)>(dlsym(lib, "WebPFree"));
      if (found.encode && found.release) return found;
    }
    return WebPEncoder{};
  }();
  return e;
}

// A JPEG's EXIF orientation, 1 to 8: how its pixels are to be turned to be
// seen upright. 1, as they are, when it says nothing.
int orientation(std::string_view b) {
  const auto* p = reinterpret_cast<const uint8_t*>(b.data());
  if (b.size() < 4 || p[0] != 0xFF || p[1] != 0xD8) return 1;
  for (size_t at = 2; at + 4 <= b.size() && p[at] == 0xFF;) {
    const uint8_t marker = p[at + 1];
    const size_t len = size_t(p[at + 2]) << 8 | p[at + 3];
    if (marker == 0xDA || len < 2 || at + 2 + len > b.size()) break;  // the pixels, or cut short
    const std::string_view seg = b.substr(at + 4, len - 2);
    at += 2 + len;
    if (marker != 0xE1 || !seg.starts_with(std::string_view("Exif\0\0", 6))) continue;
    // A TIFF file: its byte order, then a directory of 12-byte entries.
    const std::string_view t = seg.substr(6);
    if (t.size() < 8) return 1;
    const bool little = t[0] == 'I';
    const auto num = [&](size_t i, int n) {
      uint32_t v = 0;
      for (int k = 0; k < n; k++) v |= uint32_t(uint8_t(t[i + size_t(k)])) << (8 * (little ? k : n - 1 - k));
      return v;
    };
    const size_t dir = num(4, 4);
    if (dir > t.size() - 2) return 1;
    const size_t entries = num(dir, 2);
    for (size_t i = 0, e = dir + 2; i < entries && e + 12 <= t.size(); i++, e += 12)
      if (num(e, 2) == 0x0112) {
        const uint32_t v = num(e + 8, 2);
        return v >= 1 && v <= 8 ? int(v) : 1;
      }
    return 1;
  }
  return 1;
}

// `px` (w by h) turned as orientation `o` says; w and h become the turned
// picture's.
std::vector<uint8_t> turned(std::vector<uint8_t> px, int& w, int& h, int o) {
  if (o <= 1) return px;
  const int sw = w, sh = h;
  if (o >= 5) std::swap(w, h);
  std::vector<uint8_t> out(px.size());
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      int sx = o >= 5 ? y : x, sy = o >= 5 ? x : y;
      if (o == 2 || o == 3 || o == 7 || o == 8) sx = sw - 1 - sx;
      if (o == 3 || o == 4 || o == 6 || o == 7) sy = sh - 1 - sy;
      memcpy(&out[(size_t(y) * size_t(w) + size_t(x)) * 4], &px[(size_t(sy) * size_t(sw) + size_t(sx)) * 4], 4);
    }
  return out;
}

}  // namespace

bool image_size(std::string_view bytes, int* w, int* h) {
  if (bytes.empty() || bytes.size() > kMaxBytes) return false;
  int iw = 0, ih = 0, comp = 0;
  if (is_webp(bytes)) {
    if (!webp_size(bytes, &iw, &ih) || uint64_t(iw) * uint64_t(ih) > kMaxPixels) return false;
    *w = iw;
    *h = ih;
    return true;
  }
  if (!stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), int(bytes.size()), &iw, &ih, &comp))
    return false;
  if (iw <= 0 || ih <= 0 || uint64_t(iw) * uint64_t(ih) > kMaxPixels) return false;
  *w = iw;
  *h = ih;
  return true;
}

namespace {

// Decoded pixels in memory the decoding child wrote straight into: no pipe
// to carry them back, nor copies on either side of it.
struct Decoded {
  uint8_t* px = nullptr;
  size_t n = 0;
  int w = 0, h = 0;
  Decoded() = default;
  Decoded(const Decoded&) = delete;
  Decoded& operator=(const Decoded&) = delete;
  ~Decoded() {
    if (px) munmap(px, n);
  }
};

bool decode_shared(std::string_view bytes, Decoded& out) {
  if (bytes.empty() || bytes.size() > kMaxBytes) return false;
  // Cheap checks first: dimensions from the header, without decoding.
  int iw = 0, ih = 0;
  if (!image_size(bytes, &iw, &ih)) return false;
  const bool webp = is_webp(bytes);
  const size_t n = size_t(iw) * size_t(ih) * 4;
  void* mem = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return false;
  out.px = static_cast<uint8_t*>(mem);
  out.n = n;

  int fds[2];
  if (pipe(fds) != 0) return false;
  const pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return false;
  }
  if (pid == 0) {
    // The child: decode into the shared pixels, say how big, and go. A bad
    // image can only kill this process.
    close(fds[0]);
    rlimit cpu{5, 5};
    setrlimit(RLIMIT_CPU, &cpu);
    int cw = iw, ch = ih, k = 0;
    if (webp) {
      // Straight into the shared pixels, at the size the header gave: a file
      // that says otherwise is refused by the decoder.
      const WebPDecodeRGBAInto decode = webp_decoder();
      if (!decode || !decode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                             static_cast<uint8_t*>(mem), n, iw * 4))
        _exit(1);
    } else {
      stbi_uc* px = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), int(bytes.size()),
                                          &cw, &ch, &k, 4);
      if (!px || cw != iw || ch != ih) _exit(1);
      memcpy(mem, px, n);
    }
    const int32_t dims[2] = {cw, ch};
    _exit(write_all(fds[1], dims, sizeof dims) ? 0 : 1);
  }
  close(fds[1]);
  int32_t dims[2] = {0, 0};
  size_t got = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool timed_out = false;
  while (got < sizeof dims) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
    if (left <= 0) { timed_out = true; break; }
    pollfd p{fds[0], POLLIN, 0};
    const int r = poll(&p, 1, int(left));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) { timed_out = true; break; }
    const ssize_t k = read(fds[0], reinterpret_cast<char*>(dims) + got, sizeof dims - got);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) break;
    got += size_t(k);
  }
  close(fds[0]);
  if (timed_out) kill(pid, SIGKILL);
  int status = 0;
  waitpid(pid, &status, 0);
  if (timed_out || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || got != sizeof dims) return false;
  if (dims[0] != iw || dims[1] != ih) return false;
  out.w = iw;
  out.h = ih;
  return true;
}

}  // namespace

bool decode_image(std::string_view bytes, std::vector<uint8_t>& rgba, int* w, int* h) {
  Decoded d;
  if (!decode_shared(bytes, d)) return false;
  rgba.assign(d.px, d.px + d.n);
  *w = d.w;
  *h = d.h;
  return true;
}

bool shown_size(std::string_view bytes, int* w, int* h) {
  if (!image_size(bytes, w, h)) return false;
  if (orientation(bytes) >= 5) std::swap(*w, *h);
  return true;
}

bool can_shrink() { return webp_decoder() && webp_encoder().encode; }

bool shrink_image(std::string_view bytes, int max_w, int max_h, std::string& webp) {
  webp.clear();
  constexpr float kQuality = 80;  // a screenshot's text still reads
  if (max_w < 1 || max_h < 1 || !can_shrink()) return false;
  Decoded d;
  if (!decode_shared(bytes, d)) return false;
  const int o = orientation(bytes);
  if (o >= 5) std::swap(max_w, max_h);  // fitted lying down, then turned
  const double k = std::min({1.0, double(max_w) / d.w, double(max_h) / d.h});
  int w = std::max(1, int(std::lround(d.w * k))), h = std::max(1, int(std::lround(d.h * k)));
  const std::vector<uint8_t> px = turned(resize(d.px, d.w, d.h, w, h), w, h, o);
  const WebPEncoder& enc = webp_encoder();
  uint8_t* out = nullptr;
  const size_t n = enc.encode(px.data(), w, h, w * 4, kQuality, &out);
  if (n) webp.assign(reinterpret_cast<const char*>(out), n);
  if (out) enc.release(out);
  return n > 0;
}

const Image* picture(const std::string& key, const std::function<bool(std::string&)>& load,
                     int max_cols, int max_rows, const std::string& copy, bool enlarge) {
  const Config& cfg = config();
  if (!cfg.enabled || max_cols < 2 || max_rows < 1) return nullptr;
  const std::string full = std::string(enlarge ? "picz:" : "pic:") + std::to_string(max_cols) + "x" +
                           std::to_string(max_rows) + ":" + key;
  if (const Image* im = cached(full)) return im;
  // What could not be read is not tried again on every relayout.
  static std::unordered_set<std::string> failed;
  if (failed.count(key)) return nullptr;
  std::string bytes;
  int w = 0, h = 0;
  if (!load(bytes) || !image_size(bytes, &w, &h)) {
    if (failed.size() > 4096) failed.clear();
    failed.insert(key);
    return nullptr;
  }
  const int cw = cfg.cell_w, ch = cfg.cell_h;
  const double scale = std::min({enlarge ? 8.0 : 1.0, double(max_cols * cw) / w, double(max_rows * ch) / h});
  const int tw = std::max(1, int(std::lround(w * scale))), th = std::max(1, int(std::lround(h * scale)));

  // Laid out from its size alone: the pixels wait until a terminal needs
  // them, so opening a chat full of screenshots decodes none of them.
  Image im;
  im.cols = (tw + cw - 1) / cw;
  im.rows = (th + ch - 1) / ch;
  im.w = im.cols * cw;
  im.h = im.rows * ch;
  im.fit_w = tw;
  im.fit_h = th;
  im.src_w = w;
  im.src_h = h;
  im.encoded = std::make_shared<const std::string>(std::move(bytes));
  im.display = true;
  im.src = key;
  im.copy = copy;
  return store(full, std::move(im));
}

namespace {

// Decoded pictures, most recently used last, and what their pixels (and
// kitty payloads) hold in all. A chat full of screenshots holds a few of
// them decoded, not all.
constexpr size_t kPixelBudget = 32u << 20;
std::vector<uint32_t>& resident() {
  static std::vector<uint32_t> r;
  return r;
}

// The decoded pixels fitted to the picture: scaled to its fitted size, in
// the top left corner of its whole cells.
std::vector<uint8_t> fit(const Image& im, const Decoded& d) {
  const int tw = im.fit_w, th = im.fit_h;
  if (tw == im.w && th == im.h && d.w == tw && d.h == th) return std::vector<uint8_t>(d.px, d.px + d.n);
  const std::vector<uint8_t> scaled = (tw == d.w && th == d.h) ? std::vector<uint8_t>() : resize(d.px, d.w, d.h, tw, th);
  const uint8_t* fitted = scaled.empty() ? d.px : scaled.data();
  std::vector<uint8_t> out(size_t(im.w) * size_t(im.h) * 4, 0);
  for (int y = 0; y < th && y < im.h; y++)
    memcpy(&out[size_t(y) * size_t(im.w) * 4], fitted + size_t(y) * size_t(tw) * 4, size_t(std::min(tw, im.w)) * 4);
  return out;
}

// Marks `im` used last, and has the pictures used longest ago give back
// their pixels and payloads while the whole is over budget. Their ids stay;
// the terminals that were sent them keep them.
void remember(const Image& im) {
  auto& r = resident();
  if (const auto it = std::find(r.begin(), r.end(), im.id); it != r.end()) r.erase(it);
  r.push_back(im.id);
  size_t total = 0;
  for (size_t i = 0; i < r.size();) {
    const Image* p = find(r[i]);
    if (!p || !p->encoded) {
      r.erase(r.begin() + ptrdiff_t(i));
      continue;
    }
    total += p->rgba.size() + p->wire.size();
    i++;
  }
  while (total > (config().conserve ? kPixelBudget / 4 : kPixelBudget) && r.size() > 1) {
    const Image* p = find(r.front());
    if (p) {
      total -= std::min(total, p->rgba.size() + p->wire.size());
      std::vector<uint8_t>().swap(p->rgba);
      std::string().swap(p->wire);
      p->wire_png = false;
    }
    r.erase(r.begin());
  }
}

// Pictures prepared for kitty off the UI thread: decoded (in a child, as
// decode_image does), fitted, compressed and put in base64 by a few workers.
// Last asked, first done: while scrolling, what is on screen now.
struct Job {
  uint32_t id = 0;
  std::shared_ptr<const std::string> encoded;
  std::vector<uint8_t> rgba;  // given when the pixels are at hand: no decode
  int w = 0, h = 0, fit_w = 0, fit_h = 0;
  std::string wire;
  bool ok = false;
};

struct Workers {
  std::mutex mu;
  std::condition_variable cv;
  // Move nodes between lists without allocating on the worker, even
  // when the result is an allocation failure.
  std::list<Job> todo, done;
  size_t busy = 0;
  // The UI thread's own: ids queued or under way, and ids that failed.
  std::unordered_set<uint32_t> asked, failed;

  void run() {
    for (;;) {
      std::list<Job> current;
      {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return !todo.empty(); });
        current.splice(current.end(), todo, std::prev(todo.end()));
        busy++;
      }
      Job& j = current.front();
      try {
        if (j.rgba.empty()) {
          Decoded d;
          if (decode_shared(*j.encoded, d)) {
            Image shape;
            shape.w = j.w, shape.h = j.h, shape.fit_w = j.fit_w, shape.fit_h = j.fit_h;
            j.rgba = fit(shape, d);
          }
        }
        if (!j.rgba.empty()) {
          const std::string z = zlib_compress(j.rgba.data(), j.rgba.size());
          base64_encode(reinterpret_cast<const uint8_t*>(z.data()), z.size(), j.wire);
          j.ok = true;
        }
      } catch (const std::bad_alloc&) {
        j.ok = false;
      }
      std::lock_guard<std::mutex> lock(mu);
      busy--;
      done.splice(done.end(), current);
    }
  }
};

Workers* active_workers = nullptr;

Workers* workers() {
  // Never torn down: the threads sleep until the process ends. A failed
  // first attempt can be retried on a later frame.
  if (active_workers) return active_workers;
  try {
    auto p = std::make_unique<Workers>();
    const unsigned n = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 3u);
    for (unsigned i = 0; i < n; i++) {
      if (start_detached([pool = p.get()] { pool->run(); })) continue;
      if (!i) return nullptr;
      break;
    }
    active_workers = p.release();
  } catch (const std::bad_alloc&) {}
  return active_workers;
}

// Pictures waiting longer than this many newer ones have scrolled past: not
// worth decoding any more. Asked for again, they are queued again.
constexpr size_t kMaxQueued = 12;

// A PNG small enough to send as it is: kitty decodes it, and nothing here
// has to.
bool kitty_takes(const Image& im) {
  const std::string& e = *im.encoded;
  return e.size() <= (8u << 20) && e.size() > 8 && e.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0 &&
         uint64_t(im.src_w) * uint64_t(im.src_h) <= 24'000'000;
}

}  // namespace

bool pixels(const Image& im) {
  if (!im.encoded) return true;
  if (im.rgba.empty()) {
    Decoded d;
    if (!decode_shared(*im.encoded, d)) return false;
    im.rgba = fit(im, d);
  }
  remember(im);
  return true;
}

bool kitty_wire(const Image& im) {
  if (!im.encoded) return true;
  if (!im.wire.empty()) {
    remember(im);
    return true;
  }
  if (kitty_takes(im)) {
    base64_encode(reinterpret_cast<const uint8_t*>(im.encoded->data()), im.encoded->size(), im.wire);
    im.wire_png = true;
    remember(im);
    return true;
  }
  if (!workers()) return false;
  Workers& wk = *active_workers;
  if (wk.failed.count(im.id) || wk.asked.count(im.id)) return false;
  Job j;
  j.id = im.id;
  j.encoded = im.encoded;
  j.rgba = im.rgba;
  j.w = im.w, j.h = im.h, j.fit_w = im.fit_w, j.fit_h = im.fit_h;
  {
    std::lock_guard<std::mutex> lock(wk.mu);
    while (wk.todo.size() >= (config().conserve ? 2 : kMaxQueued)) {
      wk.asked.erase(wk.todo.front().id);
      wk.todo.pop_front();
    }
    wk.todo.push_back(std::move(j));
  }
  wk.asked.insert(im.id);
  wk.cv.notify_one();
  return false;
}

void cancel_picture_queue() {
  if (!active_workers) return;
  auto& wk = *active_workers;
  std::lock_guard<std::mutex> lock(wk.mu);
  for (const auto& job : wk.todo) wk.asked.erase(job.id);
  wk.todo.clear();
}

bool collect_prepared() {
  if (!active_workers) return false;
  Workers& wk = *active_workers;
  std::list<Job> got;
  {
    std::lock_guard<std::mutex> lock(wk.mu);
    if (wk.done.empty()) return false;
    got.swap(wk.done);
  }
  bool any = false;
  for (Job& j : got) {
    wk.asked.erase(j.id);
    const Image* im = find(j.id);
    if (!im) continue;
    if (!j.ok) {
      wk.failed.insert(j.id);
      continue;
    }
    if (im->wire.empty()) {
      im->wire = std::move(j.wire);
      im->wire_png = false;
    }
    if (im->rgba.empty()) im->rgba = std::move(j.rgba);
    remember(*im);
    any = true;
  }
  return any;
}

void prefetch(uint32_t id) {
  if (!config().kitty || config().conserve) return;
  if (const Image* im = find(id); im && im->encoded) kitty_wire(*im);
}

bool preparing() {
  if (!active_workers) return false;
  Workers& wk = *active_workers;
  if (wk.asked.empty()) return false;
  std::lock_guard<std::mutex> lock(wk.mu);
  return !wk.todo.empty() || wk.busy > 0 || !wk.done.empty();
}

bool zlib_inflate(const uint8_t* data, size_t n, std::vector<uint8_t>& out) {
  out.clear();
  int len = 0;
  char* p = stbi_zlib_decode_malloc(reinterpret_cast<const char*>(data), int(n), &len);
  if (!p) return false;
  out.assign(p, p + len);
  STBI_FREE(p);
  return true;
}

bool inflate_message(const uint8_t* data, size_t n, size_t limit, std::string& out) {
  out.clear();
  // The sync flush's LEN and NLEN, then an empty final stored block: the
  // inflater stops at a final block rather than reading past the end.
  std::string in(reinterpret_cast<const char*>(data), n);
  in.append("\x00\x00\xff\xff\x01\x00\x00\xff\xff", 9);
  // Deflate expands at most 1032 to 1: the buffer need be no larger, and is
  // never larger than `limit`, which is what stops a small bomb.
  const size_t room = std::min(limit, n * 1032 + 64);
  out.resize(room);
  const int got = stbi_zlib_decode_noheader_buffer(out.data(), int(room), in.data(), int(in.size()));
  if (got < 0) {
    out.clear();
    return false;
  }
  out.resize(size_t(got));
  return true;
}

}  // namespace mico::math
