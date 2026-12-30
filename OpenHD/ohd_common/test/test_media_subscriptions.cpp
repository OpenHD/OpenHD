// SPDX-License-Identifier: GPL-3.0-only
#include <iostream>
#include <stdexcept>

#include "openhd_media_subscriptions.h"

using namespace std::chrono_literals;
using openhd::MediaSubscriptions;

static void check(bool result, const char* message) {
  if (!result) throw std::runtime_error(message);
}

int main() {
  MediaSubscriptions media;
  using Dest = std::pair<std::string, int>;
  std::set<Dest> active;
  const std::string a = "192.0.2.10", b = "192.0.2.11", local = "127.0.0.1";
  const auto now = MediaSubscriptions::Clock::now();
  auto sink = [&](const std::string& ip, int port, bool on) {
    if (on)
      check(active.emplace(ip, port).second, "duplicate output");
    else
      check(active.erase({ip, port}) == 1, "removed an inactive output");
  };
  media.bind(sink);
  media.discover(a, false);
  media.discover(local, false);
  media.heartbeat(a);
  check(!media.request(a, "MAVLink"), "consumed telemetry");
  for (const auto* invalid : {"OHD-SUB 5600x", "OHD-SUB 5800", "OHD-SUB 1",
                              "OHD-SUB 5601 192.0.2.11", "OHD-SUB 5600\n"})
    check(media.request(a, invalid), "control data reached telemetry parser");
  media.request(b, "OHD-SUB 5600");
  media.request(local, "OHD-SUB 5601");
  check(active.empty(), "unsolicited output");
  media.request(a, "OHD-SUB 5601", now);
  media.request(a, "OHD-SUB 5610", now);
  media.request(local, "OHD-SUB 5800", now);
  media.request(local, "OHD-SUB 5801", now);
  check(active.size() == 4 && !active.count({a, 5600}), "wrong media ports");
  media.request(a, "OHD-SUB 5601", now + 3s);
  media.expire(now + 5s);
  check(active == std::set<Dest>{{a, 5601}}, "renewal or expiry failed");
  media.expire(now + 8s);
  check(active.empty(), "stale output");

  media.allow_gcs(true);
  media.heartbeat(b);
  media.heartbeat(local);
  media.heartbeat(a);
  media.heartbeat(a);
  check(active == std::set<Dest>{{a, 5600}}, "GCS primary only");
  media.request(a, "OHD-SUB 5600");
  media.allow_gcs(false);
  check(active.size() == 1, "disabled GCS removed explicit request");
  media.disconnect(a);
  check(active.empty(), "disconnect retained output");
  media.discover(a, false);
  media.allow_gcs(true);
  media.heartbeat(a, now);
  media.expire(now + 5s);
  check(active.empty(), "GCS expiry failed");
  media.heartbeat(a);
  media.allow_gcs(false);
  check(active.empty(), "GCS disable did not take effect immediately");

  media.bind(nullptr);
  media.discover(b, true);
  media.expire(now + 100s);
  check(active.empty(), "detached sink called");
  media.bind(sink);
  check(active == std::set<Dest>{{b, 5600}, {b, 5601}, {b, 5610}},
        "manual routes missing on late attach");
  media.disconnect(b);
  check(active.empty(), "manual route leaked");
  std::cout << "Media subscriptions passed\n";
}
