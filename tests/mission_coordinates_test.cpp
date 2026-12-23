// Regression test: MISSION_ITEM_INT coordinates must survive download -> upload.
//
//   g++ -std=c++17 -I. tests/mission_coordinates_test.cpp -o /tmp/t && /tmp/t

#include "backend/mission/types.hpp"

#include <cstdio>
#include <random>

static int failures = 0;

static void round_trip(int32_t wire)
{
    const double  degrees = wire / 1e7;   // as MavlinkParser::on_mission_item_int
    const int32_t out     = mission_degrees_to_e7(degrees);
    if (out != wire && ++failures <= 10)
        std::printf("FAIL: %d -> %.7f -> %d\n", wire, degrees, out);
}

int main()
{
    for (int32_t v : {0, 1, -1, 900000000, -900000000, 1800000000, -1800000000})
        round_trip(v);

    std::mt19937 rng(1);
    std::uniform_int_distribution<int32_t> any(-1800000000, 1800000000);
    for (int i = 0; i < 1000000; ++i)
        round_trip(any(rng));

    if (failures) { std::printf("%d failures\n", failures); return 1; }
    std::puts("OK");
}
