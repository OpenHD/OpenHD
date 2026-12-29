#pragma once
#include <atomic>
#include <mutex>

#include "MavlinkComponent.hpp"

namespace openhd::telemetry {
// Serialize callbacks with periodic generation. Preserve per-component batch
// boundaries, including plugin replies, so transport ordering is unchanged.
class ComponentBus {
  using Component = std::shared_ptr<MavlinkComponent>;
  using Batch = std::vector<MavlinkMessage>;
  std::mutex mutex_;
  std::vector<Component> components_;
  Component adsb_;
  std::atomic_bool requested_{false};

  template <class Factory>
  void sync(Factory make_adsb) {
    const bool enabled = requested_.load(std::memory_order_relaxed);
    if (enabled == bool(adsb_)) return;
    if (enabled) {
      adsb_ = make_adsb();
      components_.push_back(adsb_);
    } else {
      components_.erase(
          std::remove(components_.begin(), components_.end(), adsb_),
          components_.end());
      adsb_.reset();
    }
  }

 public:
  void add(Component item) {
    std::lock_guard<std::mutex> guard(mutex_);
    components_.push_back(std::move(item));
  }
  void request_adsb(bool enabled) {
    requested_.store(enabled, std::memory_order_relaxed);
  }

  template <class Setup>
  void configure(Setup setup) {
    std::lock_guard<std::mutex> guard(mutex_);
    setup();
  }

  template <class Sink>
  void receive(const Batch& input, Sink emit) {
    if (input.empty()) return;
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& component : components_) {
      auto reply = component->process_mavlink_messages(input);
      if (!reply.empty()) emit(reply);
    }
  }

  template <class Factory, class Sink>
  void tick(Factory make_adsb, Sink emit) {
    std::lock_guard<std::mutex> guard(mutex_);
    sync(make_adsb);
    for (const auto& component : components_) {
      auto batch = component->generate_mavlink_messages();
      if (!batch.empty()) emit(batch);
    }
  }
};
}  // namespace openhd::telemetry
