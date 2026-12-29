#pragma once

#include <memory>
#include <vector>

#include "openhd_settings_imp.h"
#include "wave_controls.h"
#include "wave_store.h"

namespace wave {
inline void append_settings(std::vector<openhd::Setting>& out,
                            const std::shared_ptr<Controls>& controls,
                            std::shared_ptr<Store> store = {}) {
  if (!controls) return;
  auto writable = [&](const char* id, Controls::Key key) {
    if (store) controls->set(key, store->read(id));
    auto read = [controls, key] { return int(controls->get(key)); };
    auto write = [controls, key, store, id](std::string, int value) {
      if (!controls->valid(key, value) || (store && !store->save(id, value)))
        return false;
      return controls->set(key, value);
    };
    out.push_back({id, openhd::IntSetting{read(), write, read}});
  };
  writable("WAVE_MCS", Controls::MCS);
  writable("WAVE_FEC", Controls::FEC);
  if (controls->configured()) {
    writable("WAVE_MAX_KBITS", Controls::CAP);
    out.back().metadata = [controls] {
      return nlohmann::json{{"maximum", controls->ceiling()}};
    };
    writable("WAVE_LOSS_BP", Controls::LOSS);
  }
  auto status = [&](const char* id, int (*decode)(unsigned)) {
    auto read = [controls, decode] { return decode(controls->applied.load()); };
    out.push_back({id,
                   openhd::IntSetting{
                       read(), [](std::string, int) { return false; }, read},
                   nullptr, true});
  };
  status("WAVE_SMART", [](unsigned v) { return int(v >> 15); });
  status("WAVE_CUR_MCS", [](unsigned v) { return int(((v & 255) - 1) % 6); });
  status("WAVE_CUR_BW", [](unsigned v) { return (v & 255) > 6 ? 40 : 20; });
  status("WAVE_CUR_FEC", [](unsigned v) { return int((v >> 8) & 3); });
}
}  // namespace wave
