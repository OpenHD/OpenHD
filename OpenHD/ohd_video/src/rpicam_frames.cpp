// Isolated camera process for OpenHD's rpicam-apps build. One encoded
// callback per record, including parameter-set buffers. Local ABI only.
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <core/rpicam_encoder.hpp>
#include <csignal>
#include <cstdint>
#include <cstdio>

namespace {
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

void send_bytes(const void* ptr, size_t size) {
  auto p = static_cast<const uint8_t*>(ptr);
  while (size) {
    auto n = write(STDOUT_FILENO, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) _exit(2);
    p += n;
    size -= n;
  }
}
}  // namespace

int main(int argc, char** argv) try {
  RPiCamEncoder camera;
  if (!camera.GetOptions()->Parse(argc, argv)) return 2;
  camera.SetEncodeOutputReadyCallback(
      [](void* data, size_t n, int64_t, bool key) {
        if (!n) return;
        if (n > 16 * 1024 * 1024) _exit(2);
        uint32_t header = static_cast<uint32_t>(n) | (key ? 0x80000000u : 0u);
        send_bytes(&header, sizeof(header));
        send_bytes(data, n);
      });
  camera.OpenCamera();
  camera.ConfigureVideo(RPiCamEncoder::FLAG_VIDEO_NONE);
  camera.StartEncoder();
  camera.StartCamera();
  std::signal(SIGINT, stop);
  std::signal(SIGTERM, stop);
  if (fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK) < 0) stopping = 1;
  std::string command;
  while (!stopping) {
    auto msg = camera.Wait();
    if (msg.type != RPiCamApp::MsgType::RequestComplete) break;
    char buf[128];
    auto count = read(STDIN_FILENO, buf, sizeof(buf));
    if (!count || (count < 0 && errno != EAGAIN && errno != EINTR)) break;
    for (ssize_t i = 0; i < count; ++i) {
      if (buf[i] != '\n') {
        if (command.size() >= 32) {
          stopping = 1;
          break;
        }
        command.push_back(buf[i]);
        continue;
      }
      unsigned bps = 0;
      if (command.size() > 1 && command[0] == 'b') {
        auto end = command.data() + command.size();
        auto parsed = std::from_chars(command.data() + 1, end, bps);
        if (parsed.ec == std::errc{} && parsed.ptr == end && bps &&
            !camera.SetBitrate(bps))
          stopping = 1;
      }
      command.clear();
    }
    auto& request = std::get<CompletedRequestPtr>(msg.payload);
    camera.EncodeBuffer(request, camera.VideoStream());
  }
  camera.StopCamera();
  camera.StopEncoder();
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "OpenHD rpicam: %s\n", e.what());
  return 1;
}
