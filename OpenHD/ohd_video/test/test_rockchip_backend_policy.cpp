#include "rockchip_backend_policy.h"

using openhd::video::RockchipBackend;
using openhd::video::resolve_rockchip_backend;
static_assert(resolve_rockchip_backend(ROCKCHIP_IMPL_NATIVE_MPP, true, true) ==
              RockchipBackend::NativeMpp);
static_assert(resolve_rockchip_backend(ROCKCHIP_IMPL_NATIVE_MPP, false, true) ==
              RockchipBackend::Unavailable); // Never silently use a TX-stream tee.
static_assert(resolve_rockchip_backend(ROCKCHIP_IMPL_GSTREAMER, true, true) ==
              RockchipBackend::EmergencyGStreamer);
static_assert(resolve_rockchip_backend(ROCKCHIP_IMPL_GSTREAMER, true, false) ==
              RockchipBackend::Unavailable);
static_assert(resolve_rockchip_backend(ROCKCHIP_IMPL_NATIVE_MPP, true, false) ==
              RockchipBackend::NativeMpp);
static_assert(resolve_rockchip_backend(42, true, true) == RockchipBackend::Unavailable);
using openhd::video::migrate_rockchip_backend;
static_assert(resolve_rockchip_backend(
                  migrate_rockchip_backend(ROCKCHIP_IMPL_GSTREAMER, false),
                  true, true) == RockchipBackend::NativeMpp);
static_assert(resolve_rockchip_backend(
                  migrate_rockchip_backend(ROCKCHIP_IMPL_GSTREAMER, false),
                  false, true) == RockchipBackend::Unavailable);
static_assert(resolve_rockchip_backend(
                  migrate_rockchip_backend(ROCKCHIP_IMPL_GSTREAMER, true),
                  true, true) == RockchipBackend::EmergencyGStreamer);
static_assert(migrate_rockchip_backend(ROCKCHIP_IMPL_NATIVE_MPP, false) ==
              ROCKCHIP_IMPL_NATIVE_MPP);
int main() {
  struct Case {
    int saved_backend;
    bool emergency_opt_in;
    int expected_backend;
  };
  const Case profiles[] = {
      {ROCKCHIP_IMPL_GSTREAMER, false, ROCKCHIP_IMPL_NATIVE_MPP},
      {ROCKCHIP_IMPL_GSTREAMER, true, ROCKCHIP_IMPL_GSTREAMER},
      {ROCKCHIP_IMPL_NATIVE_MPP, false, ROCKCHIP_IMPL_NATIVE_MPP},
  };
  for (const auto& profile : profiles) {
    if (migrate_rockchip_backend(profile.saved_backend,
                                 profile.emergency_opt_in) !=
        profile.expected_backend) {
      return 1;
    }
  }
  return 0;
}
