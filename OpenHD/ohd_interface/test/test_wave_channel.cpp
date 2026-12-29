#include <cassert>
#include <deque>

#include "wave_channel.h"
using wave::Channel;
struct Pair {
  uint64_t now = 0;
  bool lose_up = false, lose_down = false, fail_air = false;
  unsigned dropped = 0;
  uint8_t g = 149, a = 149, p = 149;
  static bool allowed(int ch) { return ch == 149 || ch == 157; }
  std::deque<Channel::Packet> up, down;
  Channel ground{Channel::Ground,
                 149,
                 1,
                 allowed,
                 [&](int ch) {
                   g = ch;
                   return true;
                 },
                 [&](auto msg) {
                   if (!lose_up && g == a) up.push_back(msg);
                 }};
  Channel air{Channel::Air,
              149,
              1,
              allowed,
              [&](int ch) {
                if (fail_air) return false;
                a = ch;
                return true;
              },
              [&](auto msg) {
                if (dropped) {
                  --dropped;
                  return;
                }
                if (!lose_down) down.push_back(msg);
              }};
  Channel passive{Channel::Passive,
                  149,
                  1,
                  allowed,
                  [&](int ch) {
                    p = ch;
                    return true;
                  },
                  [](auto) { assert(false); }};
  void run(int ms) {
    for (int i = 0; i < ms; i += 25, now += 25) {
      ground.tick(now);
      for (const auto& msg : up) air.receive(msg, now);
      up.clear();
      air.tick(now);
      for (const auto& msg : down) {
        if (a == g) ground.receive(msg, now);
        if (a == p) passive.receive(msg, now);
      }
      down.clear();
      passive.tick(now);
    }
  }
  void verify(int ch) {
    assert(a == ch && p == ch && g == ch);
    assert(air.ready() && passive.ready() && ground.ready());
  }
};
int main() {
  Pair test;
  assert(!test.air.request(157, 1, 0) && !test.passive.request(157, 1, 0));
  assert(!test.ground.request(153, 1, 0));
  test.dropped = 3;
  assert(test.ground.request(157, 1, 0));
  assert(!test.ground.request(149, 2, 0));
  test.run(125);
  assert(test.g == 149 && test.p == 149 && test.a == 149);
  test.run(50);
  assert(test.g == 157 && test.p == 157 && test.a == 157);
  test.run(5000);
  test.verify(157);
  assert(test.ground.request(149, 2, test.now));
  test.run(3000);
  test.verify(149);
  for (unsigned loss = 0; loss < 5; ++loss) {
    Pair x;
    x.lose_down = loss == 0;
    x.lose_up = loss == 1;
    x.fail_air = loss == 2;
    assert(x.ground.request(157, 8, 0));
    x.run(1000);
    if (loss >= 3) x.verify(157);
    if (loss == 3) x.lose_down = true;
    if (loss == 4) x.lose_up = true;
    x.run(5500);
    x.verify(149);
  }
  Pair bad;
  bad.air.receive({'W', 'C', 'H', 1, 1, 157, 149, 2, 1, 0, 0, 0}, 0);
  bad.air.receive({'W', 'C', 'H', 1, 1, 157, 149, 1, 0, 0, 0, 0}, 0);
  bad.run(500);
  bad.verify(149);
}
