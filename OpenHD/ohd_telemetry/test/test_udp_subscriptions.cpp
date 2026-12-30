// SPDX-License-Identifier: GPL-3.0-only
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>

#include <iostream>
#include <stdexcept>

#include "endpoints/UDPEndpoint.h"
#include "openhd_config.h"
#include "openhd_media_subscriptions.h"

using namespace std::chrono_literals;

static void check(bool result, const char* message) {
  if (!result) throw std::runtime_error(message);
}

// Two loopback destinations emulate the primary output and a USB peer.
// Exercise actual MAVLink framing, source port, discovery and lease expiry.
int main() {
  openhd::set_skip_sysutils(true);
  constexpr int out = 19550, in = 19551;
  UDPEndpoint endpoint("test-gcs", out, in);
  endpoint.registerCallback([](std::vector<MavlinkMessage>) {});
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(out);
  const char* peer = "127.0.0.2";
  inet_pton(AF_INET, peer, &address.sin_addr);
  check(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
        "cannot bind external receiver");
  address.sin_port = htons(in);
  inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);

  MavlinkMessage ground, air, gcs;
  auto heartbeat = [](MavlinkMessage& message, uint8_t sys, uint8_t type) {
    mavlink_msg_heartbeat_pack(sys, 190, &message.m, type,
                               MAV_AUTOPILOT_INVALID, 0, 0, MAV_STATE_ACTIVE);
  };
  heartbeat(ground, OHD_SYS_ID_GROUND, MAV_TYPE_ONBOARD_CONTROLLER);
  heartbeat(air, OHD_SYS_ID_AIR, MAV_TYPE_CAMERA);
  heartbeat(gcs, 255, MAV_TYPE_GCS);
  const auto small = ground.pack();
  auto full = air.pack();
  full.insert(full.end(), small.begin(), small.end());
  auto read = [&]() {
    pollfd p{fd, POLLIN, 0};
    std::vector<uint8_t> data(1024);
    if (poll(&p, 1, 150) != 1) return std::vector<uint8_t>{};
    sockaddr_in src{};
    socklen_t len = sizeof(src);
    const auto n = recvfrom(fd, data.data(), data.size(), 0,
                            reinterpret_cast<sockaddr*>(&src), &len);
    check(n > 0 && ntohs(src.sin_port) == in, "wrong discovery source port");
    data.resize(n);
    return data;
  };
  auto send = [&](const auto& data) {
    const auto n =
        sendto(fd, data.data(), data.size(), 0,
               reinterpret_cast<sockaddr*>(&address), sizeof(address));
    check(n == static_cast<ssize_t>(data.size()), "cannot send request");
    std::this_thread::sleep_for(100ms);
  };
  auto sample = [&]() {
    endpoint.sendMessages({air, ground});
    return read();
  };
  send(gcs.pack());
  check(sample().empty(), "unknown peer received telemetry");
  endpoint.addAnotherDestIpAddress(peer);
  check(sample() == small, "discovery leaked aggregated data");
  auto bad = gcs.pack();
  bad.back() ^= 1;
  send(bad);
  send(air.pack());
  check(sample() == small, "invalid heartbeat activated telemetry");
  send(gcs.pack());
  check(sample() == full, "GCS did not activate telemetry");
  std::this_thread::sleep_for(openhd::MediaSubscriptions::lifetime + 100ms);
  check(sample() == small, "stale GCS kept full telemetry");
  send(std::string("OHD-SUB 14550"));
  check(sample() == full, "explicit telemetry request failed");
  endpoint.removeAnotherDestIpAddress(peer);
  check(sample().empty(), "detached peer still subscribed");
  endpoint.addAnotherDestIpAddress(peer, true);
  check(sample() == full, "manual peer needs unsolicited telemetry");
  close(fd);
  std::cout << "UDP discovery and subscription checks passed\n";
}
