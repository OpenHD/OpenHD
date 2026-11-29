#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace openhd::detection {

inline constexpr char kNpuDevice[] = "/sys/class/devfreq/fde40000.npu";
inline constexpr char kFrameSocket[] = "/run/openhd-npu/frames.sock";
inline constexpr char kResultSocket[] = "/run/openhd-npu-results.sock";
inline constexpr char kMagic[] = "OHD1";
inline constexpr uint8_t kMavlinkDataType = 0x44;
inline constexpr size_t kFrameHeader = 21;
inline constexpr size_t kResultHeader = 15;
inline constexpr size_t kBoxSize = 10;
inline constexpr size_t kMaxBoxes = 8;
inline constexpr uint64_t kMaxAirAgeMs = 350;
inline constexpr size_t kMaxResult = 8 + kResultHeader + kBoxSize * kMaxBoxes;

inline bool available() {
  return access(kNpuDevice, F_OK) == 0 && access(kFrameSocket, W_OK) == 0 &&
         access("/usr/local/share/openhd/npu/yolov5n.rknn", R_OK) == 0;
}

inline bool large_model_available() {
  return access("/usr/local/share/openhd/npu/yolov5n-640.rknn", R_OK) == 0;
}

inline bool nanodet_available() {
  return access("/usr/local/share/openhd/npu/nanodet-plus-416.rknn", R_OK) == 0;
}

inline int active_configuration(bool enabled, int model, int detector, int filter) {
  if (!enabled) return -1;
  const int profile = detector == 1 && nanodet_available() ? 2 :
                      model == 1 && large_model_available() ? 1 : 0;
  return profile | ((filter >= 0 && filter <= 3 ? filter : 0) << 2);
}

inline sockaddr_un address(const char* path) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
  return addr;
}

inline uint64_t monotonic_ms(std::chrono::steady_clock::time_point now =
                                 std::chrono::steady_clock::now()) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             now.time_since_epoch()).count();
}

inline void write_le(uint8_t* bytes, uint64_t value, size_t count) {
  for (size_t i = 0; i < count; ++i) bytes[i] = value >> (i * 8);
}

inline uint64_t read_le(const uint8_t* bytes, size_t count) {
  uint64_t value = 0;
  for (size_t i = 0; i < count; ++i) value |= uint64_t{bytes[i]} << (i * 8);
  return value;
}

struct Result {
  uint64_t captured_ms = 0;
  uint8_t size = 0;
  std::array<uint8_t, 96> payload{};
};

inline bool decode_local_result(const uint8_t* bytes, size_t size,
                                uint64_t now_ms, Result& result) {
  if (size < 8 + kResultHeader || size > kMaxResult) return false;
  const auto captured = read_le(bytes, 8);
  const auto* body = bytes + 8;
  const size_t count = body[14];
  if (std::memcmp(body, kMagic, 4) != 0 || count > kMaxBoxes ||
      size != 8 + kResultHeader + count * kBoxSize ||
      captured <= result.captured_ms || captured > now_ms ||
      now_ms - captured > kMaxAirAgeMs || !read_le(body + 4, 2) ||
      !read_le(body + 6, 2)) {
    return false;
  }
  result.captured_ms = captured;
  result.size = size - 8;
  result.payload.fill(0);
  std::memcpy(result.payload.data(), body, result.size);
  write_le(result.payload.data() + 8, now_ms - captured, 2);
  write_le(result.payload.data() + 10, captured, 4);
  return true;
}

}  // namespace openhd::detection
