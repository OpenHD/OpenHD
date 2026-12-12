#include "wb_video_latency.h"

#include <cassert>

namespace timing = openhd::wb_latency;

int main() {
  // A marker with one CSRC, plus two payload bytes.
  const std::vector<uint8_t> marker{
      0x81, 0xe0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 1, 0, 0, 0, 3, 0x61, 0xaa};
  const auto marked = timing::stamp(marker, 1441, 12345678);
  assert(marked && marked->size() == marker.size() + timing::timing_size);
  assert((*marked)[0] == 0x91 && (*marked)[1] == marker[1]);
  const auto stamp = timing::read_stamp(marked->data(), marked->size());
  assert(stamp && stamp->header_size == 16 && stamp->air_us == 12345678);
  assert(std::equal(marked->end() - 2, marked->end(), marker.end() - 2));
  assert(!timing::stamp(*marked, 1441, 12345679));
  assert(!timing::stamp(marker, marker.size(), 12345678));
  assert(!timing::read_stamp(marked->data(), 20));
  auto non_marker = marker;
  non_marker[1] &= ~0x80;
  assert(!timing::stamp(non_marker, 1441, 12345678));

  timing::ReceiverTiming receiver;
  receiver.picture_end(0, 110000, 104000);
  assert(!receiver.sample(0, 104000));
  receiver.clock_response(100000, 110000, 104000);
  auto reading = receiver.sample(0, 104000);
  assert(reading && reading->delay_us == 2000 && reading->uncertainty_us == 2000);
  assert(!receiver.sample(1, 104000));
  receiver.picture_end(0, 112000, 110000);
  reading = receiver.sample(0, 110000);
  assert(reading && reading->delay_us == 4000);
  assert(!receiver.sample(0, 2100000));
  receiver.picture_end(0, 7100000, 7094000);
  assert(!receiver.sample(0, 7094000));
}
