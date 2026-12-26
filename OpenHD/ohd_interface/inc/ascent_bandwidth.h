#pragma once
#include <algorithm>
#include <mutex>
#include <cstdint>

namespace openhd {
// P401 is an ordered byte stream. Measure missing RTP packets separately
// from radio LDPC errors. Drop the sequence baseline across outages.
class AscentLoss {
 public:
  void receive(const uint8_t* rtp, size_t size, int64_t now) {
    if (size < 12 || rtp[0] >> 6 != 2) return;
    const uint16_t seq = (rtp[2] << 8) | rtp[3];
    const uint32_t source = (uint32_t(rtp[8]) << 24) | (rtp[9] << 16) |
                            (rtp[10] << 8) | rtp[11];
    std::lock_guard<std::mutex> guard(lock);
    if (last >= 0 && now - last < 1000 && source == ssrc) {
      uint16_t delta = seq - previous;
      if (!delta || delta > 65500) return;
      if (delta <= 4096) missing += delta - 1;
    }
    last = now;
    previous = seq;
    ssrc = source;
    ++received;
  }
  int sample() {
    std::lock_guard<std::mutex> guard(lock);
    const auto total = received + missing;
    const int result = total ? int((100ULL * missing + total / 2) / total) : -1;
    missing = received = 0;
    return result;
  }
 private:
  std::mutex lock;
  uint32_t received = 0, missing = 0, ssrc = 0;
  uint16_t previous = 0;
  int64_t last = -1;
};

// CX485 associations start narrow. A successful SET is not confirmation:
// require the live air TX gear (or the local RX gear with older transmitters).
class AscentBandwidth {
 public:
  static constexpr int none = -1;
  void configure(int mode, int width) {
    *this = AscentBandwidth{};
    automatic = mode == 1;
    ceiling = automatic && width == -1 ? 5 : width;
    if (mode < 0 || ceiling < 2 || ceiling > 5) ceiling = none;
    desired = automatic ? std::min(4, ceiling) : ceiling;
  }

  int tick(int64_t now, bool connected, bool video, int mcs, int actual,
           bool telemetry = false) {
    if (ceiling == none) return none;
    if (telemetry) last_telemetry = now;
    if (!connected) {
      last_telemetry = -1;
      online = false;
      strong = weak = 0;
      // Changing to/from 40 MHz briefly re-forms the association.
      if (trial && now >= trial) rollback(now);
      return none;
    }
    if (!online) {
      online = true;
      if (!trial) {
        if (now >= cooldown) desired = automatic ? std::min(4, ceiling) : ceiling;
        next = now + 500;
        reapply = true;
        failures = 0;
      }
    }
    if (trial) {
      if (now >= settle && actual == desired && video) {
        trial = 0;
        failures = 0;
      } else if (now < trial) {
        return none;
      } else if (actual == desired && last_telemetry >= 0 &&
                 now - last_telemetry < 1600) {
        // A camera may be paused (including thermal shutdown) while RF
        // and telemetry remain healthy. Do not chase this down to 5 MHz.
        trial = 0;
        failures = 0;
      } else if (actual >= 2 && actual <= 5 && video && ++failures < 3) {
        trial = 0;
        reapply = true;
        next = now;
      } else {
        rollback(now);
      }
    }
    if (now < next) return none;
    const bool known = actual >= 2 && actual <= 5;
    if (known) previous = actual;
    if (reapply) return desired;
    if (!video) {
      strong = weak = 0;
      return none;
    }
    // A rapid re-association may not show up between two stats samples.
    if (known && actual != desired) return desired;
    if (!automatic) return now >= cooldown && desired != ceiling ? ceiling : none;
    if (mcs < -2 || mcs > 15) {
      strong = weak = 0;
      return none;
    }
    if (mcs >= 8 && now >= cooldown && desired < ceiling) {
      if (!strong) strong = now;
      if (now - strong >= 5000) return desired + 1;
    } else strong = 0;
    if (mcs <= 3 && desired > 2) {
      if (!weak) weak = now;
      if (now - weak >= 1500) {
        cooldown = now + 30000;
        return desired - 1;
      }
    } else weak = 0;
    return none;
  }

  void result(int64_t now, int width, int rc) {
    if (rc) {
      next = now + 2000;
      desired = width;
      reapply = true;
      if (++failures >= 3) rollback(now);
      return;
    }
    desired = width;
    reapply = false;
    strong = weak = 0;
    settle = now + 1500;
    trial = now + 4500;
    next = now + (width == 5 ? 8000 : 5000);
  }
 private:
  void rollback(int64_t now) {
    // Limit repeated retunes if a particular air unit cannot go wider.
    const bool unchanged = desired == previous;
    desired = std::min(previous, ceiling);
    trial = strong = weak = failures = 0;
    cooldown = now + 60000;
    reapply = true;
    next = unchanged ? now + 10000 : now;
  }
  int ceiling = none, desired = none, previous = 2, failures = 0;
  bool automatic = false, online = false, reapply = false;
  int64_t next = 0, trial = 0, settle = 0, last_telemetry = -1;
  int64_t strong = 0, weak = 0, cooldown = 0;
};
}  // namespace openhd
