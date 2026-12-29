#include <cstdlib>
#include <initializer_list>

#include "video_crypto.h"

int main(int argc, char** argv) {
  if (argc != 3) return 2;
  for (const char* path : {"/nonexistent/openhd-test.so", static_cast<const char*>(argv[2])}) {
    if (setenv("OPENHD_VIDEO_CRYPTO_SO", path, 1) ||
        openhd::enterprise_multilink_allowed(true)) return 1;
  }
  if (setenv("OPENHD_VIDEO_CRYPTO_SO", argv[1], 1)) return 1;
  return openhd::enterprise_multilink_allowed(true) &&
                 !openhd::enterprise_multilink_allowed(false)
             ? 0
             : 1;
}
