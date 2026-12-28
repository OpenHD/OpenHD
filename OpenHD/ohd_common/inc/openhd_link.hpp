/******************************************************************************
 * OpenHD
 *
 * Licensed under the GNU General Public License (GPL) Version 3.
 *
 * This software is provided "as-is," without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability,
 * fitness for a particular purpose, and non-infringement. For details, see the
 * full license in the LICENSE file provided with this source code.
 *
 * Non-Military Use Only:
 * This software and its associated components are explicitly intended for
 * civilian and non-military purposes. Use in any military or defense
 * applications is strictly prohibited unless explicitly and individually
 * licensed otherwise by the OpenHD Team.
 *
 * Contributors:
 * A full list of contributors can be found at the OpenHD GitHub repository:
 * https://github.com/OpenHD
 *
 * © OpenHD, All Rights Reserved.
 ******************************************************************************/

#ifndef OPENHD_OPENHD_OHD_COMMON_OHD_LINK_HPP_
#define OPENHD_OPENHD_OHD_COMMON_OHD_LINK_HPP_

#include <cstdint>
#include <mutex>
#include <utility>

#include "openhd_profile.h"
#include "openhd_spdlog.h"
#include "openhd_spdlog_include.h"
#include "openhd_video_frame.h"

/**
 * OHDLink refers to "the link" that transmits data from the air unit to the
 * ground unit and vice versa. Since we do not have a dependency between
 * ohd_interface and other modules, we loosely define a interface here (for
 * sending data and registering a callback for receiving data) It hides away the
 * underlying implementation (e.g. wifibroadcast, UDP over Ethernet/LTE, or a
 * fan-out facade combining several transports). What an OpenHD link MUST
 * support to integrate is well defined:
 * 1) Send telemetry data from air to ground and vice versa
 *  => 1 bidirectional (aka air to ground and ground to air) but (recommended)
 * lossy (since mavlink deals with packet loss / retransmissions /) link 2) Send
 * video data from air to ground, recommended 2 instances (primary and secondary
 * video), at least 1 required
 *  => 2x unidirectional (recommended lossy, but FEC protected) links for
 * primary and secondary video from air to ground
 *
 * Video and telemetry producers use one stable OHDLink handle. That handle may
 * route every packet to multiple independent physical transports.
 */
class OHDLink {
 public:
  typedef std::function<void(std::shared_ptr<std::vector<uint8_t>> data)>
      ON_TELE_DATA_CB;
  virtual ~OHDLink() = default;

  // Usage accounting only includes payloads accepted by this transport.
  virtual bool records_own_usage() const { return false; }
  virtual bool usage_tx_available() { return true; }
  virtual bool usage_supports_video(int) { return true; }
  virtual bool usage_supports_audio() { return true; }

 public:
  // --- Telemetry air and ground both receive and send --------
  // Telemetry TX special - retransmission(s) - duplicate specific mavlink
  // messages that are going from gnd to air (or vice versa) to increase
  // reliability.
  enum class TelemetryPacketType : uint8_t {
    Telemetry = 0,
    RC = 1,
  };
  struct TelemetryTxPacket {
    std::shared_ptr<std::vector<uint8_t>> data;
    int n_injections = 1;
    TelemetryPacketType packet_type = TelemetryPacketType::Telemetry;
  };
  /**
   * valid on both air and ground instance
   * send telemetry data to the ground if air unit and vice versa.
   */
  virtual void transmit_telemetry_data(TelemetryTxPacket packet) = 0;

  /**
   * valid on both air and ground instance
   * called every time telemetry data is received - used by ohd_telemetry to
   * react to incoming packets
   * @param data the received message
   */
  void on_receive_telemetry_data(std::shared_ptr<std::vector<uint8_t>> data) {
    std::lock_guard<std::recursive_mutex> lock(m_tele_mutex);
    auto tmp = m_tele_data_cb;
    if (tmp) {
      auto& cb = *tmp;
      cb(std::move(data));
    }
  }
  void register_on_receive_telemetry_data_cb(const ON_TELE_DATA_CB& cb) {
    std::lock_guard<std::recursive_mutex> lock(m_tele_mutex);
    if (cb == nullptr) {
      m_tele_data_cb = nullptr;
      return;
    }
    m_tele_data_cb = std::make_shared<ON_TELE_DATA_CB>(cb);
  }

 public:
  typedef std::function<void(int stream_index, const uint8_t* data,
                             int data_len)>
      ON_VIDEO_DATA_CB;
  // -------- video, air sends, ground receives ---------
  virtual bool take_keyframe_request(int) { return false; }
  virtual uint64_t video_crypto_generation() const { return 0; }

  /**
   * Video, unidirectional
   * only valid on air (transmit)
   * @param stream_index 0 -> primary video stream, 1 -> secondary video stream
   * @param fragmented_video_frame the "frame" to transmit
   */
  virtual void transmit_video_data(
      int stream_index,
      const openhd::FragmentedVideoFrame& fragmented_video_frame) = 0;

  // Called by the wifibroadcast receiver on the ground unit only
  void on_receive_video_data(int stream_index, const uint8_t* data,
                             int data_len) {
    std::lock_guard<std::recursive_mutex> lock(m_video_mutex);
    auto tmp = m_video_data_cb;
    if (tmp) {
      auto& cb = *tmp;
      cb(stream_index, data, data_len);
    }
  }
  void register_on_receive_video_data_cb(const ON_VIDEO_DATA_CB& cb) {
    std::lock_guard<std::recursive_mutex> lock(m_video_mutex);
    if (cb == nullptr) {
      m_video_data_cb = nullptr;
      return;
    }
    m_video_data_cb = std::make_shared<ON_VIDEO_DATA_CB>(cb);
  }

 private:
  // Unregister waits for in-flight calls into the endpoint being destroyed.
  // Keep the high-rate video path independent of telemetry processing.
  std::recursive_mutex m_tele_mutex, m_video_mutex, m_audio_mutex;
  std::shared_ptr<ON_TELE_DATA_CB> m_tele_data_cb;
  std::shared_ptr<ON_VIDEO_DATA_CB> m_video_data_cb;

 public:
  typedef std::function<void(const uint8_t* data, int data_len)>
      ON_AUDIO_DATA_RX_CB;
 private:
  ON_AUDIO_DATA_RX_CB m_audio_data_rx_cb = nullptr;

 public:
  void register_on_receive_audio_data_cb(ON_AUDIO_DATA_RX_CB cb) {
    std::lock_guard<std::recursive_mutex> lock(m_audio_mutex);
    m_audio_data_rx_cb = std::move(cb);
  }
  virtual void transmit_audio_data(const openhd::AudioPacket& audio_packet) = 0;
  void on_receive_audio_data(const uint8_t* data, int data_len) {
    std::lock_guard<std::recursive_mutex> lock(m_audio_mutex);
    auto cb = m_audio_data_rx_cb;
    if (cb) {
      cb(data, data_len);
    }
  }
};

class DummyDebugLink : public OHDLink {
 public:
  openhd::ON_ENCODE_FRAME_CB m_opt_frame_cb = nullptr;
  explicit DummyDebugLink() {
    m_console_tele = openhd::log::create_or_get("tele");
    m_console_video = openhd::log::create_or_get("video");
    m_console_audio = openhd::log::create_or_get("audio");
  }
  void transmit_telemetry_data(TelemetryTxPacket packet) override {
    m_console_tele->debug("Got {} telemetry fragments", packet.data->size());
  }
  // Called by the camera stream on the air unit only
  // transmit video data via wifibradcast
  void transmit_video_data(
      int stream_index,
      const openhd::FragmentedVideoFrame& fragmented_video_frame) override {
    int64_t total_bytes = 0;
    for (const auto& fragment : fragmented_video_frame.rtp_fragments) {
      total_bytes += fragment->size();
    }
    m_console_video->debug("Got Frame. Fragments:{} total: {}Bytes",
                           fragmented_video_frame.rtp_fragments.size(),
                           total_bytes);
    if (m_opt_frame_cb) {
      m_opt_frame_cb(stream_index, fragmented_video_frame);
    }
  }
  void transmit_audio_data(const openhd::AudioPacket& audio_packet) override {
    m_console_audio->debug("Got audio data {}", audio_packet.data->size());
  }

 private:
  std::shared_ptr<spdlog::logger> m_console_video;
  std::shared_ptr<spdlog::logger> m_console_tele;
  std::shared_ptr<spdlog::logger> m_console_audio;
};

#endif  // OPENHD_OPENHD_OHD_COMMON_OHD_LINK_HPP_
