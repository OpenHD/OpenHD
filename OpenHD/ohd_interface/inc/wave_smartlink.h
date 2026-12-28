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

// Begin the loss timer on the first submitted video after an idle period.
// A heartbeat with no video cannot renew the timer.
struct Activity {
  uint64_t last_tx{}, reference{};
  bool outage(uint64_t now, bool sending, const Measurement& m) {
    if (sending) {
      if (!last_tx || now - last_tx >= 600000) reference = now;
      last_tx = now;
    }
    if (m.fresh(now) && m.expected)
      reference = std::max(reference, m.received_us);
    return sending && now - reference >= 600000;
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
  // Start close to the normal OpenHD load even on a large bench budget.
  static uint32_t startup(uint32_t minimum, uint32_t maximum) {
    if (!minimum || minimum > maximum)
      throw std::invalid_argument("invalid start");
    return std::clamp(13000u, minimum, minimum + (maximum - minimum) / 2);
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
    const bool fast = cap_ >= 26000 && (m.expected >= 100 || rate_ < 10000);
    if (m.expected < 10) {
      clean_ = 0;
    } else if (uint64_t(m.missing) * 100 >= uint64_t(m.expected) * 3) {
      clean_ = 0;
      rate_ = std::max(floor_, rate_ - std::max(1u, rate_ / 5));
    } else if (uint64_t(m.missing) * 100 >= m.expected) {
      clean_ = 0;
      rate_ = std::max(floor_, rate_ - std::max(1u, rate_ / 20));
    } else if (m.missing && uint64_t(m.missing) * 500 > m.expected) {
      clean_ = 0;
    } else if (++clean_ >= (fast ? 3u : 5u)) {
      clean_ = 0;
      // Grow quickly with ample samples, then probe in smaller steps.
      const unsigned divisor = fast ? (rate_ < 32000 ? 5 : 10) : 20;
      rate_ += std::min(cap_ - rate_, std::max(1u, rate_ / divisor));
    }
    return rate_;
  }

 private:
  uint32_t profile_, floor_, rate_, cap_, last_{}, clean_{};
};
}  // namespace wave
