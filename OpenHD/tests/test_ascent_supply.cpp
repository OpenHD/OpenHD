#include "../ohd_telemetry/src/internal/ascent_supply.hpp"
#include <cassert>

int main() {
  using openhd::ascent_supply_mv;
  int reads = 0;
  assert(ascent_supply_mv([&] { ++reads; return 512; }) == 14100);
  assert(reads == 10);
  assert(ascent_supply_mv([] { return -1; }) == -1);
  assert(ascent_supply_mv([] { return 0; }) == -1);
  assert(ascent_supply_mv([] { return 1023; }) == -1);
  assert(ascent_supply_mv([] { return 1; }) == -1);
  reads = 0;
  assert(ascent_supply_mv([&] { return ++reads == 4 ? -1 : 512; }) == -1);
  reads = 0;
  assert(ascent_supply_mv([&] { return ++reads <= 5 ? 256 : 512; }) == 10500);
}
