// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "mav_include.h"

inline uint8_t openhd_finish_parse(uint8_t result, uint8_t byte,
                                    mavlink_message_t* message,
                                    mavlink_status_t* parser,
                                    mavlink_message_t* buffer,
                                    uint8_t* framing_result) {
  if (framing_result) *framing_result = result;
  if (result == MAVLINK_FRAMING_BAD_CRC ||
      result == MAVLINK_FRAMING_BAD_SIGNATURE) {
    parser->parse_error++;
    parser->msg_received = MAVLINK_FRAMING_INCOMPLETE;
    parser->parse_state = MAVLINK_PARSE_STATE_IDLE;
    if (byte == MAVLINK_STX) {
      parser->parse_state = MAVLINK_PARSE_STATE_GOT_STX;
      buffer->len = 0;
      mavlink_start_checksum(buffer);
    }
    return MAVLINK_FRAMING_INCOMPLETE;
  }
  return result;
}

// Instance-owned parser state avoids the finite, monotonically allocated
// MAVLink channel array, including after repeated UART reconfiguration.
inline uint8_t openhd_parse_buffer(mavlink_message_t* buffer,
                                   mavlink_status_t* parser, uint8_t byte,
                                   mavlink_message_t* message,
                                   mavlink_status_t* status,
                                   uint8_t* framing_result = nullptr) {
  const auto result = mavlink_frame_char_buffer(buffer, parser, byte, message, status);
  return openhd_finish_parse(result, byte, message, parser, buffer, framing_result);
}

inline uint8_t openhd_parse_char(uint8_t channel, uint8_t byte,
                                 mavlink_message_t* message,
                                 mavlink_status_t* status,
                                 uint8_t* framing_result = nullptr) {
  return openhd_parse_buffer(mavlink_get_channel_buffer(channel),
                            mavlink_get_channel_status(channel), byte,
                            message, status, framing_result);
}
