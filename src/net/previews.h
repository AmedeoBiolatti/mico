#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "api/client.h"

// Pictures made smaller for the web view: a screenshot is shown a few hundred
// pixels wide, and weighs many times what it needs to for that. Decoded, scaled
// and encoded on worker threads, never in the daemon's loop, and kept a while:
// a phone drops the page from memory often, and asks again.
namespace mico {

class Previews {
 public:
  Previews() = default;
  ~Previews();
  Previews(const Previews&) = delete;
  Previews& operator=(const Previews&) = delete;

  // api::MakePreview. The threads start with the first picture that needs them.
  std::shared_ptr<const api::Preview> ask(std::string_view data, bool base64, int max_w, int max_h);
  // Readable once a picture is done, until drain(); -1 before the first.
  int fd() const;
  void drain();

 private:
  struct Shared;
  struct Kept {
    size_t hash = 0, size = 0;
    int max_w = 0, max_h = 0;
    std::shared_ptr<const api::Preview> made;
  };
  void trim();

  std::shared_ptr<Shared> shared_;  // with the threads, which outlive this
  std::vector<Kept> kept_;          // last used last
};

}  // namespace mico
