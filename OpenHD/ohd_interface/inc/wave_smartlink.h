#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace wave {
struct Measurement {
  uint32_t serial{}, profile{}, window_us{}, expected{}, missing{};
  uint64_t received_us{};
  bool fresh(uint64_t now) const {
    return profile && now >= received_us && now - received_us < 600000;
  }
};

// One instance per camera in OpenHD. Limits belong to the confirmed
// transport profile. A recommendation never changes the radio profile.
class SmartLink {
 public:
  SmartLink(uint32_t profile, uint32_t minimum, uint32_t initial,
            uint32_t maximum)
      : profile_(profile), floor_(minimum), rate_(initial), cap_(maximum) {
    if (!profile || !minimum || initial < minimum || initial > maximum)
      throw std::invalid_argument("invalid Wave budget");
  }
  uint32_t update(const Measurement& m, uint64_t now) {
    if (!m.fresh(now) || m.profile != profile_ || !m.serial ||
        m.missing > m.expected || !m.window_us || m.window_us > 600000) {
      clean_ = 0;
      return rate_ = floor_;
    }
    if (m.serial <= last_) return rate_;
    if (m.serial != last_ + 1) clean_ = 0;
    last_ = m.serial;
    if (m.expected < 10) {
      clean_ = 0;
    } else if (uint64_t(m.missing) * 100 >= uint64_t(m.expected) * 3) {
      clean_ = 0;
      rate_ = std::max(floor_, rate_ - std::max(1u, rate_ / 5));
    } else if (m.missing) {
      clean_ = 0;
    } else if (++clean_ >= 5) {
      clean_ = 0;
      rate_ += std::min(cap_ - rate_, std::max(1u, rate_ / 20));
    }
    return rate_;
  }

 private:
  uint32_t profile_, floor_, rate_, cap_, last_{}, clean_{};
};
}  // namespace wave
