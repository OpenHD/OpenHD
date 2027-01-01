// Linux IPC regression client. Its test peer supplies synthetic RX ring data.
#include "wave_link.h"

#include <cassert>
#include <condition_variable>
#include <iostream>

int main(int argc, char** argv) {
  assert(argc == 2);
  std::mutex lock;
  std::condition_variable changed;
  int count = 0;
  WaveLink link(argv[1], false);
  assert(!link.usage_tx_available() && !link.video_crypto_generation());
  assert(!link.transmit_update({1}));
  link.register_on_receive_video_data_cb([&](int cam, auto data, int n) {
    std::lock_guard<std::mutex> guard(lock);
    assert(cam == 0 && n == 1400);
    // Stale data has a distinct first byte, even when its sequence matches.
    assert(count < 3 && data[0] == 10 + count);
    assert(link.video_crypto_generation() == (count == 0 ? 42 : 43));
    ++count;
    changed.notify_one();
  });
  std::cout << "waiting" << std::endl;
  std::unique_lock<std::mutex> guard(lock);
  assert(changed.wait_for(guard, std::chrono::seconds(5),
                          [&] { return count == 3; }));
  assert(!link.usage_tx_available() && !link.transmit_update({2}));
  assert(link.drops() == 2);
}
