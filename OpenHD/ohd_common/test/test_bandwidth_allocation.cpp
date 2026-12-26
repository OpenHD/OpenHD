#include <cassert>
#include <iostream>

#include "openhd_bandwidth_allocation.hpp"
#include "openhd_transport_bitrate.hpp"
using namespace openhd::bandwidth;
static Consumer camera(unsigned id, unsigned weight) {
  return {id,
          Transport::WiFiBroadcast,
          Priority::Media,
          Control::Dynamic,
          true,
          true,
          4000,
          1000,
          30000,
          weight};
}
int main() {
  RateController ethernet;
  assert(ethernet.update(40000, 1000000, 500, 0, 0, 1000) == 40000);
  assert(ethernet.update(40000, 10000, 500, 0, 0, 2000) == 8000);
  assert(ethernet.update(40000, 1000000, 500, 0, 0, 3000) < 40000);
  const int congested = ethernet.update(40000, 1000000, 100000, 100, 0, 4000);
  assert(congested < 8000);
  RateController lte;
  RateController usb_ethernet(UnmeasuredStart::EncoderLimit);
  assert(usb_ethernet.update(50000, 0, UINT32_MAX, UINT32_MAX, 0, 1000) == 50000);
  assert(usb_ethernet.update(50000, 0, UINT32_MAX, UINT32_MAX, 0, 60000) == 50000);
  // Unknown speed remains unknown; real congestion/capacity still constrains
  // this budget, including when a probe responder later becomes available.
  assert(usb_ethernet.update(50000, 0, UINT32_MAX, UINT32_MAX, 1, 61000) == 40000);
  assert(usb_ethernet.update(50000, 10000, 500, 0, 1, 62000) == 8000);
  assert(usb_ethernet.update(50000, 10000, 100000, 100, 1, 63000) < 8000);
  assert(lte.update(40000, 0, UINT32_MAX, UINT32_MAX, 0, 1000) == 1000);
  for (int i=2;i<80;i++) lte.update(40000, 0, 50000, 0, 0, i*1000);
  const int healthy = lte.update(40000, 0, 50000, 0, 0, 80000);
  assert(healthy > 1000 && healthy <= 40000);
  assert(lte.update(40000, 0, 300000, 100, 0, 81000) < healthy);
  RateController handover;
  handover.update(40000, 0, 10000, 0, 0, 0);
  int recovered = 0;
  for (int i=1;i<70;++i) recovered = handover.update(40000, 0, 100000, 0, 0, i*1000);
  assert(recovered > 1000);  // A new stable RTT must not cause permanent backoff.
  BudgetRouter router;
  RelayConstraint relay;
  assert(relay.constrain(40000, 0) == 40000);
  relay.update(5000, 1000);
  assert(relay.constrain(40000, 2000) == 5000);
  assert(relay.constrain(3000, 2000) == 3000);
  assert(relay.constrain(40000, 4001) == 40000);
  router.routed(Transport::WiFiBroadcast, true);
  router.routed(Transport::Ethernet, true);
  assert(router.update(Transport::WiFiBroadcast, 18000)->kbits == 18000);
  assert(router.update(Transport::Ethernet, 40000)->kbits == 18000);
  assert(router.update(Transport::WiFiBroadcast, 8000)->kbits == 8000);
  router.routed(Transport::WiFiBroadcast, false);
  assert(!router.update(Transport::WiFiBroadcast, 9000));
  assert(router.update(Transport::Ethernet, 40000)->kbits == 40000);
  router.routed(Transport::Lte, true);
  assert(router.update(Transport::Lte, 2000)->kbits == 2000);
  // Reproduce the 8,898 -> 7,183 kbit/s drop seen on the Zero 3.
  {
    constexpr auto wifi = Transport::WiFiBroadcast;
    constexpr auto eth = Transport::Ethernet;
    BudgetRouter routes;
    routes.routed(wifi, true);
    routes.routed(eth, true);
    const int cap = 8898 * 9 / 10;
    routes.update(wifi, 34545, cap);
    auto selected = routes.update(eth, 24000);
    assert(selected && selected->transport == eth &&
           selected->primary_queue_cap_kbits == cap);
    // Independent queues can each constrain the same primary encoder.
    assert(routes.update(eth, 24000, 7000)->primary_queue_cap_kbits == 7000);
    assert(routes.update(eth, 24000, 9000)->primary_queue_cap_kbits == cap);
    assert(routes.update(eth, 24000, cap)->primary_queue_cap_kbits == cap);
    assert(routes.update(eth, 24000)->primary_queue_cap_kbits == cap);
    auto primary = camera(0, 60), secondary = camera(1, 40);
    Consumer telemetry{10, wifi, Priority::Essential, Control::Fixed,
                       true, true, 20};
    Allocator bench;
    auto old = bench.calculate(wifi, cap, true, {primary, telemetry}, 0);
    assert(old.streams[0].kbits == 7183);
    auto base = bench.calculate(wifi, 34545, true, {primary, secondary, telemetry}, 1);
    primary.queue_cap_kbits = selected->primary_queue_cap_kbits;
    auto limited = bench.calculate(wifi, 34545, true, {primary, secondary, telemetry}, 2);
    assert(limited.streams[0].kbits == 8008);
    assert(limited.streams[0].queue_limited && !limited.streams[1].queue_limited);
    assert(limited.streams[1].kbits == base.streams[1].kbits);
    assert(limited.capacity_kbits == base.capacity_kbits);
    auto single = bench.calculate(wifi, 34545, true, {primary, telemetry}, 3);
    assert(single.streams[0].kbits == 8008);
    auto narrow = bench.calculate(wifi, 6000, true, {primary, telemetry}, 4);
    assert(narrow.streams[0].kbits == 5375);
    assert(!narrow.streams[0].queue_limited);
    primary.queue_cap_kbits = 500;
    assert(bench.calculate(wifi, 6000, true, {primary, telemetry}, 5)
               .streams[0].kbits == primary.minimum_kbits);
    assert(routes.update(wifi, 34545)->primary_queue_cap_kbits == 0);
    routes.update(wifi, 34545, cap);
    routes.routed(wifi, false);
    assert(routes.update(eth, 24000)->primary_queue_cap_kbits == 0);
  }
  Allocator allocator;
  for (auto transport : {Transport::WiFiBroadcast, Transport::Ethernet,
                         Transport::Microhard, Transport::Artosyn, Transport::Lte}) {
    Allocator large_link;
    auto first = camera(0, 70), second = camera(1, 30);
    first.transport = second.transport = transport;
    first.maximum_kbits = second.maximum_kbits = 100000;
    Consumer fixed{12, transport, Priority::Media, Control::Fixed, true, true, 100000};
    auto capped = large_link.calculate(transport, 1000000, true, {first, second, fixed}, 1000);
    assert(capped.capacity_kbits == 1000000 && capped.fixed_kbits == 115000);
    assert(capped.pool_kbits == 50000);
    assert(capped.streams[0].kbits == 35000 && capped.streams[1].kbits == 15000);
    second.active = false;
    capped = large_link.calculate(transport, 1000000, true, {first, second}, 2000);
    assert(capped.streams[0].kbits == 50000);
    first.maximum_kbits = 20000;
    capped = large_link.calculate(transport, 1000000, true, {first}, 3000);
    assert(capped.streams[0].kbits == 20000);
    assert(capped.streams[0].encoder_limited);
  }
  // Live traffic changes every 500ms must not move a configured WiFi target.
  {
    Allocator stable;
    auto first = camera(0, 70), second = camera(1, 30);
    Consumer telemetry{10, Transport::WiFiBroadcast, Priority::Essential,
                       Control::Fixed, true, true, 100};
    Consumer audio{11, Transport::WiFiBroadcast, Priority::Media,
                   Control::Fixed, true, true, 100};
    auto baseline = stable.calculate(Transport::WiFiBroadcast, 20000, true,
                                     {first, second, telemetry, audio}, 1000);
    for (int t = 1500; t < 15000; t += 500) {
      telemetry.measured_kbits = (t % 2000) + 10;
      first.measured_kbits = t;
      audio.measured_kbits = t % 1000;
      auto current = stable.calculate(Transport::WiFiBroadcast, 20000, true,
                                      {first, second, telemetry, audio}, t);
      assert(current.streams[0].kbits == baseline.streams[0].kbits);
      assert(current.streams[1].kbits == baseline.streams[1].kbits);
      assert(current.fixed_kbits == baseline.fixed_kbits);
      assert(current.fixed_measured_kbits == audio.measured_kbits);
    }
    first.weight = 30;
    second.weight = 70;
    auto split = stable.calculate(Transport::WiFiBroadcast, 20000, true,
                                  {first, second, telemetry, audio}, 15000);
    assert(split.streams[0].kbits < baseline.streams[0].kbits);
    assert(split.streams[1].kbits > baseline.streams[1].kbits);
    auto mcs = stable.calculate(Transport::WiFiBroadcast, 10000, true,
                                {first, second, telemetry, audio}, 15500);
    assert(mcs.streams[0].kbits < split.streams[0].kbits);
    auto restored = stable.calculate(Transport::WiFiBroadcast, 20000, true,
                                     {first, second, telemetry, audio}, 16000);
    assert(restored.streams[0].kbits == split.streams[0].kbits);
    assert(restored.streams[1].kbits == split.streams[1].kbits);
  }
  auto a = camera(0, 70), b = camera(1, 30);
  {
    Allocator pi_pair;
    auto hardware = camera(0, 89), secondary = camera(1, 11);
    hardware.maximum_kbits = 25000;
    secondary.maximum_kbits = 50000;
    auto paired = pi_pair.calculate(Transport::WiFiBroadcast, 1000000, true,
                                    {hardware, secondary}, 1000);
    assert(paired.streams[0].kbits == 25000 && paired.streams[1].kbits == 25000);
    assert(paired.streams[0].percent == 89 && paired.streams[1].percent == 11);
    paired = pi_pair.calculate(Transport::WiFiBroadcast, 5000, true,
                               {hardware, secondary}, 2000);
    assert(!paired.overcommitted);
    assert(paired.streams[0].kbits + paired.streams[1].kbits <= paired.pool_kbits);
    assert(paired.streams[1].kbits >= secondary.minimum_kbits);
    secondary.maximum_kbits = 20000;
    paired = pi_pair.calculate(Transport::WiFiBroadcast, 1000000, true,
                               {hardware, secondary}, 3000);
    // Infeasible capacity stays unused rather than exceeding either encoder.
    for (int t=4000;t<30000;t+=1000)
      paired = pi_pair.calculate(Transport::WiFiBroadcast, 1000000, true,
                                 {hardware, secondary}, t);
    assert(paired.streams[0].kbits == 25000 && paired.streams[1].kbits == 20000);
  }
  std::vector<Consumer> consumers = {
      a,
      b,
      {10, Transport::WiFiBroadcast, Priority::Essential, Control::Fixed, true,
       true, 100},
      {11, Transport::WiFiBroadcast, Priority::Media, Control::Fixed, true,
       true, 1000}};
  auto result = allocator.calculate(Transport::WiFiBroadcast, 20000, true,
                                    consumers, 1000);
  assert(result.available && !result.overcommitted);
  assert(result.priority_kbits == 125 && result.fixed_kbits == 1150 &&
         result.safety_kbits == 2000);
  assert(result.pool_kbits == 16725);
  assert(result.streams[0].percent == 70 && result.streams[1].percent == 30);
  assert(result.streams[0].kbits == 11707 && result.streams[1].kbits == 5017);
  result = allocator.calculate(Transport::WiFiBroadcast, 10000, true, consumers,
                               2000);
  assert(result.streams[0].percent + result.streams[1].percent == 100);
  assert(result.streams[0].kbits < 12687);
  consumers[1].active = false;
  result = allocator.calculate(Transport::WiFiBroadcast, 20000, true, consumers,
                               3000);
  assert(result.streams[0].percent == 100 && !result.streams[1].active);
  consumers[1].active = true;
  consumers[1].control = Control::Fixed;
  result = allocator.calculate(Transport::WiFiBroadcast, 20000, true, consumers,
                               4000);
  assert(result.streams[0].percent == 100 && !result.streams[1].controllable);
  assert(result.fixed_measured_kbits == 5000 && result.fixed_kbits >= 5750);
  consumers[1].measurement_available = false;
  result = allocator.calculate(Transport::WiFiBroadcast, 20000, true, consumers,
                               5000);
  assert(result.waiting && !result.available);
  result =
      allocator.calculate(Transport::WiFiBroadcast, 0, true, consumers, 6000);
  assert(result.pool_kbits == 0 && result.overcommitted);
  consumers[1] = b;
  result = allocator.calculate(Transport::WiFiBroadcast, 20000, true, consumers,
                               7000);
  assert(result.streams[0].percent == 70 && result.streams[1].percent == 30);
  consumers[0].maximum_kbits = 2000;
  result = allocator.calculate(Transport::WiFiBroadcast, 20000, true, consumers,
                               8000);
  assert(result.streams[0].kbits == 2000);
  consumers[2].transport = Transport::Uart;
  Allocator routed;
  result =
      routed.calculate(Transport::WiFiBroadcast, 20000, true, consumers, 1000);
  assert(result.priority_kbits ==
         0);  // UART traffic must not consume WiFi reservations.
  assert(result.streams[0].percent + result.streams[1].percent == 100);
  result =
      routed.calculate(Transport::WiFiBroadcast, 20000, false, consumers, 2000);
  assert(!result.available && result.waiting);
  auto independent = camera(0, 100);
  independent.link_instance = 1;
  auto instance0 = routed.calculate(Transport::WiFiBroadcast, 10000, true,
                                    {independent}, 3000, 0);
  auto instance1 = routed.calculate(Transport::WiFiBroadcast, 10000, true,
                                    {independent}, 3000, 1);
  assert(!instance0.streams[0].active && instance1.streams[0].active &&
         instance1.streams[0].percent == 100);
  auto& store = Store::instance();
  store.publish(Transport::WiFiBroadcast, result);
  store.disable(Transport::WiFiBroadcast);
  assert(!store.read(Transport::WiFiBroadcast).enabled &&
         !store.read(Transport::WiFiBroadcast).available);
  std::cout << "Bandwidth allocation priorities, fixed streams, proportions, "
               "disconnects, constraints, unknown capacity and transport "
               "isolation passed\n";
}
