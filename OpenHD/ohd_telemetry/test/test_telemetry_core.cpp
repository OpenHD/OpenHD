#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>

#include "internal/UartPrioritizer.h"
#include "routing/ComponentBus.h"
#include "routing/PeriodicLoop.h"
#include "routing/Routes.h"

using namespace openhd::telemetry;
using routes::Batch;
#define CHECK(test)                               \
  do {                                            \
    if (!(test)) throw std::runtime_error(#test); \
  } while (false)

static MavlinkMessage frame(uint32_t source, uint32_t id) {
  MavlinkMessage f;
  f.m.sysid = source;
  f.m.msgid = id;
  f.m.magic = MAVLINK_STX;
  f.m.len = 4;
  memset(_MAV_PAYLOAD_NON_CONST(&f.m), 1, 4);
  return f;
}

static MavlinkMessage command(uint8_t target) {
  MavlinkMessage f;
  mavlink_command_long_t cmd{};
  cmd.target_system = target;
  mavlink_msg_command_long_encode(255, 1, &f.m, &cmd);
  return f;
}

void routing_tests() {
  const auto beat = frame(OHD_SYS_ID_GROUND, MAVLINK_MSG_ID_HEARTBEAT);
  const auto other = frame(1, MAVLINK_MSG_ID_ATTITUDE);
  Batch input{beat, command(OHD_SYS_ID_GROUND), command(OHD_SYS_ID_AIR), other,
              command(0)};
  const auto up = routes::uplink(input);
  CHECK(up.size() == 4 && up[0].recommended_n_injections == 1);
  CHECK(up[1].recommended_n_injections == 4 &&
        up[2].recommended_n_injections == 2);
  CHECK(routes::target(up[1].m) == OHD_SYS_ID_AIR &&
        input[2].recommended_n_injections == 1);
  int calls = 0;
  routes::flight_controller(input, [&](const Batch& result) {
    ++calls;
    CHECK(result.size() == 3 &&
          routes::target(result[0].m) == OHD_SYS_ID_GROUND);
    CHECK(result[1].m.sysid == 1 && routes::target(result[2].m) == 0);
  });
  routes::flight_controller({beat, command(OHD_SYS_ID_AIR)},
                            [&](const auto&) { ++calls; });
  CHECK(calls == 1);
  const Batch plain{other, other};
  routes::flight_controller(plain, [&](const auto& out) {
    CHECK(&out == &plain);
    ++calls;
  });
  CHECK(calls == 2);
  const Batch mixed{frame(0, 0), other, frame(0, 1)};
  routes::tracker(mixed, 1, [&](const Batch& b) {
    CHECK(b.size() == 1 && b[0].m.sysid == 1);
    ++calls;
  });
  routes::tracker(mixed, 42, [&](const Batch& b) {
    CHECK(b.size() == 2 && b[0].m.sysid == 0);
    ++calls;
  });
  CHECK(calls == 4);
  Batch down{frame(1, MAVLINK_MSG_ID_PARAM_EXT_VALUE), other};
  routes::prepare_downlink(down);
  CHECK(down[0].recommended_n_injections == 2 &&
        down[1].recommended_n_injections == 1);
}

void packet_tests() {
  CHECK(aggregate_pack_messages({}).empty());
  auto a = frame(1, 1), b = frame(2, 2);
  b.recommended_n_injections = 4;
  const auto mtu = a.pack().size() + b.pack().size();
  auto packets = aggregate_pack_messages({a, b, a}, mtu);
  CHECK(packets.size() == 2 && packets[0].n_aggregated_mavlink_packets == 2);
  CHECK(packets[0].recommended_n_retransmissions == 4);
  CHECK(packets[1].recommended_n_retransmissions == 1);
  CHECK(aggregate_pack_messages({a, b}, 1).size() == 2);
  for (unsigned flags : {0u, 1u, 2u, 4u, 7u}) {
    a.m.incompat_flags = flags;
    a.m.len = 255;
    a.m.payload64[0] = 1;
    for (int length : {0, 1, 7, 255}) {
      a.m.len = length;
      const auto bytes = a.pack();
      CHECK(wire_size(a.m) == bytes.size());
      CHECK(*aggregate_pack_messages({a})[0].aggregated_data == bytes);
    }
  }
  a.m.magic = MAVLINK_STX_MAVLINK1;
  CHECK(wire_size(a.m) == a.pack().size());
  a.m.sysid = 256;
  CHECK(a.pack().empty() && !wire_size(a.m) &&
        aggregate_pack_messages({a}).empty());
}

void priority_tests() {
  std::mt19937 rng(31);
  for (int n = 0; n < 100; ++n) {
    Batch batch;
    UartPriorityProfile profile;
    profile.default_priority = n % 12;
    for (int i = 0; i < n; ++i) {
      auto f = frame(rng() % 3 == 0 ? OHD_SYS_ID_AIR : 1 + rng() % 2,
                     rng() % 4 == 0 ? MAVLINK_MSG_ID_RC_CHANNELS
                                    : MAVLINK_MSG_ID_ATTITUDE);
      f.m.seq = i;
      batch.push_back(f);
    }
    auto actual = UartPrioritizer{}.sort_by_priority(batch, profile);
    for (auto& f : batch)
      f.uart_priority = f.m.msgid == MAVLINK_MSG_ID_RC_CHANNELS ? 3
                        : f.m.sysid == OHD_SYS_ID_AIR           ? 2
                        : f.m.sysid == 1 ? 1
                                         : profile.default_priority;
    std::stable_sort(batch.begin(), batch.end(),
                     [](const auto& a, const auto& b) {
                       return a.uart_priority > b.uart_priority;
                     });
    CHECK(actual.size() == batch.size());
    for (size_t i = 0; i < batch.size(); ++i)
      CHECK(actual[i].m.seq == batch[i].m.seq &&
            actual[i].uart_priority == batch[i].uart_priority);
  }
}

struct Fake final : MavlinkComponent {
  explicit Fake(int id) : MavlinkComponent(1, id) {}
  Batch generate_mavlink_messages() override { return {frame(1, m_comp_id)}; }
  Batch process_mavlink_messages(const Batch& input) override {
    observed = &input;
    return {};
  }
  const Batch* observed = nullptr;
};

void dispatch_tests() {
  ComponentBus bus;
  auto base = std::make_shared<Fake>(1);
  bus.add(base);
  const Batch input{frame(1, 1)};
  bus.receive(input, [](const auto&) { CHECK(false); });
  CHECK(base->observed == &input);
  std::vector<int> order;
  auto tick = [&] {
    bus.tick([] { return std::make_shared<Fake>(2); },
             [&](const Batch& b) { order.push_back(b.front().m.msgid); });
  };
  tick();
  bus.request_adsb(true);
  tick();
  tick();
  bus.request_adsb(false);
  tick();
  CHECK(order == std::vector<int>({1, 1, 2, 1, 2, 1}));
  PeriodicLoop loop;
  int ticks = 0;
  loop.run([&](auto, bool) {
    ++ticks;
    loop.stop();
  });
  CHECK(ticks == 1);
  loop.run([](auto, bool) { CHECK(false); });
}
int main() {
  routing_tests();
  packet_tests();
  priority_tests();
  dispatch_tests();
  std::cout << "Telemetry routing, wire format, UART and dispatch passed\n";
}
