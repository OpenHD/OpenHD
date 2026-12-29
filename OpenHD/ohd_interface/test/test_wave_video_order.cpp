#include <cassert>
#include <vector>

#include "wave_video_order.h"

int main() {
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
  assert(seen.size() == 1 && order.deadline() == 2000010);
  send(1, 13);
  assert((seen == std::vector<unsigned>{0, 1, 2, 3}));
  assert(!order.deadline());

  // A second erasure must not extend the first waiting window.
  send(5, 20);
  send(7, 1000000);
  send(4, 1500000);
  assert(order.deadline() == 2000020 && seen.back() == 5);
  order.expire(2000020, emit);
  assert(!order.deadline() && seen.back() == 7);
  send(6, 2000030);
  assert(seen.back() == 7);

  send(9, 3000000);
  send(10, 3000001, 2);
  assert(seen.back() == 10 && !order.deadline());
  send(12, 4000000, 2, 50);
  order.expire(4000050, emit);
  assert(seen.back() == 10 && !order.deadline());
  send(32, 5000000);
  send(40, 5000001);
  send(41, 5000002);
  assert(
      (seen == std::vector<unsigned>{0, 1, 2, 3, 4, 5, 7, 9, 10, 32, 40, 41}));
}
