// Shielded RF fixture. Read the same encoder records as LibcameraAppStream.
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <iostream>
#include <string>

#include "openhd_rtp.h"
#include "rpicam_frames.h"
#include "wave_link.h"

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  const auto kbps = std::stoul(argv[2]), seconds = std::stoul(argv[3]);
  if (!kbps || kbps > 30000 || !seconds || seconds > 120) return 2;
  WaveLink link(argv[1], true);
  openhd::RTPHelper rtp(false);
  rtp.enable_early_batches();
  openhd::CameraFrames records;
  unsigned pictures = 0, markers = 0, keys = 0, batches = 0, packets = 0;
  bool keyframe = false;
  rtp.set_out_cb([&](auto fragments) {
    openhd::FragmentedVideoFrame frame{};
    frame.is_idr_frame = keyframe;
    frame.is_subframe_batch = rtp.split_picture();
    for (const auto& p : fragments) {
      markers += !!(p->at(1) & 128);
      ++packets;
    }
    batches += frame.is_subframe_batch;
    frame.rtp_fragments = std::move(fragments);
    link.transmit_video_data(0, frame);
  });
  // Start only once WaveLink has negotiated the session. Otherwise camera
  // buffers accumulate during pairing and hit the TX ring all at once.
  const std::string command =
      "sleep " + std::to_string(seconds) +
      " | ./openhd-rpicam-frames -t 0 --inline --nopreview --keypress "
      "--codec h264 --width 1280 --height 720 --framerate 60 --profile high "
      "--level 4.2 --bitrate " +
      std::to_string(kbps * 1000) +
      " --intra 5 --flush -o - --qp-min 10 --qp-max 51";
  auto* camera = popen(command.c_str(), "r");
  if (!camera) return 1;
  bool valid = true;
  uint8_t bytes[65536];
  while (true) {
    auto n = read(fileno(camera), bytes, sizeof bytes);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      valid = false;
      break;
    }
    if (!n) break;
    if (!records.push(bytes, n, [&](auto p, size_t size, bool key) {
          keyframe = key;
          keys += key;
          ++pictures;
          rtp.feed_multiple_nalu(p, size);
        })) {
      valid = false;
      break;
    }
  }
  const int status = pclose(camera);
  std::cout << "CAMERA pi pictures=" << pictures << " markers=" << markers
            << " keys=" << keys << " packets=" << packets
            << " split_batches=" << batches << " rejected=" << link.drops()
            << std::endl;
  return !valid || status || link.drops() || !pictures || pictures != markers ||
         !records.complete();
}
