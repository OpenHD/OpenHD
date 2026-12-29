#include <iostream>

#include "rpicam_frames.h"

int main() {
  std::vector<uint8_t> bytes;
  auto append = [&](uint32_t n, bool key) {
    uint32_t header = n | (key ? 0x80000000u : 0u);
    auto p = reinterpret_cast<const uint8_t*>(&header);
    bytes.insert(bytes.end(), p, p + 4);
    bytes.insert(bytes.end(), n, key ? 0x65 : 0x41);
  };
  append(9, true);
  append(13, false);
  auto test = [&](size_t split, int wanted) {
    openhd::CameraFrames frames;
    int seen = 0;
    bool ok = true;
    auto receive = [&](const uint8_t* p, size_t n, bool key) {
      ok &= key == (seen == 0) && n == (seen == 0   ? 9u
                                        : seen == 1 ? 13u
                                                    : 200000u);
      ok &= std::all_of(p, p + n,
                        [&](auto v) { return v == (key ? 0x65 : 0x41); });
      ++seen;
    };
    return frames.push(bytes.data(), split, receive) &&
           frames.complete() ==
               (split == 0 || split == 13 || split == 30 || split == 200034) &&
           seen == ((split >= 13) + (split >= 30) + (split >= 200034)) &&
           frames.push(bytes.data() + split, bytes.size() - split, receive) &&
           frames.complete() && ok && seen == wanted;
  };
  for (size_t i = 0; i <= bytes.size(); ++i)
    if (!test(i, 2)) return 1;
  append(200000, false);
  if (!test(65536, 3) || !test(bytes.size(), 3)) return 2;
  for (uint32_t header : {0u, 0x80000000u, 16777217u, 0xffffffffu}) {
    openhd::CameraFrames frames;
    if (frames.push(reinterpret_cast<uint8_t*>(&header), 4,
                    [](auto...) { std::abort(); }))
      return 3;
  }
  std::cout << "camera records OK\n";
}
