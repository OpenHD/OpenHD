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

#ifndef OPENHD_OPENHD_RTP_H
#define OPENHD_OPENHD_RTP_H

#include <optional>

#include "nalu/CodecConfigFinder.hpp"
#include "openhd_link.hpp"
#include "openhd_spdlog.h"
#include "rtp-payload-internal.h"

namespace openhd {

/**
 * Due to legacy reasons, we have 2 cases:
 * 1) We use gstreamer for rtp encoding - in this case, we get rtp fragments out
 * via appsink and only need to listen for the FU-E (End bit) fragment(s) to
 * properly forward a fragmented frame 2) We use gstreamer or something else for
 * h264/h265 encoding, but not rtp encoding - in this case, we get
 * TODO: Be specific on the format
 * NALUs and packetize them using lib rtp. The first
 * approach is much more reliable, but the second approach has its own
 * advantages, too.
 */
class RTPHelper {
 public:
  explicit RTPHelper(bool is_h265);
  ~RTPHelper();

  typedef std::function<void(
      std::vector<std::shared_ptr<std::vector<uint8_t>>> frame_fragments)>
      OUT_CB;
  void set_out_cb(RTPHelper::OUT_CB cb);

  // Accepts one or more than one NALUs.
  // Needs to be aligned on NAL !
  void feed_multiple_nalu(const uint8_t* data, int data_len,
                          bool include_recovery_point = false);

  // Dispatch a batch of complete Annex B NALUs before the rest of the picture
  // is ready. Pass the same 90 kHz timestamp for each part, through EOI.
  // A null, empty part is valid only at EOI after earlier NALUs were sent.
  bool feed_access_unit_part(const uint8_t* data, int data_len,
                            uint32_t timestamp, bool end_of_image,
                            bool include_recovery_point = false);
  void abort_access_unit();

  // Enable only for consumers that understand picture boundaries via RTP.
  void enable_early_batches() { m_early_batches = true; }
  bool split_picture() const { return m_batches_sent != 0; }

  // Feeds one complete access unit (one or more Annex B NALUs).
  void feed_nalu(const uint8_t* data, int data_len);

 public:
  // public due to c/c++ mix (callbacks)
  void on_new_rtp_fragment(const uint8_t* nalu, int bytes, uint32_t timestamp,
                           int last);

 private:
  void collect_nalus(const uint8_t* data, int data_len,
                     bool include_recovery_point);
  void on_new_split_nalu(const uint8_t* data, int data_len,
                         bool include_recovery_point);
  void on_new_nalu_frame(const uint8_t* data, int data_len);
  const bool m_is_h265;
  OUT_CB m_out_cb = nullptr;
  rtp_payload_t m_handler{};
  void* encoder;
  std::shared_ptr<spdlog::logger> m_console;
  std::vector<std::shared_ptr<std::vector<uint8_t>>> m_frame_fragments;
  // Packetizer callbacks from different cameras run concurrently.
  std::vector<uint8_t> m_packet_buffer = std::vector<uint8_t>(2 * 1024 * 1024 + 4);
  std::vector<uint8_t> m_access_unit_data;
  bool m_early_batches = false;
  unsigned m_batches_sent = 0;
  bool m_collect_access_unit = false;
  std::optional<uint32_t> m_partial_access_unit_timestamp;
  bool m_partial_access_unit_output = false;
  CodecConfigFinder m_config_finder;
  bool m_codec_config_sent = false;
  std::chrono::steady_clock::time_point m_last_codec_config_send_ts =
      std::chrono::steady_clock::now();
};

class RTPFragmentBuffer {
 public:
  explicit RTPFragmentBuffer();
  void buffer_and_forward(std::shared_ptr<std::vector<uint8_t>> fragment,
                          uint64_t dts);

 public:
  bool m_enable_ultra_secure_encryption = false;
  bool m_is_h265 = false;
  bool m_uses_intra_refresh = false;
  int m_stream_index = 0;

 private:
  void on_new_rtp_fragmented_frame();

 private:
  std::shared_ptr<spdlog::logger> m_console;
  bool m_last_fu_s_idr = false;
  std::vector<std::shared_ptr<std::vector<uint8_t>>> m_frame_fragments;
};

}  // namespace openhd

#endif  // OPENHD_OPENHD_RTP_H
