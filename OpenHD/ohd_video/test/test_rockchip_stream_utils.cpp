#include <atomic>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

#include "../inc/camera_enums.hpp"
#include "../src/rockchip_stream_utils.h"

using namespace std::chrono_literals;
using namespace openhd::mpp;

void check(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}

int main() {
  struct Region { int quality; } region{-10};
  struct PointerConfig { int number; Region* regions; } pointer{};
  struct ArrayConfig { int number; Region regions[2]; } array{};
  set_single_roi(pointer, region);
  set_single_roi(array, region);
  check(pointer.number == 1 && pointer.regions == &region, "ROI pointer");
  check(array.number == 1 && array.regions[0].quality == -10 &&
            array.regions[1].quality == 0, "ROI array");
  const auto timestamp_now = std::chrono::steady_clock::time_point{100s};
  check(capture_time_from_us(99'980'000, timestamp_now) == timestamp_now - 20ms,
        "capture PTS did not preserve encoder latency");
  check(capture_time_from_us(0, timestamp_now) == timestamp_now &&
        capture_time_from_us(100'000'001, timestamp_now) == timestamp_now &&
        capture_time_from_us(1, timestamp_now) == timestamp_now &&
        capture_time_from_us(UINT64_MAX, timestamp_now) == timestamp_now,
        "invalid capture PTS escaped its clock bounds");
  const uint8_t h264_idr[] = {0,0,0,1,0x67,1,0,0,1,0x68,1,0,0,0,1,0x65,1};
  const uint8_t h264_p[] = {0,0,1,0x41,1};
  const uint8_t h265_idr[] = {0,0,0,1,0x40,1,0,0,1,0x26,1};
  const uint8_t partial[] = {0,0,0,1};
  check(annex_b_keyframe(h264_idr, sizeof(h264_idr), false), "SPS/PPS-prefixed IDR lost");
  check(annex_b_keyframe(h265_idr, sizeof(h265_idr), true), "H265 IDR lost");
  check(!annex_b_keyframe(h264_p, sizeof(h264_p), false) &&
        !annex_b_keyframe(partial, sizeof(partial), false), "non-IDR/truncated data marked IDR");
  check(live_slice_blocks(1920, 1080, false) == 4080, "AVC 34 rows");
  check(live_slice_blocks(1920, 1080, true) == 1020, "HEVC 17 rows");
  check(live_slice_blocks(1280, 720, false) == 1840, "odd AVC row count");
  check(slice_packet(true, false, false, false, true) == SlicePacket::Whole &&
        slice_packet(true, true, true, true, true) == SlicePacket::Whole,
        "complete MPP packet must not stall or restart the worker");
  check(slice_packet(true, true, true, false, true) == SlicePacket::More &&
        slice_packet(false, true, false, false, true) == SlicePacket::More &&
        slice_packet(false, true, false, true, true) == SlicePacket::Last &&
        slice_packet(false, true, false, true, false) == SlicePacket::Last,
        "incremental MPP output and empty end marker");
  check(slice_packet(true, true, false, false, true) == SlicePacket::Invalid &&
        slice_packet(false, true, true, true, true) == SlicePacket::Invalid &&
        slice_packet(false, false, false, true, true) == SlicePacket::Invalid &&
        slice_packet(true, true, true, true, false) == SlicePacket::Invalid &&
        slice_packet(false, true, false, false, false) == SlicePacket::Invalid,
        "malformed MPP sequence accepted");
  const uint8_t avc_pair[] = {
      0,0,0,1,0x67,0x80, 0,0,1,0x68,0x80, 0,0,1,0x06,6,0x80,
      0,0,0,1,0x65,0x80,0,0,3,1,0x41,0x80, 0,0,1,0x65,0x80};
  const auto pair = avc_slices(avc_pair, sizeof(avc_pair));
  check(pair.idr && pair.second == sizeof(avc_pair) - 5,
        "split config, SEI or escaped payload instead of second AVC slice");
  for (size_t n = 0; n < sizeof(avc_pair); ++n)
    check(!avc_slices(avc_pair, n).second, "split on a truncated AVC prefix");
  const uint8_t predicted[] = {0,0,1,0x41,0x80, 0,0,0,1,0x41,0x80};
  check(!avc_slices(predicted, sizeof(predicted)).idr &&
        avc_slices(predicted, sizeof(predicted)).second == 5,
        "four-byte AVC slice boundary");
  check(live_idr_qp_min(true, 1920, 1080, 60, 15000, 5, 51) == 27 &&
            live_idr_qp_min(true, 1920, 1080, 60, 13000, 5, 24) == 24 &&
            live_idr_qp_min(true, 1920, 1080, 60, 15000, 30, 45) == 30,
        "IDR floor must respect the configured QP range");
  check(live_idr_qp_min(false, 1920, 1080, 60, 15000, 5, 51) == 5 &&
            live_idr_qp_min(true, 1920, 1080, 30, 15000, 5, 51) == 5 &&
            live_idr_qp_min(true, 1280, 720, 60, 15000, 5, 51) == 5 &&
            live_idr_qp_min(true, 1920, 1080, 60, 20000, 5, 51) == 5,
        "unexpected QP change outside low-rate 1080p60 AVC");
  check(live_startup_frames(true, true, 1920, 1080, 60, 12000, 9) == 9 &&
            live_startup_frames(true, true, 1920, 1080, 60, 12000, 68) == 9 &&
            live_startup_frames(true, true, 1920, 1080, 60, 12000, 3) == 3 &&
            live_startup_frames(false, true, 1920, 1080, 60, 12000, 9) == 0 &&
            live_startup_frames(true, false, 1920, 1080, 60, 12000, 9) == 0 &&
            live_startup_frames(true, true, 1920, 1080, 60, 15000, 9) == 0 &&
            live_startup_frames(true, true, 1280, 720, 60, 12000, 9) == 0 &&
            live_startup_frames(true, true, 1920, 1080, 30, 12000, 9) == 0,
        "startup QP limit outside the tested profile or first sweep");
  check(live_p_qp_min(true, 5, 51) == 32 && live_p_qp_min(true, 5, 28) == 28 &&
            live_p_qp_min(true, 36, 51) == 36 && live_p_qp_min(false, 6, 51) == 6,
        "startup QP limit must respect user settings and expire");
  std::array<uint8_t, 24 * 16> y;
  y.fill(255);
  for (int row = 0; row < 16; ++row)
    std::fill_n(y.data() + row * 24, 16, 40);
  check(live_luma(y.data(), y.size(), 24, 16, 16) == 40 &&
            !live_luma(nullptr, y.size(), 24, 16, 16) &&
            !live_luma(y.data(), y.size() - 1, 24, 16, 16) &&
            !live_luma(y.data(), y.size(), 15, 16, 16) &&
            !live_luma(y.data(), y.size(), 0, 0, 0),
        "sample only valid visible luma, excluding row padding");
  ExposureStep exposure;
  check(!exposure.observe(40) && !exposure.observe(45) &&
            exposure.observe(51) && exposure.observe(51) &&
            !exposure.observe(51) && exposure.observe(15) &&
            !exposure.observe(std::nullopt) && !exposure.observe(240),
        "limit both directions for two pictures and forget stale samples");
  RecoveryCadence cadence;
  cadence.reset(300, 60);
  for (int i = 1; i < 180; ++i) check(!cadence.due(false), "early bootstrap");
  check(cadence.due(false), "missing bootstrap");
  for (int i = 1; i < 300; ++i) check(!cadence.due(false), "extra IDR");
  check(cadence.due(false), "missing periodic IDR");
  cadence.reset(300, 60);
  check(cadence.due(true), "explicit IDR ignored");
  for (int i = 1; i < 300; ++i) check(!cadence.due(false), "duplicate IDR");
  check(cadence.due(false), "cadence lost after keyframe request");
  cadence.reset(300, 60, false);
  for (int i = 0; i < 900; ++i)
    check(cadence.due(i == 199) == (i == 199), "refresh-only IDR cadence");
  cadence.reset(3, 60);
  check(!cadence.due(false) && !cadence.due(false) && cadence.due(false),
        "periodic IDR not restored on reconfiguration");
  const auto rows = intra_refresh_plan(1080, false, 4);
  check(rows.gop == 17 && rows.sweep_frames == 17 && rows.idr_period == 300,
        "H.264 sweep and compatibility IDR cadence differ");
  check(!rows.strip(0), "refresh started on the IDR");
  check(rows.strip(1) == std::pair{0, 64} &&
        rows.strip(2) == std::pair{32, 96} &&
        rows.strip(17) == std::pair{992, 88} &&
        rows.strip(18) == rows.strip(1),
        "H.264 refresh overlap or bottom clipping differs");
  const auto columns = intra_refresh_plan(1920, true, 1);
  check(columns.gop == 30 && columns.sweep_frames == 30 && columns.idr_period == 300,
        "HEVC sweep used the wrong coding block size");
  check(columns.strip(2) == std::pair{0, 128} &&
        columns.strip(3) == std::pair{0, 192} &&
        columns.strip(31) == columns.strip(1), "HEVC refresh overlap differs");

  Nv12Layout padded{32, 32 * 16};
  check(padded.fits(32 * 16 * 3 / 2, 16, 10), "padded NV12 rejected");
  check(padded.matches(32, 16), "compatible DMA layout rejected");
  check(!padded.matches(16, 16), "incompatible DMA stride accepted");
  check(!padded.matches(32, 10), "incompatible DMA UV offset accepted");
  check(!padded.fits(512, 16, 10), "truncated chroma accepted");
  check(!padded.fits(768, 33, 10), "invalid width accepted");
  check(!Nv12Layout{0, 0}.matches(0, 0), "zero stride accepted");
  check(!Nv12Layout{std::numeric_limits<size_t>::max(), 0}.fits(768, 16, 10),
        "overflowing layout accepted");

  check(padded.centered_crop(768, 16, 10, 10, 4) ==
            std::pair<size_t, size_t>{66, 546},
        "center crop did not preserve NV12 chroma alignment");
  check(padded.centered_crop(768, 16, 10, 16, 10) ==
            std::pair<size_t, size_t>{0, 512} &&
        !padded.centered_crop(512, 16, 10, 10, 4) &&
        !padded.centered_crop(768, 16, 10, 18, 4),
        "invalid crop accepted or full frame shifted");

  const VideoFormat widescreen{VideoCodec::H265, 1280, 720, 120};
  const auto p480 = scaled_video_format(widescreen, 480);
  check(p480.width == 854 && p480.height == 480 && p480.framerate == 120 &&
            p480.videoCodec == VideoCodec::H265,
        "480p output changed cadence or codec");
  const auto p540 = scaled_video_format(widescreen, 540);
  check(p540.width == 960 && p540.height == 540, "540p widescreen output was wrong");
  check(scaled_video_format({VideoCodec::H264, 960, 720, 60}, 480).width == 640,
        "4:3 camera was stretched");
  check(scaled_video_format(widescreen, 0) == widescreen &&
            scaled_video_format(widescreen, 1080) == widescreen &&
            scaled_video_format(widescreen, 1080, true).height == 1080,
        "off, oversize or legacy HDMI scaling changed unexpectedly");

  CaptureSequence sequence;
  check(sequence.observe(0xfffffffeU) == 0, "first sequence has drops");
  check(sequence.observe(1) == 2, "wrap gap not counted");
  check(sequence.observe(0) == 0, "reset counted as a huge gap");
  check(sequence.observe(0) == 0, "duplicate counted as gap");
  check(sequence.observe(3) == 2, "ordinary gap missing");
  sequence.reset();
  check(sequence.observe(99) == 0, "restart retained old sequence");

  LatencySamples latency;
  for (int i = 1; i <= 100; ++i) latency.add(i);
  auto samples = latency.take();
  check(LatencySamples::percentile(samples, 50) == 50, "p50 wrong");
  check(LatencySamples::percentile(samples, 95) == 95, "p95 wrong");
  check(latency.take().empty(), "window not cleared");
  for (int i = 0; i < 1000; ++i) latency.add(i);
  samples = latency.take();
  check(
      samples.size() == 512 && samples.front() == 488 && samples.back() == 999,
      "sample storage not bounded to latest observations");

  SlotQueue<int, 3> queue;
  auto a = queue.reserve(), b = queue.reserve(), c = queue.reserve();
  check(a && b && c && !queue.reserve(), "pool overcommitted");
  check(queue.publish(*a, 11) && queue.publish(*b, 22), "publish failed");
  const auto active = queue.wait(0ms).value();
  check(active.first == *a && active.second == 11, "FIFO broken");
  queue.discard_pending();
  auto freed = queue.reserve();
  check(freed && *freed == *b && !queue.reserve(),
        "discard reused an active or producer-owned buffer");
  queue.release(*freed);
  queue.release(*c);
  queue.release(active.first);
  auto next = queue.reserve();
  check(next && queue.publish(*next, 33), "recycled slot unusable");
  queue.stop();
  check(!queue.wait(0ms) && !queue.reserve(), "stop retained queued work");
  queue.reset();
  auto waiter = std::async(std::launch::async, [&] { return queue.wait(5s); });
  queue.stop();
  check(waiter.wait_for(500ms) == std::future_status::ready && !waiter.get(),
        "stop did not wake consumer");

  // Deliberately stall the consumer. Producers must remain nonblocking and
  // may never overwrite a buffer still held by the consumer.
  queue.reset();
  auto held = queue.reserve();
  check(held && queue.publish(*held, 42), "cannot enqueue stalled slot");
  const auto stalled = queue.wait(0ms).value();
  check(stalled.first == *held && stalled.second == 42, "wrong stalled slot");
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 10000; ++i) {
    auto slot = queue.reserve();
    if (slot) {
      check(*slot != stalled.first,
            "producer reused stalled consumer's buffer");
      queue.publish(*slot, i);
    }
  }
  check(std::chrono::steady_clock::now() - begin < 500ms,
        "producer waited on stalled consumer");
  queue.stop();
  queue.release(stalled.first);
  // Capture leases survive pending-work cancellation while an encoder owns
  // them, and are returned exactly once when that encoder releases its job.
  std::atomic<int> returned{0};
  SlotQueue<std::shared_ptr<int>, 2> leases;
  auto first = leases.reserve(), second = leases.reserve();
  auto make_lease = [&] {
    return std::shared_ptr<int>(new int(1), [&](int* value) {
      delete value;
      ++returned;
    });
  };
  check(first && second && leases.publish(*first, make_lease()) &&
            leases.publish(*second, make_lease()),
        "cannot enqueue capture leases");
  auto owned = leases.wait(0ms);
  leases.stop();
  check(returned == 1, "stop released an encoder-owned capture lease");
  owned.reset();
  check(returned == 2, "capture lease was not returned exactly once");
  std::cout << "MPP layout, sequence, latency, pool ownership and overload "
               "checks passed\n";
}
