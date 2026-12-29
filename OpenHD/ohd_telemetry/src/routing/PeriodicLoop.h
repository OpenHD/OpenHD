#pragma once
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace openhd::telemetry {
class PeriodicLoop {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr auto period = std::chrono::milliseconds(100);

  void stop() {
    {
      std::lock_guard<std::mutex> guard(mutex_);
      stopped_ = true;
    }
    wake_.notify_all();
  }

  template <class Tick>
  void run(Tick tick) {
    auto due = Clock::now();
    auto report = due + std::chrono::seconds(5);
    std::unique_lock<std::mutex> lock(mutex_);
    while (!wake_.wait_until(lock, due, [this] { return stopped_; })) {
      lock.unlock();
      const auto now = Clock::now();
      const bool log = now >= report;
      if (log) report = now + std::chrono::seconds(5);
      tick(now, log);
      // Avoid accumulating callback time and skip missed ticks after a stall.
      due += period;
      const auto end = Clock::now();
      if (end > due) due += period * (1 + (end - due) / period);
      lock.lock();
    }
  }

 private:
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopped_ = false;
};
}  // namespace openhd::telemetry
