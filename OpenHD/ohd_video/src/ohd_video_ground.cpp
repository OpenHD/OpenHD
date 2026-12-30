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

#include "ohd_video_ground.h"
#ifdef OPENHD_GST_VIDEO_OUTPUT
#include "gst_video_output.h"
#endif

#include <utility>

#include "openhd_config.h"
#include "openhd_sock.h"
#include "openhd_util.h"
#include "openhd_action_handler.h"
#include "openhd_link_usage.hpp"

OHDVideoGround::OHDVideoGround(std::shared_ptr<OHDLink> link_handle)
    : m_link_handle(std::move(link_handle)) {
  m_console = openhd::log::create_or_get("v_gnd");
  if (const auto settings = openhd::request_sysutil_settings();
      settings && settings->lte_configured) {
    m_native_fleet_address = settings->lte_fleetcontrol_address;
    if (settings->lte_active && !m_native_fleet_address.empty()) {
      openhd::link_usage::Registry::instance().add_link("LTE");
      m_fleet_output[0] = std::make_unique<openhd::FleetVideoLease>(m_native_fleet_address, settings->lte_video_port, true);
      m_fleet_output[1] = std::make_unique<openhd::FleetVideoLease>(m_native_fleet_address, settings->lte_video2_port, true);
    }

  }
  m_primary_video_forwarder = std::make_unique<openhd::UDPMultiForwarder>();
  m_secondary_video_forwarder = std::make_unique<openhd::UDPMultiForwarder>();
  m_audio_forwarder = std::make_unique<openhd::UDPMultiForwarder>();
  // These are the primary local outputs used by QOpenHD.
  m_primary_video_forwarder->addForwarder("127.0.0.1", 5600);
  m_secondary_video_forwarder->addForwarder("127.0.0.1", 5601);
  m_audio_forwarder->addForwarder("127.0.0.1", 5610);
  const bool webrtc = openhd::load_config().NW_FORWARD_TO_LOCALHOST_58XX;
  if (webrtc) {
    m_primary_video_forwarder->addForwarder("127.0.0.1", 5800);
    m_secondary_video_forwarder->addForwarder("127.0.0.1", 5801);
  }
  openhd::ExternalDeviceManager::instance().media().bind(
      [this, webrtc](const std::string& ip, int port, bool active) {
        // Fleet and configured WebRTC destinations have their own lifetime.
        if (ip == m_native_fleet_address || (webrtc && port >= 5800)) return;
        auto& output = port == 5610 ? m_audio_forwarder
                       : port == 5601 || port == 5801
                           ? m_secondary_video_forwarder
                           : m_primary_video_forwarder;
        if (active) output->addForwarder(ip, port);
        else output->removeForwarder(ip, port);
      });
  if (m_link_handle) {
    m_link_handle->register_on_receive_video_data_cb(
        [this](int stream_index, const uint8_t* data, int data_len) {
          on_video_data(stream_index, data, data_len);
        });
    m_link_handle->register_on_receive_audio_data_cb([this](const uint8_t* data,
                                               int data_len) {
      on_audio_data(data, data_len);
    });
  } else {
    m_console->warn("No link handle, no video forwarding");
  }
}

OHDVideoGround::~OHDVideoGround() {
  openhd::ExternalDeviceManager::instance().media().bind(nullptr);
  if (m_link_handle) {
    m_link_handle->register_on_receive_video_data_cb(nullptr);
    m_link_handle->register_on_receive_audio_data_cb(nullptr);
  }
}

void OHDVideoGround::on_video_data(int stream_index, const uint8_t* data,
                                   int data_len) {
  // openhd::log::get_default()->debug("on_video_data {}",stream_index);
  if (stream_index >= 0 && stream_index < 2 && data_len > 0 && m_fleet_output[stream_index]) {
    std::lock_guard<std::mutex> lock(m_fleet_mutex);
    if (m_fleet_output[stream_index]->send_rtp(data, data_len))
      openhd::link_usage::Registry::instance().record("LTE", stream_index == 0 ? openhd::link_usage::Category::Camera1 : openhd::link_usage::Category::Camera2, data_len);
    if (stream_index == 0 && m_fleet_output[0]->allowed()) {
      const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
      if (now - m_fleet_feedback_at >= 1000) {
        const auto metrics = m_fleet_output[0]->metrics();
        const int budget = m_fleet_rate.update(openhd::bandwidth::kMaximumEncoderPoolKbits, 0, metrics.rtt_us, metrics.probe_loss_permille, 0, now);
        openhd::link_usage::Registry::instance().set_capacity("LTE", budget * 1000);
        openhd::LinkActionHandler::instance().report_relay_bitrate_budget(budget);
        m_fleet_feedback_at = now;
      }
    }
  }
  if (stream_index == 0) {
    m_primary_video_forwarder->forwardPacketViaUDP(data, data_len);

  } else if (stream_index == 1) {
    m_secondary_video_forwarder->forwardPacketViaUDP(data, data_len);
  } else {
    openhd::log::get_default()->debug("Invalid stream index {}", stream_index);
  }
}

void OHDVideoGround::on_audio_data(const uint8_t* data, int data_len) {
  m_audio_forwarder->forwardPacketViaUDP(data, data_len);
}
