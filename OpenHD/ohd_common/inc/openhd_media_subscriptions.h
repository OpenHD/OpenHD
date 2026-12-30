// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace openhd {

// Control plane only. Emit one edge per destination so RTP forwarding never
// needs to inspect requests, discovery sources or timers.
class MediaSubscriptions {
 public:
  using Clock = std::chrono::steady_clock;
  using Sink = std::function<void(const std::string&, int, bool)>;
  static constexpr auto lifetime = std::chrono::seconds(5);

  // The sink only changes forwarding sockets. Do not re-enter this object.
  void bind(Sink sink) {
    std::lock_guard lock(mutex_);
    sink_ = std::move(sink);
    if (sink_) {
      for (const auto& [dest, lease] : routes_)
        sink_(dest.first, dest.second, true);
    }
  }

  void discover(const std::string& ip, bool manual) {
    if (ip.compare(0, 4, "127.") == 0) return;
    std::lock_guard lock(mutex_);
    known_.insert(ip);
    if (manual) {
      for (int port : {5600, 5601, 5610}) route(ip, port).pinned = true;
    }
  }

  void disconnect(const std::string& ip) {
    std::lock_guard lock(mutex_);
    if (!known_.erase(ip)) return;
    for (auto it = routes_.begin(); it != routes_.end();) {
      if (it->first.first == ip)
        it = remove(it);
      else
        ++it;
    }
  }

  void allow_gcs(bool enabled) {
    std::lock_guard lock(mutex_);
    gcs_ = enabled;
    if (!enabled) {
      for (auto& [dest, lease] : routes_) lease.heartbeat = {};
      expire_locked(Clock::now());
    }
  }

  // A heartbeat identifies a GCS, not its brand or its video preferences.
  // Compatibility mode therefore subscribes to primary video only.
  void heartbeat(const std::string& ip, Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    if (gcs_ && known_.count(ip)) route(ip, 5600).heartbeat = now + lifetime;
  }

  // Consume the reserved control prefix, including malformed requests, before
  // MAVLink parsing. Never take the destination IP from the payload.
  bool request(const std::string& ip, std::string_view packet,
               Clock::time_point now = Clock::now()) {
    constexpr std::string_view prefix = "OHD-SUB ";
    if (packet.substr(0, prefix.size()) != prefix) return false;
    packet.remove_prefix(prefix.size());
    const bool local = ip == "127.0.0.1";
    int port = 0;
    if (local) {
      if (packet == "5800") port = 5800;
      if (packet == "5801") port = 5801;
    } else {
      if (packet == "5600") port = 5600;
      if (packet == "5601") port = 5601;
      if (packet == "5610") port = 5610;
    }
    if (port) {
      std::lock_guard lock(mutex_);
      if (local || known_.count(ip)) route(ip, port).request = now + lifetime;
    }
    return true;
  }

  void expire(Clock::time_point now = Clock::now()) {
    std::lock_guard lock(mutex_);
    expire_locked(now);
  }

 private:
  struct Lease {
    Clock::time_point request{}, heartbeat{};
    bool pinned = false;
  };
  using Routes = std::map<std::pair<std::string, int>, Lease>;
  std::mutex mutex_;
  Sink sink_;
  std::set<std::string> known_;
  Routes routes_;
  bool gcs_ = false;

  Lease& route(const std::string& ip, int port) {
    auto [it, added] = routes_.try_emplace({ip, port});
    if (added && sink_) sink_(ip, port, true);
    return it->second;
  }

  Routes::iterator remove(Routes::iterator it) {
    if (sink_) sink_(it->first.first, it->first.second, false);
    return routes_.erase(it);
  }

  void expire_locked(Clock::time_point now) {
    for (auto it = routes_.begin(); it != routes_.end();) {
      const auto& lease = it->second;
      if (!lease.pinned && lease.request <= now && lease.heartbeat <= now)
        it = remove(it);
      else
        ++it;
    }
  }
};
}  // namespace openhd
