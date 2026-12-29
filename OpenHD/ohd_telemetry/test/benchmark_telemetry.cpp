#include <algorithm>
#include <chrono>
#include <iostream>

#include "internal/UartPrioritizer.h"

int main() {
  using namespace std::chrono;
  volatile uint64_t checksum = 0;
  for (int count : {1, 16, 64}) {
    std::vector<MavlinkMessage> batch(count);
    for (int i = 0; i < count; ++i) {
      auto& msg = batch[i].m;
      msg.magic = MAVLINK_STX;
      msg.sysid = i % 2 ? OHD_SYS_ID_AIR : 1;
      msg.msgid = i % 3 ? MAVLINK_MSG_ID_HEARTBEAT : MAVLINK_MSG_ID_RC_CHANNELS;
      msg.len = i % 3 ? 9 : 42;
      memset(_MAV_PAYLOAD_NON_CONST(&msg), i + 1, msg.len);
    }
    const int iterations = 200000 / count;
    std::vector<double> samples;
    for (int run = 0; run < 7; ++run) {
      const auto begin = steady_clock::now();
      for (int n = 0; n < iterations; ++n) {
        checksum += get_size(batch);
        auto packets = aggregate_pack_messages(batch);
        auto sorted = UartPrioritizer{}.sort_by_priority(batch, {});
        checksum += packets.back().aggregated_data->size() +
                    sorted.front().uart_priority;
      }
      samples.push_back(
          duration<double, std::nano>(steady_clock::now() - begin).count() /
          (iterations * count));
    }
    std::sort(samples.begin(), samples.end());
    std::cout << count << " messages: " << samples[3] << " ns/message\n";
  }
  std::cout << "checksum " << checksum << "\n";
}
