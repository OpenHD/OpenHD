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

#include "openhd_rtp.h"

#include <utility>

#include "nalu/CodecConfigFinder.hpp"
#include "nalu/fragment_helper.h"
#include "nalu/nalu_helper.h"
#include "openhd_util_time.h"
#include "rtp-profile.h"
#include "rtp_eof_helper.h"

static void rtp_free(void* /*param*/, void* /*packet*/) {}

static int rtp_encode_packet(void* param, const void* packet, int bytes,
                             uint32_t timestamp, int flags) {
  auto self = (openhd::RTPHelper*)param;
  // openhd::log::get_default()->debug(" rtp_encode_packet {} {}
  // {}",bytes,timestamp,flags);
  self->on_new_rtp_fragment((const uint8_t*)packet, bytes, timestamp, flags);
  // TODO
  return 0;
}

openhd::RTPHelper::RTPHelper(bool is_h265) : m_is_h265(is_h265) {
  m_console = openhd::log::create_or_get("RTPHelp");

  m_packet_buffer[3] = 1;
  m_handler.alloc = [](void* param, int bytes) -> void* {
    auto* self = static_cast<RTPHelper*>(param);
    assert(bytes >= 0 && static_cast<size_t>(bytes) <= self->m_packet_buffer.size() - 4);
    return self->m_packet_buffer.data() + 4;
  };
  m_handler.free = rtp_free;
  m_handler.packet = rtp_encode_packet;

  int payload = 96;  // WEIRD RTP_PAYLOAD_H264
  const char* encoding = "H264";
  if (m_is_h265) {
    encoding = "H265";
  }
  uint16_t seq = 0;
  uint32_t ssrc = 0;

  encoder =
      rtp_payload_encode_create(payload, encoding, seq, ssrc, &m_handler, this);
  assert(encoder);
}

openhd::RTPHelper::~RTPHelper() { rtp_payload_encode_destroy(encoder); }

void openhd::RTPHelper::feed_multiple_nalu(const uint8_t* data, int data_len,
                                          bool include_recovery_point) {
  collect_nalus(data, data_len, include_recovery_point);
  if (!m_access_unit_data.empty()) {
    // All slices and repeated configuration belong to one picture: one RTP
    // timestamp and one final marker, even across batches.
    feed_nalu(m_access_unit_data.data(), static_cast<int>(m_access_unit_data.size()));
  }
}

void openhd::RTPHelper::collect_nalus(const uint8_t* data, int data_len,
                                     bool include_recovery_point) {
  m_access_unit_data.clear();
  m_collect_access_unit = true;
  int offset = 0;
  while (offset < data_len) {
    int nalu_len = find_next_nal(&data[offset], data_len - offset);
    on_new_split_nalu(&data[offset], nalu_len, include_recovery_point);
    offset += nalu_len;
  }
  m_collect_access_unit = false;
}

bool openhd::RTPHelper::feed_access_unit_part(const uint8_t* data, int data_len,
                                            uint32_t timestamp, bool end_of_image,
                                            bool include_recovery_point) {
  if (data_len < 0 || (data_len > 0 && !data) ||
      (data_len == 0 && (!end_of_image || !m_partial_access_unit_output)) ||
      (m_partial_access_unit_timestamp &&
       *m_partial_access_unit_timestamp != timestamp)) {
    return false;
  }
  m_partial_access_unit_timestamp = timestamp;
  collect_nalus(data, data_len, include_recovery_point);
  int result = 0;
  if (!m_access_unit_data.empty()) {
    result = rtp_payload_encode_input(encoder, m_access_unit_data.data(),
                                      static_cast<int>(m_access_unit_data.size()), timestamp);
  }
  if (!result && end_of_image && m_frame_fragments.empty() &&
      m_partial_access_unit_output) {
    // The encoder can report EOI with zero bytes. A filler NAL carries the
    // marker without holding back the last packet of an earlier slice.
    constexpr uint8_t avc_filler[]{0, 0, 0, 1, 0x0c, 0x80};
    constexpr uint8_t hevc_filler[]{0, 0, 0, 1, 0x4c, 0x01, 0x80};
    result = rtp_payload_encode_input(encoder, m_is_h265 ? hevc_filler : avc_filler,
                                      m_is_h265 ? sizeof(hevc_filler) : sizeof(avc_filler),
                                      timestamp);
  }
  const bool emitted = !m_frame_fragments.empty();
  if (!result && emitted) {
    for (const auto& fragment : m_frame_fragments) (*fragment)[1] &= 0x7f;
    if (end_of_image) (*m_frame_fragments.back())[1] |= 0x80;
    if (m_out_cb) m_out_cb(m_frame_fragments);
    m_partial_access_unit_output = true;
  }
  m_frame_fragments.clear();
  if (end_of_image || result) {
    m_partial_access_unit_timestamp.reset();
    m_partial_access_unit_output = false;
  }
  return !result && (!end_of_image || emitted);
}

void openhd::RTPHelper::abort_access_unit() {
  m_partial_access_unit_timestamp.reset();
  m_partial_access_unit_output = false;
  m_codec_config_sent = false;
}

void openhd::RTPHelper::feed_nalu(const uint8_t* data, int data_len) {
  if (m_collect_access_unit) {
    m_access_unit_data.insert(m_access_unit_data.end(), data, data + data_len);
    return;
  }
  // m_console->debug("feed_nalu {}", data_len);
  const auto microseconds = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  const uint32_t timestamp = static_cast<uint32_t>(
      static_cast<uint64_t>(microseconds) * 9 / 100);  // H.264/H.265: 90 kHz.
  rtp_payload_encode_input(encoder, data, data_len, timestamp);
  if (m_out_cb && !m_frame_fragments.empty()) {
    m_out_cb(std::move(m_frame_fragments));
  }
  m_frame_fragments.clear();
  m_batches_sent = 0;
}

void openhd::RTPHelper::on_new_rtp_fragment(const uint8_t* data, int data_len,
                                            uint32_t timestamp, int last) {
  // Look ahead one packet so a 32-packet picture remains a single callback.
  // Limit each picture to MultiLink's four queued batches, including the tail.
  if (m_early_batches && !m_partial_access_unit_timestamp && m_out_cb &&
      m_frame_fragments.size() == 32 && m_batches_sent < 3) {
    ++m_batches_sent;
    m_out_cb(std::move(m_frame_fragments));
    m_frame_fragments.clear();
  }
  auto shared = std::make_shared<std::vector<uint8_t>>(data, data + data_len);
  m_frame_fragments.emplace_back(std::move(shared));
}

void openhd::RTPHelper::set_out_cb(openhd::RTPHelper::OUT_CB cb) {
  m_out_cb = std::move(cb);
}

void openhd::RTPHelper::on_new_split_nalu(const uint8_t* data, int data_len,
                                         bool include_recovery_point) {
  NALU nalu(data, data_len, m_is_h265);
  // m_console->debug("Got new NAL {}
  // {}",data_len,nalu.get_nal_unit_type_as_string()); if(nalu.is_sei())return;
  if (m_config_finder.all_config_available(m_is_h265)) {
    if (nalu.is_config()) {
      if (m_config_finder.check_is_still_same_config_data(nalu)) {
        // we can discard this NAL
      } else {
        m_config_finder.reset();
        m_codec_config_sent = false;
        m_config_finder.save_if_config(nalu);
      }
    } else {
      if (nalu.is_aud()) return;
      if (nalu.is_sei()) {
        // MPP puts the recovery point first in its own SEI NAL. Keep it with
        // the first refresh picture so the decoder knows when recovery ends.
        const int header_size = m_is_h265 ? 2 : 1;
        if (!include_recovery_point ||
            nalu.getDataSizeWithoutPrefix() <= header_size ||
            nalu.getDataWithoutPrefix()[header_size] != 6)
          return;
        m_codec_config_sent = false;  // Give a joining decoder the parameter sets.
      }
      on_new_nalu_frame(data, data_len);
    }
  } else {
    m_config_finder.save_if_config(nalu);
  }
}

void openhd::RTPHelper::on_new_nalu_frame(const uint8_t* data, int data_len) {
  // Wait until we have codec config
  if (!m_config_finder.all_config_available(m_is_h265)) {
    return;
  }
  const auto elapsed_last_config =
      std::chrono::steady_clock::now() - m_last_codec_config_send_ts;
  if (!m_codec_config_sent || elapsed_last_config >= std::chrono::seconds(1)) {
    m_codec_config_sent = true;
    m_last_codec_config_send_ts = std::chrono::steady_clock::now();
    auto config = m_config_finder.get_config_data(m_is_h265);
    feed_nalu(config->data(), config->size());
  }
  feed_nalu(data, data_len);
}

openhd::RTPFragmentBuffer::RTPFragmentBuffer() {
  m_console = openhd::log::create_or_get("RTPFragmentBuffer");
}

void openhd::RTPFragmentBuffer::buffer_and_forward(
    std::shared_ptr<std::vector<uint8_t>> fragment, uint64_t dts) {
  m_frame_fragments.push_back(fragment);
  openhd::rtp_eof_helper::RTPFragmentInfo info{};
  if (m_is_h265) {
    info = openhd::rtp_eof_helper::h265_more_info(fragment->data(),
                                                  fragment->size());
  } else {
    info = openhd::rtp_eof_helper::h264_more_info(fragment->data(),
                                                  fragment->size());
  }
  if (info.is_fu_start) {
    if (is_idr_frame(info.nal_unit_type, m_is_h265)) {
      m_last_fu_s_idr = true;
    } else {
      m_last_fu_s_idr = false;
    }
  }
  // m_console->debug("Fragment {} start:{} end:{}
  // type:{}",m_frame_fragments.size(),
  //                  OHDUtil::yes_or_no(info.is_fu_start),
  //                  OHDUtil::yes_or_no(info.is_fu_end),
  //                  x_get_nal_unit_type_as_string(info.nal_unit_type,is_h265));
  bool is_last_fragment_of_frame = info.is_frame_end;
  if (m_frame_fragments.size() > 500) {
    // Most likely something wrong with the "find end of frame" workaround
    m_console->debug("No end of frame found after 1000 fragments");
    is_last_fragment_of_frame = true;
  }
  if (is_last_fragment_of_frame) {
    on_new_rtp_fragmented_frame();
    m_frame_fragments.resize(0);
    m_last_fu_s_idr = false;
  }
}

void openhd::RTPFragmentBuffer::on_new_rtp_fragmented_frame() {
  const bool is_intra_frame = m_last_fu_s_idr;
  auto frame = openhd::FragmentedVideoFrame{m_frame_fragments,
                                            std::chrono::steady_clock::now(),
                                            m_enable_ultra_secure_encryption,
                                            nullptr,
                                            m_uses_intra_refresh,
                                            is_intra_frame};
  // m_console->debug("{}",frame.to_string());
}
