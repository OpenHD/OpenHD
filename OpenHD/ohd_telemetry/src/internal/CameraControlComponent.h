#pragma once
#include "routing/MavlinkComponent.hpp"

// Incoming commands only. Camera parameter providers publish their own
// heartbeats.
class CameraControlComponent final : public MavlinkComponent {
 public:
  CameraControlComponent()
      : MavlinkComponent(OHD_SYS_ID_AIR, MAV_COMP_ID_CAMERA) {}
  std::vector<MavlinkMessage> process_mavlink_messages(
      const std::vector<MavlinkMessage>& messages) override;
  std::vector<MavlinkMessage> generate_mavlink_messages() override {
    return {};
  }
};
