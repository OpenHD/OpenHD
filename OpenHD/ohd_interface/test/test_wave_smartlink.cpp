#include <cassert>

#include "openhd_transport_bitrate.hpp"
#include "wave_smartlink.h"
int main() {
  using namespace openhd::bandwidth;
  wave::Activity video;
  assert(!video.outage(1000000, false, {}));
  assert(!video.outage(1600000, true, {}));
  assert(!video.outage(2100000, true, {}));
  assert(video.outage(2200000, true, {1, 1, 200000, 0, 0, 2200000}));
  assert(!video.outage(2300000, true, {2, 1, 200000, 200, 0, 2250000}));
  assert(!video.outage(4000000, true, {}));
  BudgetRouter router;
  assert(transport_for("WAVE") == Transport::Wave);
  router.routed(Transport::Wave, true);
  wave::SmartLink a(1, 1000, 5000, 9000), b = a;
  wave::Measurement m{1, 1, 200000, 100, 5, 1000};
  assert(a.update(m, 1000) == 4000);
  assert(a.update(m, 1001) == 4000);
  m.missing = 0;
  assert(b.update(m, 1001) == 5000);
  for (unsigned i = 2; i <= 6; ++i) {
    m.serial = i;
    m.received_us += 200000;
    auto rate = a.update(m, m.received_us);
    assert(router.update(Transport::Wave, rate)->kbits ==
           (i == 6 ? 4200 : 4000));
  }
  assert(a.update(m, m.received_us + 600000) == 1000);
  m.serial = 7;
  m.expected = 0;
  assert(a.update(m, m.received_us + 600001) == 1000);
  m.profile = 2;
  assert(b.update(m, m.received_us) == 1000);

  assert(wave::SmartLink::startup(1000, 42000) == 13000);
  assert(wave::SmartLink::startup(1000, 9000) == 5000);
  wave::SmartLink fast(1, 1000, 13000, 42000);
  Allocator allocator;
  Consumer camera{0,
                  Transport::Wave,
                  Priority::Media,
                  Control::Dynamic,
                  true,
                  true,
                  13000,
                  1000,
                  40000,
                  100};
  Consumer control{
      10, Transport::Wave, Priority::Essential, Control::Fixed, true, true,
      150};
  unsigned budget = 0;
  int encoder = 0;
  for (unsigned i = 1; i <= 60; ++i) {
    m = {i, 1, 200000, 700, 0, i * 200000ULL};
    budget = fast.update(m, m.received_us);
    assert(budget <= 42000);
    auto snapshot = allocator.calculate(Transport::Wave, budget, true,
                                        {camera, control}, i * 200);
    assert(snapshot.available);
    encoder = snapshot.streams[0].kbits;
    assert(encoder <= 40000);
  }
  assert(budget == 42000 && encoder == 40000);
  m.serial++;
  m.missing = 8;
  assert(fast.update(m, m.received_us) == 39900);
  m.serial++;
  m.missing = 21;
  assert(fast.update(m, m.received_us) == 31920);
  assert(fast.update(m, m.received_us + 600000) == 1000);
}
