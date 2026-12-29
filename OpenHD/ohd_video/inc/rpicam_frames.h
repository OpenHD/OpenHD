#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace openhd {
// Native-endian length and keyframe flag on the private parent/child pipe.
// Never infer encoder boundaries from read sizes or idle time.
class CameraFrames {
 public:
  bool complete() const { return header_bytes == 0; }

  template <class Emit>
  bool push(const uint8_t* p, size_t n, Emit emit) {
    while (n) {
      if (header_bytes < sizeof(header)) {
        auto take = std::min(n, sizeof(header) - header_bytes);
        std::memcpy(reinterpret_cast<uint8_t*>(&header) + header_bytes, p,
                    take);
        p += take;
        n -= take;
        header_bytes += take;
        if (header_bytes != sizeof(header)) continue;
        size = header & 0x7fffffffu;
        if (!size || size > 16 * 1024 * 1024) {
          header_bytes = 0;
          return false;
        }
        // Borrow the read buffer synchronously for complete records.
        if (n >= size) {
          emit(p, size, (header >> 31) != 0);
          header_bytes = 0;
          p += size;
          n -= size;
          continue;
        }
        payload.clear();
        payload.reserve(size);
      }
      auto take = std::min(n, size - payload.size());
      payload.insert(payload.end(), p, p + take);
      p += take;
      n -= take;
      if (payload.size() == size) {
        emit(static_cast<const uint8_t*>(payload.data()), size,
             (header >> 31) != 0);
        header_bytes = 0;
      }
    }
    return true;
  }

 private:
  uint32_t header = 0;
  size_t header_bytes = 0, size = 0;
  std::vector<uint8_t> payload;
};
}  // namespace openhd
