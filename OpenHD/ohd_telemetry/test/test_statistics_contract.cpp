// SPDX-License-Identifier: GPL-3.0-only
#include "internal/OHDLinkStatisticsHelper.h"
#include "wave_rx_stats.h"
#include <cassert>
#include <iostream>

// Common logging links against this application hook. Keep this protocol test
// independent of the production recording directory, like the registry tests.
const char* getVideoPath() { return "/tmp/"; }

int main() {
  using namespace openhd::LinkStatisticsHelper;
  const uint8_t sample[56] = {'W', 'V', 'R', '1', 100, 0, 0, 0, 1};
  auto packet = pack_wave(100, 191, sample, sizeof sample);
  assert(packet.m.msgid == MAVLINK_MSG_ID_DATA96);
  mavlink_data96_t decoded{};
  mavlink_msg_data96_decode(&packet.m, &decoded);
  assert(decoded.type == 0x57 && decoded.len == sizeof sample);
  assert(!memcmp(decoded.data, sample, sizeof sample));
  openhd::wave_rx::Diagnostics radio{'W', 'V', 'D', '1', 149, 10,
                                     0,   0,   255, 15,  3};
  radio[32] = 7;
  assert(openhd::wave_rx::publish_diagnostics(radio));
  radio[7] = 1;
  assert(!openhd::wave_rx::publish_diagnostics(radio));
  openhd::wave_rx::Report out{};
  assert(openhd::wave_rx::take(out) == 44);
  assert(!openhd::wave_rx::take(out));
  radio[7] = 0;
  assert(openhd::wave_rx::publish_diagnostics(radio));
  openhd::wave_rx::publish_local(5, 256, 7);
  assert(openhd::wave_rx::take(out) == 56);
  assert(out[3] == '2' && out[44] == 5 && out[49] == 1 && out[52] == 7);
  packet = pack_wave(101, 191, out.data(), out.size());
  mavlink_msg_data96_decode(&packet.m, &decoded);
  assert(decoded.type == 0x57 && decoded.len == out.size());
  assert(!memcmp(decoded.data, out.data(), out.size()));
  const uint8_t tx[12] = {'W', 'V', 'T', '1', 12, 2, 1};
  packet = pack_wave(101, 191, tx, sizeof tx);
  mavlink_msg_data96_decode(&packet.m, &decoded);
  assert(decoded.type == 0x57 && decoded.len == sizeof tx);
  assert(!memcmp(decoded.data, tx, sizeof tx));
  openhd::LinkActionHandler::ScanChannelsProgress scan{};
  scan.channel_mhz = 5745;
  scan.channel_width_mhz = 40;
  scan.success = true;
  auto scan_packet = generate_msg_scan_channels_progress(100, 191, scan);
  mavlink_msg_data96_decode(&scan_packet.m, &decoded);
  assert(decoded.len == 9 && !memcmp(decoded.data, "WVC1", 4));
  assert(decoded.data[5] + decoded.data[6]*256 == 5745);
  assert(decoded.data[7] == 40 && decoded.data[8] == 1);
  openhd::LinkActionHandler::AnalyzeChannelsResult survey{};
  survey.devourer_survey = true;
  survey.rf_batch_id = 123;
  survey.rf_page_offset = 30;
  survey.rf_total_channels = 47;
  survey.progress = 100;
  survey.channels_mhz[0] = 5745;
  survey.foreign_packets[0] = 0; // undecodable interference still has energy
  survey.survey_metrics[0] = 0xc000 | (85 << 7) | 73;
  const auto survey_msg = openhd::LinkStatisticsHelper::generate_msg_analyze_channels_progress(100, 191, survey);
  mavlink_v2_extension_t ext{};
  mavlink_msg_v2_extension_decode(&survey_msg.m, &ext);
  const auto b = ext.payload;
  assert(ext.message_type == 0x5753 && !memcmp(b, "WVS1", 4));
  assert(b[4] == 100 && b[5] == 2 && b[6] == 123 && b[10] == 30 && b[12] == 47);
  assert(b[14]+256*b[15] == 5745 && b[18]+256*b[19] == survey.survey_metrics[0]);
  survey.devourer_survey = false;
  survey.rf_sampled_busy = true;
  survey.rf_busy_centipercent[0] = 8200;
  auto esp = generate_msg_analyze_channels_progress(100, 191, survey);
  mavlink_msg_v2_extension_decode(&esp.m, &ext);
  assert(b[5] == 1 && b[18]+256*b[19] == 8200);
  std::cout << "Wave receiver, transmitter and channel reports passed\n";
}
