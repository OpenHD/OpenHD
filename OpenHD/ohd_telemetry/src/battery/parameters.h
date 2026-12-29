#pragma once
#include "openhd_platform.h"
#include "openhd_settings_imp.h"
#include "settings.h"

namespace openhd::battery {
inline unsigned board_bus() {
  switch (OHDPlatform::instance().platform_type) {
    case X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_ZERO3W:
      return 3;
    case X_PLATFORM_TYPE_ROCKCHIP_RK3566_RADXA_CM3:
      return 2;
    case X_PLATFORM_TYPE_ROCKCHIP_RK3588_RADXA_ROCK5_B:
      return 7;
    case X_PLATFORM_TYPE_ROCKCHIP_RK3588_RADXA_ROCK5_A:
      return 8;
    default:
      return 1;
  }
}

template <class Holder, class Apply>
void register_parameters(std::vector<Setting>& out, Holder& holder, Apply apply,
                         unsigned bus = board_bus()) {
  const auto& slots = holder.get_settings().batteries;
  apply(resolve(slots, bus).value_or(Inputs{}));
  for (unsigned id = 0; id < slots.size(); ++id) {
    auto add = [&](const char* name, int Slot::* field) {
      auto set = [&holder, id, field, apply, bus](std::string, int value) {
        auto updated = holder.get_settings().batteries;
        updated[id].*field = value;
        auto inputs = resolve(updated, bus);
        if (!inputs) return false;
        holder.unsafe_get_settings().batteries = updated;
        holder.persist(false);
        apply(*inputs);
        return true;
      };
      out.push_back(Setting{"BAT" + std::to_string(id) + "_" + name,
                            IntSetting{slots[id].*field, set}});
    };
    add("TYPE", &Slot::model);
    add("BUS", &Slot::bus);
    add("ADDR", &Slot::address);
    add("CH", &Slot::channel);
    add("SHUNT", &Slot::shunt_uohm);
  }
}
}  // namespace openhd::battery
