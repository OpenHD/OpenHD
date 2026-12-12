#include <cstddef>
#include <cstdint>

extern "C" int openhd_video_crypto_init(int is_air) {
  return is_air ? 1 : 0;
}

extern "C" void openhd_video_crypto_shutdown() {}

extern "C" int openhd_video_crypto_get_wb_keypair(uint8_t* out, size_t size) {
  if (size != 1) return 1;
  *out = 42;
  return 0;
}
