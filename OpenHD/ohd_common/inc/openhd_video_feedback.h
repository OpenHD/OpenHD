#pragma once

#include <cstdint>
#include <functional>
#include <mutex>

namespace openhd {
// Private MAVLink DATA16 payload on the explicitly configured OpenHD UART.
// The video transport and MAVLink libraries need not depend on each other.
struct VideoFeedback {
  uint32_t sequence = 0;
  uint16_t expected = 0;
  uint16_t missing = 0;
  uint8_t first = 255, second = 255;
  uint8_t flags = 0;  // bit 0 quality sample, bit 1 supports 40 MHz
  uint8_t marker[5] = {'O', 'H', 'V', 'F', 1};
  bool valid() const {
    return marker[0] == 'O' && marker[1] == 'H' && marker[2] == 'V' &&
           marker[3] == 'F' && marker[4] == 1 && flags <= 3 &&
           missing <= expected && (first < 128 || first == 255) &&
           (second == 255 || (second < 128 && second > first));
  }
};
static_assert(sizeof(VideoFeedback) == 16);

class VideoFeedbackPort {
 public:
  static VideoFeedbackPort& ground() {
    static VideoFeedbackPort port;
    return port;
  }
  static VideoFeedbackPort& air() {
    static VideoFeedbackPort port;
    return port;
  }
  using Handler = std::function<bool(const VideoFeedback&)>;
  void bind(Handler handler) {
    std::lock_guard<std::mutex> lock(mutex);
    callback = std::move(handler);
  }
  bool deliver(const VideoFeedback& value) {
    std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    return lock && callback && callback(value);
  }
 private:
  std::mutex mutex;
  Handler callback;
};
}  // namespace openhd
