#include <cassert>

#include "openhd_settings_registry.h"
#include "wave_settings.h"

int main() {
  using namespace wave;
  std::vector<openhd::Setting> settings;
  append_settings(settings, nullptr);
  assert(settings.empty());
  auto controls = std::make_shared<Controls>(Radio{5, 40, 1});
  controls->applied = controls->manual().request();
  append_settings(settings, controls);
  assert(settings.size() == 6);
  auto param = [&](const std::string& id) -> openhd::IntSetting {
    for (const auto& s : settings)
      if (s.id == id) return std::get<openhd::IntSetting>(s.setting);
    throw std::invalid_argument(id);
  };
  auto write = [&](const std::string& id, int value) {
    return param(id).change_callback(id, value);
  };
  assert(!write("WAVE_MCS", 6) && !write("WAVE_FEC", -1));
  assert(write("WAVE_MCS", 3) && write("WAVE_FEC", 2));
  assert(controls->manual().request() == (10 | 512));
  assert(param("WAVE_CUR_MCS").get_callback() == 5);
  assert(!write("WAVE_CUR_MCS", 1));
  assert(!controls->set(Controls::CAP, 20000));
  settings.clear();
  controls->configure(1000, 18000, 100);
  append_settings(settings, controls);
  assert(settings.size() == 8);
  for (const auto& setting : settings) {
    auto meta = openhd::settings::describe(setting);
    assert(meta.at("group") == "Wave");
    if (setting.read_only) assert(!openhd::settings::valid(setting, 1));
    if (setting.id == "WAVE_MAX_KBITS") {
      assert(meta.at("maximum") == 18000);
      assert(openhd::settings::valid(setting, 18000));
      assert(!openhd::settings::valid(setting, 18001));
    }
  }
  assert(!write("WAVE_MAX_KBITS", 18001));
  assert(!write("WAVE_MAX_KBITS", 999));
  assert(write("WAVE_MAX_KBITS", 10000));
  assert(!write("WAVE_LOSS_BP", 1001));
  assert(write("WAVE_LOSS_BP", 0));
  assert(param("WAVE_LOSS_BP").get_callback() == 0);
  controls->applied = Radio{1, 20, 2}.request() | 0x8000;
  assert(param("WAVE_SMART").get_callback() == 1);
  assert(param("WAVE_CUR_MCS").get_callback() == 1);
  assert(param("WAVE_CUR_BW").get_callback() == 20);
  assert(param("WAVE_CUR_FEC").get_callback() == 2);
  assert(param("WAVE_MCS").get_callback() == 3);
  assert(param("WAVE_MAX_KBITS").get_callback() == 10000);
  controls->applied = controls->manual().request();
  assert(param("WAVE_SMART").get_callback() == 0);
  assert(param("WAVE_CUR_BW").get_callback() == 40);

  char dir[] = "/tmp/wave-store-XXXXXX";
  assert(mkdtemp(dir));
  const std::string path = std::string(dir) + "/wave_air.json";
  settings.clear();
  append_settings(settings, controls, std::make_shared<Store>(path));
  assert(write("WAVE_MCS", 4) && write("WAVE_FEC", 2));
  assert(write("WAVE_MAX_KBITS", 17000));
  assert(!write("WAVE_FEC", -1));
  controls = std::make_shared<Controls>(Radio{1, 40, 0});
  controls->configure(1000, 15000, 100);
  settings.clear();
  append_settings(settings, controls, std::make_shared<Store>(path));
  assert(controls->manual().mcs == 4 && controls->manual().parity == 2);
  assert(controls->get(Controls::CAP) == 15000);
  assert(unlink(path.c_str()) == 0 && rmdir(dir) == 0);
  assert(!write("WAVE_MCS", 1) && controls->manual().mcs == 4);

  Adaptation adaptive({5, 40, 0});
  adaptive.tune({1, 40, 0}, 0);
  assert(adaptive.current().mcs == 1);
  SmartLink loop(1, 1000, 13000, 30000);
  loop.tune(6000, 100);
  assert(loop.update({1, 1, 100000, 100, 0, 100000}, 100000) == 6000);
  loop.tune(30000, 0);
  assert(loop.update({2, 1, 100000, 100, 0, 200000}, 200000) == 6000);
}
