// Shielded hardware test. No files, display, UDP relay or jitter buffer.
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <thread>
#include <vector>

#include "wave_link.h"

namespace {
using Clock = std::chrono::steady_clock;
struct Counters {
  std::atomic<unsigned> packets{0}, markers{0}, decoded{0}, rejected{0};
  std::atomic<uint64_t> bytes{0};
  std::vector<uint64_t> output_age_us;
  void count(const uint8_t* p, size_t n) {
    ++packets;
    bytes += n;
    if (p[1] & 0x80) ++markers;
  }
};
void decoded(GstElement* sink, GstBuffer* buffer, GstPad*, gpointer data) {
  auto& stats = *static_cast<Counters*>(data);
  ++stats.decoded;
  const auto pts = GST_BUFFER_PTS(buffer);
  auto clock = gst_element_get_clock(sink);
  if (!clock) return;
  auto now = gst_clock_get_time(clock);
  gst_object_unref(clock);
  auto base = gst_element_get_base_time(sink);
  if (GST_CLOCK_TIME_IS_VALID(pts) && now >= base && now - base >= pts)
    stats.output_age_us.push_back((now - base - pts) / GST_USECOND);
}
bool pump(GstAppSink* sink, WaveLink& link, Counters& c) {
  auto sample = gst_app_sink_try_pull_sample(sink, 50 * GST_MSECOND);
  if (!sample) return !gst_app_sink_is_eos(sink);
  auto buffer = gst_sample_get_buffer(sample);
  GstMapInfo m{};
  bool ok = gst_buffer_map(buffer, &m, GST_MAP_READ);
  if (ok) {
    ok = m.size >= 12 && m.size <= 1300;
    if (ok) {
      c.count(m.data, m.size);
      openhd::FragmentedVideoFrame frame{};
      frame.is_subframe_batch = true;
      frame.rtp_fragments.emplace_back(
          std::make_shared<std::vector<uint8_t>>(m.data, m.data + m.size));
      link.transmit_video_data(0, frame);
    }
    gst_buffer_unmap(buffer, &m);
  }
  gst_sample_unref(sample);
  return ok;
}
}  // namespace
int main(int argc, char** argv) {
  const bool pattern = argc == 6 && std::string(argv[5]) == "--test-pattern";
  const bool smart = argc == 6 && std::string(argv[5]) == "--smart";
  if (argc != 5 && !pattern && !smart) return 2;
  const bool air = std::string(argv[2]) == "air";
  const auto kbps = std::stoul(argv[3]), seconds = std::stoul(argv[4]);
  if ((!air && std::string(argv[2]) != "ground") || !kbps || kbps > 30000 ||
      !seconds || seconds > 120)
    return 2;
  if ((pattern && !air) || (smart && (!air || kbps < 1000))) return 2;
  const auto initial = smart ? std::min(kbps, 13000ul) : kbps;
  gst_init(nullptr, nullptr);
  // The Pi 4 fixture with bcm2835-codec can report EOS on the first
  // colorimetry change. Keep VUI disabled only on the synthetic source.
  const std::string encoder =
      pattern ? "videotestsrc is-live=true pattern=ball ! "
                "video/x-raw,format=I420,width=640,height=360,framerate=30/1 ! "
                "x264enc insert-vui=false tune=zerolatency "
                "speed-preset=ultrafast key-int-max=30 bitrate=" +
                    std::to_string(kbps)
              : "v4l2src device=/dev/video0 ! "
                "video/x-raw,format=NV12,width=1280,height=720 ! mpph264enc "
                "name=encoder "
                "header-mode=1 gop=30 bps=" +
                    std::to_string(initial * 1000);
  std::string pipeline =
      air ? encoder +
                " ! h264parse ! rtph264pay pt=96 mtu=1300 ! appsink name=rtp "
                "max-buffers=4 sync=false"
          : "appsrc name=rtp is-live=true do-timestamp=true format=time "
            "max-bytes=83200 "
            "caps=application/"
            "x-rtp,media=video,encoding-name=H264,clock-rate=90000,payload=96 "
            "! rtph264depay ! h264parse ! "
            "video/x-h264,stream-format=byte-stream,alignment=au "
            "! v4l2h264dec ! fakesink name=output signal-handoffs=true "
            "sync=false";
  GError* error = nullptr;
  auto pipe = gst_parse_launch(pipeline.c_str(), &error);
  if (error) {
    std::cerr << error->message << std::endl;
    g_error_free(error);
    if (pipe) gst_object_unref(pipe);
    return 1;
  }
  Counters c;
  auto rtp = gst_bin_get_by_name(GST_BIN(pipe), "rtp");
  auto bus = gst_element_get_bus(pipe);
  auto mpp = smart ? gst_bin_get_by_name(GST_BIN(pipe), "encoder") : nullptr;
  bool ok = !smart || mpp;
  std::atomic<uint32_t> target{static_cast<uint32_t>(initial)};
  unsigned applied = initial;
  {
    WaveLink link(argv[1], air);
    if (smart)
      link.start_smartlink(1000, kbps, [&](uint32_t rate) { target = rate; });
    if (!air) {
      auto output = gst_bin_get_by_name(GST_BIN(pipe), "output");
      g_signal_connect(output, "handoff", G_CALLBACK(decoded), &c);
      gst_object_unref(output);
      link.register_on_receive_video_data_cb([&](int i, auto data, int n) {
        if (i) return;
        auto src = GST_APP_SRC(rtp);
        if (n < 12 || n > 1300 ||
            gst_app_src_get_current_level_bytes(src) + n >
                gst_app_src_get_max_bytes(src)) {
          ++c.rejected;
          return;
        }
        c.count(data, n);
        auto b = gst_buffer_new_allocate(nullptr, n, nullptr);
        gst_buffer_fill(b, 0, data, n);
        if (gst_app_src_push_buffer(src, b) != GST_FLOW_OK) ++c.rejected;
      });
    }
    ok = ok && gst_element_set_state(pipe, GST_STATE_PLAYING) !=
         GST_STATE_CHANGE_FAILURE;
    auto end = Clock::now() + std::chrono::seconds(seconds);
    while (ok && Clock::now() < end) {
      if (smart && applied != target.load()) {
        const auto requested = target.load();
        g_object_set(mpp, "bps", requested * 1000u, nullptr);
        guint actual = 0;
        g_object_get(mpp, "bps", &actual, nullptr);
        if (actual != requested * 1000u) {
          ok = false;
          break;
        }
        applied = requested;
        std::cout << "ENCODER target_kbps=" << applied << std::endl;
      }
      if (air)
        ok = pump(GST_APP_SINK(rtp), link, c);
      else
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      if (auto msg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR)) {
        gst_message_parse_error(msg, &error, nullptr);
        std::cerr << error->message << std::endl;
        g_error_free(error);
        gst_message_unref(msg);
        ok = false;
      }
    }
    c.rejected += link.drops();
  }
  if (ok && !air) {
    gst_app_src_end_of_stream(GST_APP_SRC(rtp));
    auto msg = gst_bus_timed_pop_filtered(
        bus, GST_SECOND,
        static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
    ok = msg && GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS;
    if (msg) gst_message_unref(msg);
  }
  gst_element_set_state(pipe, GST_STATE_NULL);
  auto& ages = c.output_age_us;
  if (!ages.empty()) {
    std::sort(ages.begin(), ages.end());
    std::cout << "OUTPUT_PTS_AGE_US samples=" << ages.size()
              << " p50=" << ages[ages.size() / 2]
              << " p99=" << ages[ages.size() * 99 / 100] << std::endl;
  }
  if (mpp) gst_object_unref(mpp);
  gst_object_unref(bus);
  gst_object_unref(rtp);
  gst_object_unref(pipe);
  std::cout << (pattern ? "TEST_PATTERN " : "CAMERA ") << argv[2]
            << " packets=" << c.packets << " bytes=" << c.bytes
            << " markers=" << c.markers << " decoded=" << c.decoded
            << " rejected=" << c.rejected << std::endl;
  return ok && c.markers && (air || c.decoded) && !c.rejected ? 0 : 1;
}
