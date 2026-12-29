#include "wave_profile.h"

#include <cassert>

static void reject(const char* key, const char* value) {
  setenv(key, value, 1);
  try {
    (void)openhd::wave::service_profile();
    assert(false);
  } catch (const std::invalid_argument&) {
  }
}

int main() {
  unsetenv("OPENHD_WAVE_MAX_KBITS");
  unsetenv("OPENHD_WAVE_LOSS_BP");
  setenv("WAVE_ROLE", "ground", 1);
  setenv("WAVE_OFFSET", "0", 1);
  setenv("OPENHD_WAVE_MCS", "5", 1);
  setenv("OPENHD_WAVE_FEC", "1", 1);
  auto p = openhd::wave::service_profile();
  assert(!p.air && std::string_view(p.bandwidth) == "20");
  setenv("WAVE_ROLE", "passive", 1);
  assert(!openhd::wave::service_profile().air);
  reject("WAVE_ROLE", "invalid");
  setenv("WAVE_ROLE", "air", 1);
  reject("OPENHD_WAVE_MAX_KBITS", "30000");
  setenv("WAVE_OFFSET", "1", 1);
  p = openhd::wave::service_profile();
  assert(p.air && std::string_view(p.bandwidth) == "40");
  reject("OPENHD_WAVE_MAX_KBITS", "30001");
  unsetenv("OPENHD_WAVE_MAX_KBITS");
  reject("OPENHD_WAVE_MCS", "6");
  setenv("OPENHD_WAVE_MCS", "0", 1);
  reject("OPENHD_WAVE_FEC", "-1");
  setenv("OPENHD_WAVE_FEC", "2", 1);
  reject("WAVE_OFFSET", "3");
  setenv("WAVE_OFFSET", "2", 1);
  reject("OPENHD_WAVE_LOSS_BP", "1001");
}
