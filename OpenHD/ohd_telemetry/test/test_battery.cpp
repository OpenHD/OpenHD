#include <iostream>
#include <map>
#include <stdexcept>

#include "battery/parameters.h"
#include "battery/persistence.h"
#include "battery/telemetry.h"
using namespace openhd::battery;

#define CHECK(expr)                               \
  do {                                            \
    if (!(expr)) throw std::runtime_error(#expr); \
  } while (false)

struct Fake : Registers {
  std::map<uint8_t, uint16_t> words;
  std::optional<uint16_t> read(uint8_t reg) override {
    if (!words.count(reg)) return std::nullopt;
    return words.at(reg);
  }
};

struct Holder {
  struct Data {
    Slots batteries = defaults();
  } data;
  int saves = 0;
  Data& unsafe_get_settings() { return data; }
  const Data& get_settings() const { return data; }
  void persist(bool restart) {
    CHECK(!restart);
    ++saves;
  }
};

int main() {
  Holder store;
  Inputs active;
  std::vector<openhd::Setting> params;
  register_parameters(
      params, store, [&](Inputs inputs) { active = inputs; }, 7);
  CHECK(params.size() == 15 && active.size() == 1 && active.front().bus == 7);
  auto set = [&](std::string key, int value) {
    for (auto& p : params)
      if (p.id == key)
        return std::get<openhd::IntSetting>(p.setting).change_callback(key,
                                                                       value);
    throw std::runtime_error(key);
  };
  Fake device;
  device.words = {{0, 0x399f}, {1, 10000}, {2, 24002}};
  auto reading = measure(active[0], device);
  CHECK(reading && reading->voltage_mv == 12000 && reading->current_ma == 1000);
  device.words[1] = 65536 - 5000;
  CHECK(measure(active[0], device)->current_ma == -500);
  CHECK(!set("BAT0_SHUNT", 0) && !set("BAT1_TYPE", 3221));
  CHECK(!set("BAT0_TYPE", 999) && !set("BAT0_BUS", -2) && store.saves == 0);
  CHECK(set("BAT0_TYPE", 260));
  CHECK(!measure(active[0], device));
  device.words = {
      {0, 0x6127}, {0xfe, 0x5449}, {0xff, 0x2271}, {1, 65536 - 800}, {2, 9600}};
  reading = measure(active[0], device);
  CHECK(reading && reading->voltage_mv == 12000 &&
        reading->current_ma == -1000);
  CHECK(set("BAT0_TYPE", 3221) && set("BAT1_TYPE", 3221) &&
        set("BAT2_TYPE", 3221));
  CHECK(!set("BAT1_CH", 1) && !set("BAT1_ADDR", 68));
  CHECK(set("BAT2_SHUNT", 10000) && store.saves == 5);
  CHECK(active.size() == 3);
  nlohmann::json json;
  json["batteries"] = store.data.batteries;
  auto restored = resolve(restore(nlohmann::json::parse(json.dump())), 7);
  CHECK(restored && restored->size() == 3 &&
        restored->at(2).shunt_uohm == 10000);
  CHECK(restore(nlohmann::json::object())[0].model == 219);
  json["batteries"][0]["bus"] = "bad";
  CHECK(restore(json)[0].model == 0);

  device.words = {{0, 0x7127}, {0xfe, 0x5449}, {0xff, 0x3220},
                  {1, 2000},   {2, 12000},     {3, 65536 - 2000},
                  {4, 16000},  {5, 2000},      {6, 8000}};
  CHECK(measure(active[0], device)->current_ma == 100);
  CHECK(measure(active[1], device)->current_ma == -100);
  CHECK(measure(active[2], device)->current_ma == 1000);
  device.words[0] = 0x5127;
  CHECK(!measure(active[1], device) && measure(active[2], device));
  device.words.erase(6);
  CHECK(!measure(active[2], device));
  auto snapshot =
      poll(active, [](const Input& input) -> std::optional<Reading> {
        if (!input.id) return std::nullopt;
        return Reading{16000, -1000};
      });
  CHECK(status(snapshot[0]).voltages[0] == UINT16_MAX);
  CHECK(status(snapshot[0]).current_battery == -1);
  auto online = reportable({}, snapshot);
  CHECK(online.size() == 2 && online.front().id == 1);
  auto lost = reportable(online, {});
  CHECK(lost.size() == 2 && !lost[0].reading && reportable(lost, {}).empty());
  CHECK(reportable(lost, snapshot).front().reading.has_value());
  auto payload = status(snapshot[1]);
  mavlink_message_t msg{};
  mavlink_msg_battery_status_encode(101, 191, &msg, &payload);
  mavlink_battery_status_t decoded{};
  mavlink_msg_battery_status_decode(&msg, &decoded);
  CHECK(msg.sysid == 101 && decoded.id == 1 && decoded.voltages[0] == 16000);
  CHECK(decoded.voltages[1] == UINT16_MAX && decoded.current_battery == -100);
  CHECK(decoded.battery_remaining == -1 && decoded.temperature == INT16_MAX);
  CHECK(primary({12000, 40000}).current_ma == -1);
  CHECK(set("BAT0_TYPE", 0) && active.front().id == 1);
  CHECK(set("BAT0_ADDR", 65) && set("BAT0_TYPE", 260) && active.size() == 3);
  std::cout << "Battery tests passed\n";
}
