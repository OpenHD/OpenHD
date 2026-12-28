#pragma once
#include <array>
#include <atomic>
#include <string>
#include <thread>

#include "openhd_link.hpp"
#include "wave_smartlink.h"

class WaveLink final : public OHDLink {
 public:
  WaveLink(const std::string& name, bool air);
  ~WaveLink() override;
  void start_smartlink(uint32_t minimum, uint32_t maximum,
                       std::function<void(uint32_t)> recommend);
  void transmit_telemetry_data(TelemetryTxPacket packet) override;
  void transmit_video_data(int camera,
                           const openhd::FragmentedVideoFrame& frame) override;
  void transmit_audio_data(const openhd::AudioPacket& audio) override;
  bool usage_tx_available() override { return active.load(); }
  uint64_t video_crypto_generation() const override {
    return active.load() ? generation : 0;
  }
  bool transmit_update(const std::vector<uint8_t>& data);
  void on_update(std::function<void(const uint8_t*, size_t)> cb);
  uint64_t drops() const { return rejected.load(); }

  std::array<wave::Measurement, 2> measurements() const;

 private:
  mutable std::mutex report_lock;
  std::array<wave::Measurement, 2> reports{};
  void read_reports();
  bool submit(unsigned stream, const std::vector<uint8_t>& data);
  void drain(unsigned stream);
  void run();
  void cleanup();
  uint32_t* counter(unsigned ring, bool tail);
  uint8_t* slot(unsigned ring, uint32_t idx);
  static constexpr size_t stride = 98432;
  int control = -1, fd[3]{-1, -1, -1};
  uint8_t* map = nullptr;
  bool air;
  uint64_t generation = 0;
  uint32_t capacity = 0;
  std::atomic<bool> active{false};
  std::atomic<uint32_t> rejected{0};
  std::array<std::mutex, 6> locks;
  std::array<uint64_t, 6> sequences{};
  std::mutex update_lock;
  std::function<void(const uint8_t*, size_t)> update;
  std::thread worker, controller;
};
