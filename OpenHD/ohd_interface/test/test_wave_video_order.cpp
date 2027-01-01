#include <cassert>
#include <vector>

#include "wave_video_order.h"
#include "wave_video_mtu.h"

static void test_first_group() {
  wave::VideoOrder order;
  std::vector<unsigned> seen;
  auto emit = [&](const uint8_t* d, unsigned) { seen.push_back(d[12]); };
  auto push = [&](unsigned seq, uint8_t nal, unsigned ts = 1) {
    uint8_t rtp[13] = {0x80};
    rtp[4] = ts;
    rtp[12] = nal;
    order.push(seq, rtp, sizeof(rtp), 100, 16667000, emit);
  };

  push(1, 8);  // PPS before the first SPS
  assert(seen.empty() && order.deadline() == 4000100);
  push(0, 7);
  assert((seen == std::vector<unsigned>{7, 8}));
  assert(!order.deadline() && order.stats.late == 0);

  order = {};
  seen.clear();
  push(1, 8);
  order.expire(4000100, emit);
  assert(seen.size() == 1 && order.stats.skipped == 1);
  order = {};
  seen.clear();
  push(7, 1);
  push(8, 2, 2);
  assert((seen == std::vector<unsigned>{1, 2}));
  assert(!order.deadline() && order.stats.boundary == 1);

  order = {};
  seen.clear();
  push(8, 1);
  assert(seen.size() == 1 && !order.deadline());
}

static void test_new_session() {
  wave::VideoOrder order;
  unsigned emitted = 0;
  const uint8_t bytes[12] = {0x80};
  auto on_packet = [&](const uint8_t*, unsigned) { ++emitted; };
  order.push(0, bytes, 12, 1, 9000000, on_packet);
  order.push(2, bytes, 12, 2, 9000000, on_packet);
  assert(order.deadline() && emitted == 1);
  order.reset_session();
  order.expire(5000000, on_packet);
  order.push(0, bytes, 12, 5000001, 9000000, on_packet);
  assert(!order.deadline() && emitted == 2 && order.stats.received == 3);
}
int main() {
  test_new_session();
  using namespace openhd::wave_mtu;
  assert(clamp(1434) == 1434 && clamp(1440) == 1440);
  assert(!parse("--rtp-limit=0") && !parse("--rtp-limit=1497") &&
         !parse("--rtp-limit=1400x") && !parse("--rtp-limit="));
  assert(parse("--rtp-limit=1400"));
  assert(clamp(1434) == 1400 && clamp(1440) == 1400 && clamp(1200) == 1200);
  test_first_group();
  wave::VideoOrder order;
  std::vector<unsigned> seen;
  auto emit = [&](const uint8_t* b, unsigned n) {
    assert(n == 13);
    seen.push_back(b[12]);
  };
  auto send = [&](unsigned seq, uint64_t now, unsigned ts = 1,
                  uint64_t ttl = 16667000) {
    uint8_t b[13] = {0x80};
    b[4] = ts;
    b[12] = seq;
    order.push(seq, b, sizeof(b), now, now + ttl, emit);
  };

  send(0, 0);
  assert(seen.size() == 1 && !order.deadline());
  send(3, 10);
  send(3, 11);
  send(2, 12);
  assert(seen.size() == 1 && order.deadline() == 4000010);
  send(1, 13);
  assert((seen == std::vector<unsigned>{0, 1, 2, 3}));
  assert(!order.deadline());

  // A second erasure must not extend the first waiting window.
  send(5, 20);
  send(7, 1000000);
  send(4, 1500000);
  assert(order.deadline() == 4000020 && seen.back() == 5);
  order.expire(4000020, emit);
  assert(!order.deadline() && seen.back() == 7);
  send(6, 4000030);
  assert(seen.back() == 7);

  send(9, 4100000);
  send(10, 4100001, 2);
  assert(seen.back() == 10 && !order.deadline());
  send(12, 4200000, 2, 50);
  order.expire(4200050, emit);
  assert(seen.back() == 10 && !order.deadline());
  send(64, 5000000);
  send(96, 5000001);
  send(97, 5000002);
  assert(
      (seen == std::vector<unsigned>{0, 1, 2, 3, 4, 5, 7, 9, 10, 64, 96, 97}));

  assert(order.stats.timed_out == 2 && order.stats.boundary == 1);
  assert(order.stats.duplicate == 1 && order.stats.late == 1);
  assert(order.stats.expired == 1 && order.stats.emitted == seen.size());

  // A delayed original can arrive after more than one 8-packet FEC group.
  for (unsigned seq = 99; seq < 130; ++seq) send(seq, 6000000 + seq);
  assert(seen.back() == 97 && order.deadline() == 10000099);
  send(98, 6100000);
  assert(!order.deadline() && seen.back() == 129);
  for (unsigned i = 0; i < 32; ++i)
    assert(seen[seen.size() - 32 + i] == 98 + i);

  // A parity repair just past the old 2 ms limit still completes this
  // picture. A continuous stream never incurs a frame of buffering.
  send(131, 7000000, 3);
  send(130, 9900000, 3);
  assert(!order.deadline() && seen.back() == 131);
  send(132, 9900001, 4);
  assert(!order.deadline() && seen.back() == 132);
  assert(order.stats.emitted == seen.size());
  assert(order.stats.received == order.stats.emitted + order.stats.late +
                                     order.stats.duplicate +
                                     order.stats.expired);
}
