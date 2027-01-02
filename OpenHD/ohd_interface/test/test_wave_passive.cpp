// Linux IPC regression client. Its test peer supplies synthetic RX ring data.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "wave_runtime.h"

#include <cassert>
#include <condition_variable>
#include <iostream>

int main(int argc, char** argv) {
  assert(argc == 3);
  std::mutex lock;
  std::condition_variable changed;
  int count = 0;
  auto client = std::make_shared<WaveLink>(argv[1], false);
  auto& link = *client;
  assert(!wave::session_failure(nullptr, nullptr));
  assert(!wave::session_failure(&link, nullptr));
  auto store = std::make_shared<wave::Store>("");
  wave::Runtime runtime(wave::Channel::Passive, 149, 1, 10, "", store);
  assert(runtime.start(client));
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
  if (std::string(argv[2]) == "Wave IPC disconnected") {
    assert(!link.wait_for_disconnect(std::chrono::milliseconds(2100)));
    assert(!wave::session_failure(&link, &runtime));
    assert(!link.video_crypto_generation() && !link.usage_tx_available());
    std::cout << "still waiting" << std::endl;
  }
  std::unique_lock<std::mutex> guard(lock);
  assert(changed.wait_for(guard, std::chrono::seconds(9),
                          [&] { return count == 3; }));
  assert(!link.usage_tx_available() && !link.transmit_update({2}));
  assert(link.drops() == 2);
  guard.unlock();
  assert(!wave::session_failure(&link, &runtime));
  std::cout << "received" << std::endl;
  if (std::string(argv[2]) == "Wave IPC disconnected") {
    assert(link.wait_for_disconnect(std::chrono::seconds(4)));
    assert(link.wait_for_disconnect(std::chrono::milliseconds(0)));
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (std::chrono::steady_clock::now() < deadline) {
    if (auto reason = wave::session_failure(&link, &runtime)) {
      assert(std::string(reason) == argv[2]);
      if (runtime.failure()) {
        assert(link.session_active());
      } else {
        assert(!link.session_active() && !link.video_crypto_generation());
      }
      assert(!link.usage_tx_available());
      return 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return 1;
}
