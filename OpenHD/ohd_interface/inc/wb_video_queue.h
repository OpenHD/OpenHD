#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace openhd::wb {

// One producer sample per picture, before enqueue. Read both counters in
// one exchange so a worker tick cannot separate a sample from its depth.
struct QueueSamples {
  unsigned pictures = 0, depth_sum = 0;
};
class QueueMeter {
 public:
  void record(int depth) {
    const auto value = static_cast<uint64_t>(std::clamp(depth, 0, 2));
    counts.fetch_add((value << 32) + 1, std::memory_order_relaxed);
  }
  QueueSamples take() {
    const auto value = counts.exchange(0, std::memory_order_relaxed);
    return {static_cast<unsigned>(value), static_cast<unsigned>(value >> 32)};
  }

 private:
  std::atomic<uint64_t> counts{0};
};

// The primary TX FIFO holds two blocks. Control the encoder's fractional
// rate of change using the mean backlog seen at the start of each picture.
// Never change radio capacity or the other camera's allocation here.
class VideoQueueController {
 public:
  using Clock = std::chrono::steady_clock;

  int limit(int capacity) {
    if (cap) high_water = std::max(high_water, capacity);
    return cap ? std::min(capacity, cap) : capacity;
  }
  int cap_kbits() const { return cap; }
  bool congested() const { return pressure; }

  void pause() {
    reset_control();
    last = {};
    pending = {};
    drops = 0;
  }

  void observe(Clock::time_point now, int dropped, int camera_kbits,
               QueueSamples sample, bool can_raise) {
    using namespace std::chrono_literals;
    if (camera_kbits <= 0) {
      pause();
      return;
    }
    const int base = cap ? std::min(cap, camera_kbits) : camera_kbits;
    if (dropped > 0) {
      resume = std::max(resume, now + 600ms);
      if (now >= settle) {
        if (now >= count_until) {
          drops = 0;
          count_until = now + 3s;
        }
        drops += dropped;
        if (drops >= 2) {
          if (base > floor) {
            high_water = std::max(high_water, base);
            cap = std::max(floor, base * 9 / 10);
            remember_overload(now, base);
          }
          settle = now + 300ms;
          drops = 0;
        }
      }
      // The drop is already accounted for. Do not apply a second PI cut.
      reset_control();
      pending = {};
      last = now;
      return;
    }

    if (last == Clock::time_point{} || now - last > 500ms) {
      pause();
      last = now;
    }
    pending.pictures += sample.pictures;
    pending.depth_sum += sample.depth_sum;
    if (now - last < 190ms || pending.pictures < 3) return;
    const double dt = std::chrono::duration<double>(now - last).count();
    last = now;
    const double depth = double(pending.depth_sum) / pending.pictures;
    pending = {};
    if (now < settle) return;

    // Require two busy windows before cutting for backlog alone. This
    // filters an isolated large keyframe without hiding actual drops.
    constexpr double target = 0.22;
    constexpr double deadband = 0.06;
    pressure = busy && depth > target + deadband;
    busy = depth > target + deadband;
    const double error = target - depth;
    const bool rising = error > deadband;
    if (rising && (!cap || !can_raise || now < resume)) {
      reset_control();
      return;
    }
    if (!rising && (!pressure || base <= floor)) {
      integral = 0;
      return;
    }

    // PI output is fractional change per second. Discard integral on
    // reversal and freeze it at saturation. Near a repeatedly overloaded
    // rate, probe with reduced proportional gain and no integral.
    const bool probing = rising && now < probe_until && cap >= probe_start;
    const double kp = probing ? 0.15 : 0.9;
    const double ki = probing ? 0 : 0.2;
    if (error * integral < 0) integral = 0;
    const double candidate = std::clamp(integral + error * dt, -0.3, 0.3);
    const double step = (kp * error + ki * candidate) * dt;
    const int current = rising ? cap : base;
    const double bound = std::min(0.12, 3000.0 / current);
    const double change = std::clamp(step, rising ? 0.0 : -bound,
                                           rising ? bound : 0.0);
    if (!probing && change == step) integral = candidate;
    if (!rising) remember_overload(now, base);
    high_water = std::max(high_water, current);
    cap = std::max(floor, current + int(std::lround(current * change)));
    if (cap >= high_water) {
      cap = high_water = 0;
      reset_control();
    }
  }

 private:
  void remember_overload(Clock::time_point now, int base) {
    using namespace std::chrono_literals;
    if (last_cut != Clock::time_point{} && now < last_cut + 12s) {
      probe_until = now + 10s;
      probe_start = base * 93 / 100;
    }
    last_cut = now;
    resume = now + 600ms;
  }
  void reset_control() {
    integral = 0;
    busy = pressure = false;
  }
  static constexpr int floor = 2000;
  int drops = 0, cap = 0, high_water = 0;
  bool busy = false, pressure = false;
  double integral = 0;
  QueueSamples pending{};
  Clock::time_point last{}, settle{}, resume{}, count_until{}, last_cut{};
  Clock::time_point probe_until{};
  int probe_start = 0;
};
}  // namespace openhd::wb
