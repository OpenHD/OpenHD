#include <cassert>

#include "openhd_transport_bitrate.hpp"
#include "wave_smartlink.h"
int main() {
  using namespace openhd::bandwidth;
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
}
