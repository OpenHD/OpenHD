// Shielded hardware test. No files, display, UDP relay or jitter buffer.
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include "wave_link.h"
#include "wave_rx_stats.h"

namespace {
using Clock = std::chrono::steady_clock;
struct Counters {
  // Each instant has one writer. Read after both worker threads stop.
  Clock::time_point link_start{}, first_rtp{}, first_input{}, first_output{};
  std::atomic<unsigned> packets{0}, markers{0}, decoded{0}, rejected{0};
  std::atomic<unsigned> decoder_inputs{0}, discontinuities{0};
  uint16_t expected = 0;
  uint32_t timestamp = 0;
  unsigned missing = 0, backwards = 0, pictures = 0, damaged = 0;
  bool gap = false;
  std::atomic<uint64_t> bytes{0};
  std::vector<uint64_t> output_age_us, assembly_us, decode_us;
  std::vector<uint64_t> sync_us, delta_us;
  struct Arrival {
    GstClockTime pts = GST_CLOCK_TIME_NONE;
    Clock::time_point at;
    bool delta = false;
  };
  std::array<Arrival, 32> arrivals{};
  std::mutex lock;
  size_t next = 0;
  void count(const uint8_t* p, size_t n) {
    const uint16_t seq = (p[2] << 8) | p[3];
    uint32_t ts;
    std::memcpy(&ts, p + 4, sizeof ts);
    if (!packets || ts != timestamp) {
      timestamp = ts;
      ++pictures;
      gap = false;
    }
    if (packets && seq != expected) {
      const uint16_t distance = seq - expected;
      if (distance < 32768)
        missing += distance;
      else
        ++backwards;
      if (!gap) ++damaged;
      gap = true;
    }
    expected = seq + 1;
    ++packets;
    bytes += n;
    if (p[1] & 0x80) ++markers;
  }
};
GstPadProbeReturn decoder_input(GstPad*, GstPadProbeInfo* info, gpointer data) {
  auto& stats = *static_cast<Counters*>(data);
  if (++stats.decoder_inputs == 1) stats.first_input = Clock::now();
  if (GST_BUFFER_FLAG_IS_SET(GST_PAD_PROBE_INFO_BUFFER(info),
                             GST_BUFFER_FLAG_DISCONT))
    ++stats.discontinuities;
  const auto pts = GST_BUFFER_PTS(GST_PAD_PROBE_INFO_BUFFER(info));
  if (GST_CLOCK_TIME_IS_VALID(pts)) {
    std::lock_guard<std::mutex> guard(stats.lock);
    stats.arrivals[stats.next++ % stats.arrivals.size()] = {
        pts, Clock::now(),
        GST_BUFFER_FLAG_IS_SET(GST_PAD_PROBE_INFO_BUFFER(info),
                               GST_BUFFER_FLAG_DELTA_UNIT) != 0};
  }
  return GST_PAD_PROBE_OK;
}

void decoded(GstElement* sink, GstBuffer* buffer, GstPad*, gpointer data) {
  auto& stats = *static_cast<Counters*>(data);
  const auto end = Clock::now();
  if (++stats.decoded == 1) stats.first_output = end;
  const auto pts = GST_BUFFER_PTS(buffer);
  auto clock = gst_element_get_clock(sink);
  if (!clock) return;
  auto now = gst_clock_get_time(clock);
  gst_object_unref(clock);
  auto base = gst_element_get_base_time(sink);
  if (GST_CLOCK_TIME_IS_VALID(pts) && now >= base && now - base >= pts) {
    const auto age = (now - base - pts) / GST_USECOND;
    stats.output_age_us.push_back(age);
    std::lock_guard<std::mutex> guard(stats.lock);
    for (auto& entry : stats.arrivals) {
      if (entry.pts != pts) continue;
      entry.pts = GST_CLOCK_TIME_NONE;
      const auto us =
          std::chrono::duration_cast<std::chrono::microseconds>(end - entry.at)
              .count();
      if (us >= 0 && static_cast<uint64_t>(us) <= age) {
        stats.decode_us.push_back(us);
        (entry.delta ? stats.delta_us : stats.sync_us).push_back(us);
        stats.assembly_us.push_back(age - us);
      }
      break;
    }
  }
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
      // This fixture uses rtph264pay without CSRCs, extensions or aggregation.
      // Carry the IDR mark through every FU-A fragment.
      if (m.size > 12 && m.data[0] == 0x80) {
        const auto nal = m.data[12] & 31;
        frame.is_idr_frame =
            nal == 5 || (nal == 28 && m.size > 13 && (m.data[13] & 31) == 5);
      }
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
  const bool mpp_decode = argc == 6 && std::string(argv[5]) == "--mpp-decode";
  const bool av_decode = argc == 6 && std::string(argv[5]) == "--av-decode";
  if (argc != 5 && !pattern && !smart && !mpp_decode && !av_decode) return 2;
  const bool air = std::string(argv[2]) == "air";
  const auto kbps = std::stoul(argv[3]), seconds = std::stoul(argv[4]);
  if ((!air && std::string(argv[2]) != "ground") || !kbps || kbps > 30000 ||
      !seconds || seconds > 120)
    return 2;
  if (((mpp_decode || av_decode) && air) || (pattern && !air) ||
      (smart && (!air || kbps < 1000)))
    return 2;
  const auto initial = smart ? std::min(kbps, 13000ul) : kbps;
  const auto* test_gop = std::getenv("WAVE_TEST_GOP");
  const std::string gop = test_gop ? test_gop : "30";
  if (gop != "5" && gop != "30") return 2;
  const auto init = Clock::now();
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
                "header-mode=1 gop=" +
                    gop + " bps=" + std::to_string(initial * 1000);
  const std::string decoder_name =
      av_decode ? "avdec_h264 max-threads=1"
                : (mpp_decode ? "mppvideodec" : "v4l2h264dec");
  std::string pipeline =
      air ? encoder +
                " ! h264parse ! rtph264pay pt=96 mtu=1300 ! appsink name=rtp "
                "max-buffers=4 sync=false"
          : "appsrc name=rtp is-live=true do-timestamp=true format=time "
            "max-bytes=83200 "
            "caps=application/"
            "x-rtp,media=video,encoding-name=H264,clock-rate=90000,payload=96 "
            "! rtph264depay ! video/x-h264,alignment=au ! h264parse ! "
            "video/x-h264,stream-format=byte-stream,alignment=au "
            "! " +
                decoder_name +
                " name=decoder ! fakesink name=output "
                "signal-handoffs=true "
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
    // A ground link can wait for the sender during construction.
    // Signal that GStreamer discovery is complete before starting Air.
    std::cout << "PIPE_READY init_us="
              << std::chrono::duration_cast<std::chrono::microseconds>(
                     Clock::now() - init)
                     .count()
              << std::endl;
    c.link_start = Clock::now();
    WaveLink link(argv[1], air);
    if (smart)
      link.start_smartlink(1000, kbps, [&](uint32_t rate) { target = rate; });
    if (!air) {
      auto decoder = gst_bin_get_by_name(GST_BIN(pipe), "decoder");
      auto pad = gst_element_get_static_pad(decoder, "sink");
      gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, decoder_input, &c,
                        nullptr);
      gst_object_unref(pad);
      gst_object_unref(decoder);
      auto output = gst_bin_get_by_name(GST_BIN(pipe), "output");
      g_signal_connect(output, "handoff", G_CALLBACK(decoded), &c);
      gst_object_unref(output);
      link.register_on_receive_video_data_cb([&](int i, auto data, int n) {
        if (i) return;
        auto src = GST_APP_SRC(rtp);
        if (n < 12 || n > (mpp_decode ? 1496 : 1300) ||
            gst_app_src_get_current_level_bytes(src) + n >
                gst_app_src_get_max_bytes(src)) {
          ++c.rejected;
          return;
        }
        if (!c.packets) c.first_rtp = Clock::now();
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
    if (!air) {
      openhd::wave_rx::Snapshot snapshot{};
      if (openhd::wave_rx::read(snapshot) &&
          !std::memcmp(snapshot.data(), "WVR1", 4)) {
        uint32_t recovered;
        std::memcpy(&recovered, snapshot.data() + 12, 4);
        std::cout << "FEC recovered=" << recovered << std::endl;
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
  if (!air && c.packets && c.decoder_inputs && c.decoded) {
    auto elapsed = [&](Clock::time_point at) {
      return std::chrono::duration_cast<std::chrono::microseconds>(at -
                                                                   c.link_start)
          .count();
    };
    std::cout << "FIRST_PICTURE_US rtp=" << elapsed(c.first_rtp)
              << " input=" << elapsed(c.first_input)
              << " output=" << elapsed(c.first_output) << " rtp_to_output="
              << elapsed(c.first_output) - elapsed(c.first_rtp) << std::endl;
  }
  if (!air)
    std::cout << "STAGES pictures=" << c.pictures
              << " missing_rtp=" << c.missing << " backwards=" << c.backwards
              << " gap_timestamps=" << c.damaged
              << " decoder_in=" << c.decoder_inputs
              << " discontinuities=" << c.discontinuities
              << " decoder_out=" << c.decoded << std::endl;
  auto report = [](const char* name, std::vector<uint64_t>& ages) {
    if (ages.empty()) return;
    std::sort(ages.begin(), ages.end());
    std::cout << name << " samples=" << ages.size()
              << " p50=" << ages[ages.size() / 2]
              << " p99=" << ages[ages.size() * 99 / 100] << std::endl;
  };
  report("OUTPUT_PTS_AGE_US", c.output_age_us);
  report("PRE_DECODE_PTS_AGE_US", c.assembly_us);
  report("DECODER_TO_SINK_US", c.decode_us);
  report("DECODER_SYNC_US", c.sync_us);
  report("DECODER_DELTA_US", c.delta_us);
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
