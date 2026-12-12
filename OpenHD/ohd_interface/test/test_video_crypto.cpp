#include <cstdlib>

#include "openhd_spdlog.h"
#include "video_crypto.h"

int main(int argc, char** argv) {
  if (argc != 2 || setenv("OPENHD_VIDEO_CRYPTO_SO", argv[1], 1) != 0) return 1;

  openhd::VideoCrypto crypto(openhd::log::get_default());
  uint8_t key = 0;
  if (crypto.load(true) || crypto.is_loaded() || crypto.get_wb_keypair(&key, 1)) {
    return 1;
  }
  if (!crypto.load(false) || !crypto.is_loaded() ||
      !crypto.get_wb_keypair(&key, 1) || key != 42) {
    return 1;
  }
  return 0;
}
