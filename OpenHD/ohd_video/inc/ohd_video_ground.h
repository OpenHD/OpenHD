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

#ifndef OPENHD_OPENHD_OHD_VIDEO_INC_OHD_VIDEO_GROUND_H_
#define OPENHD_OPENHD_OHD_VIDEO_INC_OHD_VIDEO_GROUND_H_

#include "openhd_external_device.h"
#include "openhd_link.hpp"
#include "openhd_udp.h"
#include "openhd_fleet_video_lease.hpp"
#include "openhd_transport_bitrate.hpp"
#include <array>
#include <mutex>
#ifdef OPENHD_GST_VIDEO_OUTPUT
namespace openhd { class GstVideoOutput; }
#endif

// Forward received media to the primary local outputs and subscribed peers.
class OHDVideoGround {
 public:
  /**
   * Forward primary and secondary video data
   * @param link_handle where we get the data that needs to be forwarded from
   */
  explicit OHDVideoGround(std::shared_ptr<OHDLink> link_handle);
  ~OHDVideoGround();

 private:
  std::shared_ptr<spdlog::logger> m_console;
  std::shared_ptr<OHDLink> m_link_handle;
  std::string m_native_fleet_address;
  std::array<std::unique_ptr<openhd::FleetVideoLease>, 2> m_fleet_output;
  std::mutex m_fleet_mutex;
  openhd::bandwidth::RateController m_fleet_rate;
  int64_t m_fleet_feedback_at = 0;
  std::unique_ptr<openhd::UDPMultiForwarder> m_primary_video_forwarder;
  std::unique_ptr<openhd::UDPMultiForwarder> m_secondary_video_forwarder;
  std::unique_ptr<openhd::UDPMultiForwarder> m_audio_forwarder;
  /**
   * Forward video to all device(s) consuming video.
   * @param stream_index 0 for primary video stream, 1 for secondary, ...
   * @param data and @param data_len: r.n always a full rtp frame fragment
   */
  void on_video_data(int stream_index, const uint8_t* data, int data_len);

  /**
   * Forward audio. We only have up to 1 audio stream
   */
  void on_audio_data(const uint8_t* data, int data_len);
};

#endif  // OPENHD_OPENHD_OHD_VIDEO_INC_OHD_VIDEO_GROUND_H_
