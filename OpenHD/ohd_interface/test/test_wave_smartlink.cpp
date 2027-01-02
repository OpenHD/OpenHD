#include <cassert>

#include "openhd_transport_bitrate.hpp"
#include "wave_smartlink.h"
int main() {
  using namespace openhd::bandwidth;
  wave::PictureBudget picture_budget;
  assert(picture_budget.apply(30000, 0, 100, 0) == 30000);
  assert(picture_budget.apply(30000, 1, 100, 0) == 26666);
  assert(picture_budget.apply(30000, 1, 100, 100) == 25945);
  assert(picture_budget.apply(30000, 1, 0, 0) == 25945);
  assert(picture_budget.apply(30000, 2, 100, 100) == 24000);
  wave::LocalBudget cap;
  assert(cap.apply(30000, 1000, 99, 1, 0) == 30000);
  assert(cap.apply(30000, 1000, 0, 0, 500000) == 30000);
  assert(cap.apply(30000, 1000, 90, 10, 1000000) == 24000);
  assert(cap.apply(30000, 1000, 100, 0, 1500000) == 24000);
  assert(cap.apply(30000, 1000, 100, 0, 2000000) == 25200);
  assert(cap.apply(13000, 1000, 100, 0, 2100000) == 13000);
  assert(cap.apply(1000, 1000, 0, 100, 2500000) == 1000);
  wave::Activity video;
  assert(!video.outage(1000000, false, {}));
  assert(!video.outage(1600000, true, {}));
  assert(!video.outage(2100000, true, {}));
  assert(video.outage(2200000, true, {1, 1, 200000, 0, 0, 2200000}));
  assert(!video.outage(2300000, true, {2, 1, 200000, 200, 0, 2250000}));
  assert(!video.outage(4000000, true, {}));
  const wave::Radio manual{5, 40, 0};
  assert(manual.request() == 12);
  for (auto invalid :
       {wave::Radio{6, 40, 0}, wave::Radio{5, 80, 0}, wave::Radio{5, 40, 3}}) {
    bool rejected = false;
    try {
      invalid.request();
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    assert(rejected);
  }
  // A requested upshift and a LINK/2 echo alone do not prove capacity.
  wave::RadioBudget radio;
  const wave::Radio typical{2, 40, 1};
  const uint16_t ack = typical.request() | 0x8000;
  assert(radio.limit(typical, ack) == 13200);
  wave::Measurement report{1, 9, 200000, 200, 2, 1000000, -40, 32};
  radio.observe(report, typical, typical.request(), 1000000);
  radio.observe(report, typical, ack, 1600000);
  radio.observe(report, manual, ack, 1000000);
  assert(radio.limit(typical, ack) == 13200);
  radio.observe(report, typical, ack, 1000000);
  assert(radio.limit(typical, ack) == 20600);
  assert(radio.limit(manual, ack) == 20600);
  assert(radio.limit(manual, manual.request() | 0x8000) == 20600);
  assert(radio.limit({0, 20, 2}, ack) == 4700);
  assert(radio.limit(typical, ack) == 4700);
  report.expected = 0;
  radio.observe(report, typical, ack, 1000000);
  assert(radio.limit(typical, ack) == 4700);
  wave::SmartLink limited(9, 1000, 30000, 40000);
  limited.limit_rate(20600);
  report.expected = 200;
  report.missing = 20;
  assert(limited.update(report, 1000000) == 16480);
  assert(wave::RadioBudget::capacity(12) == 40000);
  assert(wave::RadioBudget::capacity(0) == 4700);
  assert(wave::RadioBudget::capacity(13) == 4700);
  wave::Adaptation normal(manual);
  wave::SmartLink nominal(3, 1000, 13000, 40000);
  wave::Measurement measured{0, 3, 200000, 200, 2, 1000, -40, 32};
  for (unsigned i = 1; i <= 4; ++i) {
    measured.serial = i;
    normal.update(measured, 1000, false);
    assert(nominal.update(measured, 1000) == (i < 3 ? 13000 : 15600));
  }
  assert(normal.current().width == 40 && normal.current().parity == 1);
  wave::LossWindow average(100);
  measured.missing = 1;
  assert(average.add(measured) == wave::LossWindow::tolerated);
  measured.missing = 3;
  assert(average.add(measured) == wave::LossWindow::tolerated);
  measured.missing = 6;
  assert(average.add(measured) == wave::LossWindow::severe);
  assert(wave::LossWindow(0).add(measured) == wave::LossWindow::severe);
  assert(wave::LossWindow(300).add(measured) == wave::LossWindow::tolerated);
  measured.missing = 3;
  assert(wave::LossWindow(100).add(measured) == wave::LossWindow::reduce);
  bool invalid_loss = false;
  try {
    wave::LossWindow invalid(1001);
  } catch (const std::invalid_argument&) {
    invalid_loss = true;
  }
  assert(invalid_loss);
  wave::Adaptation adaptive(manual);
  assert(adaptive.current().code() == 3);
  wave::Measurement sample{0, 3, 200000, 200, 0, 1000000, -40, 32};
  for (unsigned i = 1; i <= 24; ++i) {
    sample.serial = i;
    sample.profile = adaptive.current().code();
    auto next = adaptive.update(sample, 1000000, false);
    assert(next.mcs <= 5 && next.width <= 40);
    assert(adaptive.update(sample, 1000000, false).request() == next.request());
  }
  assert(adaptive.current().request() == 12);
  sample.snr = 6;
  for (unsigned i = 25; i <= 26; ++i) {
    sample.serial = i;
    adaptive.update(sample, 1000000, false);
  }
  assert(adaptive.current().code() == 11 && adaptive.current().parity == 2);
  assert(adaptive.update(sample, 1700000, true).code() == 1);
  assert(manual.request() == 12);
  // The secondary camera can send fewer than ten packets per window
  // indefinitely at the outage floor. Count each report only once.
  {
    wave::SmartLink sparse(1, 1000, 8000, 15000);
    wave::Adaptation radio(typical);
    assert(sparse.update({}, 1000000) == 1000);
    assert(radio.update({}, 1000000, true).code() == 1);
    wave::Measurement small{0, 1, 200000, 3, 0, 1000000, -42, 30};
    auto old = small;
    old.profile = 9;
    old.serial = 40;
    assert(radio.update(old, 1000000, false).code() == 1);
    for (unsigned i = 1; i <= 4; ++i) {
      small.serial = i;
      small.received_us += 200000;
      for (int copy = 0; copy < 2; ++copy) {
        assert(sparse.update(small, small.received_us) ==
               (i < 4 ? 1000 : 1200));
        assert(radio.update(small, small.received_us, false).code() ==
               (i < 4 ? 1 : 7));
      }
    }
    small.missing = 1;
    ++small.serial;
    assert(sparse.update(small, small.received_us) == 1000);
    small.missing = 0;
    for (unsigned id : {6, 7, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20}) {
      small.serial = id;
      small.expected = id == 13 ? 0 : 3;
      if (id == 17) sparse.confirm(small.profile = 7);
      assert(sparse.update(small, small.received_us) ==
             (id == 20 ? 1200 : 1000));
    }
  }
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
  // Queue and RC reservations must survive a failed HT40 switch. The
  // second camera cannot borrow a higher ceiling from an unconfirmed ACK.
  {
    auto primary = camera;
    auto secondary = camera;
    primary.weight = 70;
    secondary.id = 1;
    secondary.weight = 30;
    Allocator pair;
    wave::RadioBudget link;
    wave::Measurement fresh{9000, 9, 200000, 200, 0, 1000000, -40, 32};
    const uint16_t narrow = wave::Radio{2, 20, 1}.request() | 0x8000;
    link.observe(fresh, typical, narrow, 1000000);
    assert(link.limit(typical, narrow) == 13200);
    assert(link.limit(typical, ack) == 13200);
    link.observe(fresh, typical, ack, 1000000);
    assert(link.limit(typical, ack) == 20600);
    auto allocate = [&](uint16_t applied, int demand, int time) {
      auto rc = control;
      rc.measured_kbits = demand;
      return pair.calculate(Transport::Wave, link.limit(typical, applied),
                            true, {primary, secondary, rc}, time);
    };
    const auto wide = allocate(ack, 150, 1000);
    const auto failed = allocate(narrow, 600, 1100);
    assert(wide.capacity_kbits == 20600 && failed.capacity_kbits == 13200);
    assert(failed.priority_kbits == 750 && !failed.overcommitted);
    assert(failed.streams[0].percent == 70 && failed.streams[1].percent == 30);
    for (unsigned i = 0; i < 2; ++i)
      assert(failed.streams[i].kbits < wide.streams[i].kbits);
    assert(failed.streams[0].kbits + failed.streams[1].kbits <= failed.pool_kbits);
  }

  // A ground restart can bring both report IDs back to one. Lower IDs
  // within the same authenticated session must still be ignored.
  {
    wave::SmartLink initial(3, 1000, 13000, 40000);
    wave::PeerFeedback peer(7, initial, manual, 100);
    wave::Measurement old{9000, 3, 200000, 200, 0, 1000000, -40, 32};
    wave::Measurement loss{1, 3, 200000, 200, 40, 2000000, -40, 32};
    for (auto& loop : peer.loops) {
      assert(loop.update(old, 1000000) == 13000);
      assert(loop.update(loss, 2000000) == 13000);
    }
    peer.adaptive.update(old, 1000000, false);
    peer.radio_budget.observe(report, typical, ack, 1000000);
    assert(peer.radio_budget.limit(typical, ack) == 20600);
    assert(!peer.synchronize(7, initial, manual, 100));
    assert(peer.loops[0].update(loss, 2000000) == 13000);
    assert(peer.synchronize(8, initial, manual, 100));
    assert(peer.radio_budget.limit(typical, ack) == 13200);
    assert(peer.adaptive.update(loss, 2000000, false).parity == 2);
    for (auto& loop : peer.loops) {
      assert(loop.update(loss, 2000000) == 10400);
      assert(loop.update(loss, 2000001) == 10400);
    }
  }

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
  assert(fast.update(m, m.received_us) == 42000);
  m.serial++;
  m.missing = 12;
  fast.confirm(2);
  m.profile = 2;
  assert(fast.update(m, m.received_us) == 39900);
  m.serial++;
  m.missing = 21;
  assert(fast.update(m, m.received_us) == 31920);
  assert(fast.update(m, m.received_us + 600000) == 1000);
}
