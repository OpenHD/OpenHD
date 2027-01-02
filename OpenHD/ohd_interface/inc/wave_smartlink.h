#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

namespace wave {
// Reserve one extra parity per full IDR group, never more than 8+2.
// Smooth the measured IDR fraction so a single GOP does not pump the rate.
class PictureBudget {
 public:
  uint32_t apply(uint32_t rate, unsigned parity, uint64_t accepted, uint64_t idr) {
    if (accepted) {
      auto fraction = std::min(idr, accepted) * 256 / accepted;
      share = (3 * share + fraction + 2) / 4;
    }
    const auto overhead = (8 + parity) * 256 + (parity < 2 ? share : 0);
    return static_cast<uint32_t>(uint64_t(rate) * 8 * 256 / overhead);
  }
 private:
  uint64_t share = 0;
};

// Source drops precede radio sequence assignment, so receiver feedback
// cannot detect them. Limit only the encoder, never the MCS or parity.
class LocalBudget {
 public:
  uint32_t apply(uint32_t offered, uint32_t floor, uint64_t accepted,
                 uint64_t full, uint64_t now_us) {
    if (!until_) until_ = now_us + 500000;
    sent_ += accepted;
    dropped_ += full;
    if (now_us >= until_) {
      const auto total = sent_ + dropped_;
      if (total && dropped_ * 100 > total) {
        const auto current = std::min(offered, limit_);
        limit_ = std::max(floor, current - current / 5);
        clean_ = 0;
      } else if (limit_ != UINT32_MAX && total && !dropped_) {
        if (++clean_ >= 2) {
          limit_ += std::max(1u, limit_ / 20);
          if (limit_ >= offered) limit_ = UINT32_MAX;
          clean_ = 0;
        }
      } else {
        clean_ = 0;
      }
      sent_ = dropped_ = 0;
      until_ = now_us + 500000;
    }
    return std::max(floor, std::min(offered, limit_));
  }

 private:
  uint64_t sent_{}, dropped_{}, until_{};
  uint32_t limit_ = UINT32_MAX;
  unsigned clean_{};
};

struct Measurement {
  uint32_t serial{}, profile{}, window_us{}, expected{}, missing{};
  uint64_t received_us{};
  int rssi = -128, snr = -128;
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

struct Radio {
  unsigned mcs = 5, width = 40, parity = 0;
  uint8_t code() const {
    if (mcs > 5 || (width != 20 && width != 40) || parity > 2)
      throw std::invalid_argument(
          "Wave requires MCS0..5, HT20/40, 0..2 parity");
    return uint8_t(1 + mcs + (width == 40 ? 6 : 0));
  }
  uint16_t request() const { return uint16_t(code() | (parity << 8)); }
};

// OpenHD 5 GHz budgets in kbit/s after the radio reserve. Apply the
// shared link ceiling before parity, IDR overhead and camera allocation.
// A lower request takes effect immediately. An upward step needs both
// the LINK/2 acknowledgement and a matching receiver measurement.
class RadioBudget {
 public:
  static uint32_t capacity(unsigned code) {
    constexpr uint32_t rates[] = {4700, 9800, 13200, 16200, 20000, 23000,
                                  7400, 15300, 20600, 25000, 30000, 40000};
    return code >= 1 && code <= 12 ? rates[code - 1] : rates[0];
  }
  static bool matches(const Measurement& report, Radio target,
                      uint16_t applied) {
    return report.profile == target.code() &&
           report.profile == (applied & 255) && (applied & 0x8000);
  }
  void observe(const Measurement& report, Radio target, uint16_t applied,
               uint64_t now) {
    if (matches(report, target, applied) && report.fresh(now) &&
        report.serial && report.expected && report.missing <= report.expected &&
        report.window_us && report.window_us <= 600000)
      confirmed_ = capacity(report.profile);
  }
  uint32_t limit(Radio target, uint16_t applied) {
    confirmed_ = std::min(confirmed_, capacity(target.code()));
    if (applied) confirmed_ = std::min(confirmed_, capacity(applied & 255));
    return confirmed_;
  }

 private:
  // SmartLink starts no higher than MCS2/20.
  uint32_t confirmed_ = capacity(3);
};

// Basis points of pre-FEC loss. Weight by packets, not report count.
// A severe burst must still act immediately, even after a clean second.
class LossWindow {
  unsigned tolerance_;
  struct Count {
    uint32_t expected{}, missing{};
  };
  std::array<Count, 4> history_{};
  unsigned next_ = 0;

 public:
  enum Level { clean, tolerated, hold, reduce, severe };
  explicit LossWindow(unsigned tolerance) : tolerance_(tolerance) {
    if (tolerance > 1000) throw std::invalid_argument("OPENHD_WAVE_LOSS_BP");
  }
  void reset() {
    history_ = {};
    next_ = 0;
  }
  Level add(const Measurement& m) {
    if (uint64_t(m.missing) * 10000 >=
        uint64_t(m.expected) * (tolerance_ + 200)) {
      reset();
      return severe;
    }
    history_[next_++ % history_.size()] = {m.expected, m.missing};
    uint64_t n = 0, gaps = 0;
    for (auto v : history_) {
      n += v.expected;
      gaps += v.missing;
    }
    if (!gaps) return clean;
    // Round the allowed packet count to the nearest whole packet.
    if (gaps * 10000 <= n * tolerance_ + 5000) return tolerated;
    return gaps * 10000 >= n * (tolerance_ + 50) ? reduce : hold;
  }
};

// Width here is the per-frame HT bandwidth on a prepared 20/40 channel.
// The owner remains responsible for the physical channel and sideband.
class Adaptation {
  Radio limit_, current_;
  LossWindow loss_;
  uint32_t last_ = 0;
  unsigned good_ = 0, weak_ = 0, evidence_ = 0;

 public:
  explicit Adaptation(Radio ceiling, unsigned tolerance = 100)
      : limit_(ceiling), current_(ceiling), loss_(tolerance) {
    ceiling.code();
    current_.mcs = std::min(2u, ceiling.mcs);
    current_.width = 20;
    current_.parity = 1;
  }
  void tune(Radio limit, unsigned tolerance) {
    limit_ = limit;
    current_.mcs = std::min(current_.mcs, limit.mcs);
    loss_ = LossWindow(tolerance);
    good_ = weak_ = evidence_ = 0;
  }
  Radio current() const { return current_; }
  Radio update(const Measurement& m, uint64_t now, bool outage) {
    if (outage) {
      current_ = {0, 20, 2};
      loss_.reset();
      good_ = weak_ = evidence_ = 0;
      return current_;
    }
    if (!m.fresh(now) || m.serial <= last_ || !m.expected ||
        !m.window_us || m.window_us > 600000 || m.missing > m.expected ||
        m.profile != current_.code())
      return current_;
    if (m.serial != last_ + 1) {
      good_ = weak_ = evidence_ = 0;
      loss_.reset();
    }
    last_ = m.serial;
    bool signal = m.rssi != -128 && m.snr != -128;
    const bool poor =
        signal && (m.snr < 8 + int(current_.mcs) * 2 || m.rssi < -82);
    const auto loss = loss_.add(m);
    const auto before = current_.code();
    if (loss == LossWindow::severe || poor) {
      good_ = evidence_ = 0;
      current_.parity = 2;
      if (++weak_ >= 2) {
        if (current_.mcs > 0)
          --current_.mcs;
        else
          current_.width = 20;
        weak_ = 0;
      }
    } else {
      weak_ = 0;
      if (loss == LossWindow::tolerated) current_.parity = 1;
      if (loss >= LossWindow::hold) {
        current_.parity = 1;
        good_ = evidence_ = 0;
      } else if (signal &&
                 m.snr >= 15 + int(current_.mcs) * 2 && m.rssi >= -75) {
        evidence_ += std::min(10u - evidence_, m.expected);
        if (++good_ >= 4 && evidence_ == 10) {
          current_.parity = loss == LossWindow::clean ? 0 : 1;
          if (current_.width < limit_.width)
            current_.width = 40;
          else if (current_.mcs < limit_.mcs)
            ++current_.mcs;
          good_ = evidence_ = 0;
        }
      } else
        good_ = evidence_ = 0;
    }
    if (before != current_.code()) loss_.reset();
    return current_;
  }
};

// One instance per camera in OpenHD. Limits belong to the confirmed
// transport profile. A recommendation never changes the radio profile.
class SmartLink {
 public:
  SmartLink(uint32_t profile, uint32_t minimum, uint32_t initial,
            uint32_t maximum, unsigned tolerance = 100)
      : loss_(tolerance),
        profile_(profile),
        floor_(minimum),
        rate_(initial),
        cap_(maximum) {
    if (!profile || !minimum || initial < minimum || initial > maximum)
      throw std::invalid_argument("invalid Wave budget");
  }
  // Start close to the normal OpenHD load even on a large bench budget.
  static uint32_t startup(uint32_t minimum, uint32_t maximum) {
    if (!minimum || minimum > maximum)
      throw std::invalid_argument("invalid start");
    return std::clamp(13000u, minimum, minimum + (maximum - minimum) / 2);
  }
  void tune(uint32_t maximum, unsigned tolerance) {
    if (maximum < floor_) throw std::invalid_argument("invalid Wave budget");
    cap_ = maximum;
    rate_ = std::min(rate_, cap_);
    loss_ = LossWindow(tolerance);
    clean_ = evidence_ = 0;
  }
  void limit_rate(uint32_t ceiling) {
    rate_ = std::min(rate_, std::max(floor_, ceiling));
  }
  void confirm(uint32_t profile) {
    if (profile != profile_) {
      profile_ = profile;
      loss_.reset();
      clean_ = evidence_ = 0;
    }
  }
  uint32_t update(const Measurement& m, uint64_t now) {
    if (!m.fresh(now) || m.profile != profile_ || !m.serial ||
        m.missing > m.expected || !m.window_us || m.window_us > 600000) {
      clean_ = evidence_ = 0;
      loss_.reset();
      recovering_ = true;
      return rate_ = floor_;
    }
    if (m.serial <= last_) return rate_;
    if (m.serial != last_ + 1) {
      clean_ = evidence_ = 0;
      loss_.reset();
    }
    last_ = m.serial;
    // After an outage the secondary stream may have only 2-4 packets
    // per report. Require ten actual packets across consecutive good
    // windows, otherwise both cameras can be pinned to the floor forever.
    if (rate_ >= std::min(4700u, startup(floor_, cap_))) recovering_ = false;
    const bool fast = recovering_ ||
                      (cap_ >= 26000 && (m.expected >= 100 || rate_ < 10000));
    if (!m.expected) {
      loss_.reset();
      clean_ = evidence_ = 0;
      return rate_;
    }
    const auto loss = loss_.add(m);
    if (loss == LossWindow::severe) {
      clean_ = evidence_ = 0;
      rate_ = std::max(floor_, rate_ - std::max(1u, rate_ / 5));
    } else if (loss == LossWindow::reduce) {
      clean_ = evidence_ = 0;
      rate_ = std::max(floor_, rate_ - std::max(1u, rate_ / 20));
    } else if (loss == LossWindow::hold) {
      clean_ = evidence_ = 0;
    } else {
      evidence_ += std::min(10u - evidence_, m.expected);
      if (++clean_ < (fast ? 3u : 5u) || evidence_ < 10) return rate_;
      clean_ = evidence_ = 0;
      // Grow quickly with ample samples, then probe in smaller steps.
      const unsigned divisor = fast ? (rate_ < 32000 ? 5 : 10) : 20;
      rate_ += std::min(cap_ - rate_, std::max(1u, rate_ / divisor));
    }
    return rate_;
  }

 private:
  LossWindow loss_;
  bool recovering_ = false;
  uint32_t profile_, floor_, rate_, cap_, last_{}, clean_{}, evidence_{};
};

// Report counters and radio capacity belong to the authenticated controller.
// An ordinary duplicate or a smaller serial never starts a new session.
struct PeerFeedback {
  uint64_t generation;
  std::array<SmartLink, 2> loops;
  Adaptation adaptive;
  RadioBudget radio_budget{};
  std::array<Activity, 2> activity{};

  PeerFeedback(uint64_t epoch, const SmartLink& initial, Radio manual,
               unsigned tolerance)
      : generation(epoch), loops{initial, initial}, adaptive(manual, tolerance) {}

  bool synchronize(uint64_t epoch, const SmartLink& initial, Radio manual,
                   unsigned tolerance) {
    if (generation == epoch) return false;
    *this = PeerFeedback(epoch, initial, manual, tolerance);
    return true;
  }
};
}  // namespace wave
