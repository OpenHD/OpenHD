#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "openhd_link.hpp"
#include "wave_controls.h"
#include "wave_handoff.h"
#include "wave_video_order.h"

class WaveLink final : public OHDLink {
 public:
  WaveLink(const std::string& name, bool air);
  ~WaveLink() override;
  void start_smartlink(
      uint32_t minimum, uint32_t maximum,
      std::function<void(uint32_t)> recommend,
      std::function<bool()> enabled = [] { return true; });
  void transmit_telemetry_data(TelemetryTxPacket packet) override;
  void transmit_video_data(int camera,
                           const openhd::FragmentedVideoFrame& frame) override;
  void transmit_audio_data(const openhd::AudioPacket& audio) override;
  // IPC liveness is independent of TX permission and remote media readiness.
  bool wait_for_disconnect(std::chrono::milliseconds timeout) const;
  bool session_active() const { return active.load(); }
  bool usage_tx_available() override { return !passive && session_active(); }
  uint64_t video_crypto_generation() const override {
    return active.load() ? media_generation.load() : 0;
  }
  bool transmit_update(const std::vector<uint8_t>& data);
  void on_update(std::function<void(const uint8_t*, size_t)> cb);
  bool take_keyframe_request(int camera) override {
    if (camera < 0 || camera > 1 || !(requested.load() & 0x8000)) return false;
    auto expiry = refresh[camera].exchange(0);
    return expiry && std::chrono::steady_clock::now().time_since_epoch() <
                         std::chrono::nanoseconds(expiry);
  }
  std::shared_ptr<wave::Controls> radio_controls() const {
    return air && has_radio ? controls : nullptr;
  }
  uint64_t drops() const { return rejected.load(); }

  std::array<wave::Measurement, 2> measurements() const;

 private:
  void mark_disconnected();
  mutable std::mutex disconnect_mutex;
  mutable std::condition_variable disconnected;
  std::atomic<uint64_t> refresh[2]{{0}, {0}};
  std::shared_ptr<wave::Controls> controls;
  std::atomic<uint16_t> requested{0};
  std::atomic<bool> has_radio{false};
  mutable std::mutex report_lock;
  std::array<wave::Measurement, 2> reports{};
  void read_reports(uint64_t query_peer);
  bool submit(unsigned stream, const std::vector<uint8_t>& data,
              uint8_t priority = 0);
  void drain(unsigned stream);
  void emit_video(unsigned cam, const uint8_t* payload, unsigned size);
  std::unique_ptr<std::array<wave::Handoff, 6>> handoff;
  std::array<wave::VideoOrder, 2> order;
  void run();
  void cleanup();
  uint32_t* counter(unsigned ring, bool tail);
  uint8_t* slot(unsigned ring, uint32_t idx);
  static constexpr size_t stride = 98432;
  int control = -1, fd[3]{-1, -1, -1};
  uint8_t* map = nullptr;
  bool air;
  bool passive = false;
  std::atomic<uint64_t> media_generation{0};
  std::array<uint64_t, 6> remote_marks{};
  uint64_t generation = 0;
  uint32_t capacity = 0;
  std::atomic<bool> active{false};
  std::atomic<uint32_t> rejected{0};
  std::array<std::mutex, 6> locks;
  std::array<uint64_t, 6> sequences{};
  // Protected by the same per-stream locks as sequences.
  std::array<uint64_t, 2> video_full{}, video_idr{};
  std::array<uint64_t, 2> burst_until{};
  std::array<unsigned, 2> tx_pictures{}, tx_incomplete{}, rx_markers{};
  std::array<bool, 2> tx_damaged{};
  std::mutex update_lock;
  std::function<void(const uint8_t*, size_t)> update;
  std::thread worker, controller;
};
