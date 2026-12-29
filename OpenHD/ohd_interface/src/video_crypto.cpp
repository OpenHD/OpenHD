#include "video_crypto.h"

#include <cstdlib>
#include <string>

#include "openhd_util_filesystem.h"

#ifdef __linux__
#include <dlfcn.h>
#endif

namespace {
constexpr const char* kVideoCryptoEnvVar = "OPENHD_VIDEO_CRYPTO_SO";
constexpr const char* kDefaultVideoCryptoPath =
    "/usr/local/lib/openhd/libohd_video_crypto.so";
constexpr const char* kPackagedVideoCryptoPath =
    "/usr/local/lib/openhd/plugins/libopenhd_video_crypto.so";

std::string video_crypto_path() {
  const char* env_path = std::getenv(kVideoCryptoEnvVar);
  if (env_path && env_path[0] != '\0') return env_path;
  if (OHDFilesystemUtil::exists(kPackagedVideoCryptoPath)) {
    return kPackagedVideoCryptoPath;
  }
  return kDefaultVideoCryptoPath;
}
}  // namespace

bool openhd::enterprise_multilink_allowed(bool is_air) {
#ifdef __linux__
  const std::string path = video_crypto_path();
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) return false;
  using entitlement_fn = int (*)(int);
  const auto entitlement = reinterpret_cast<entitlement_fn>(
      dlsym(handle, "openhd_video_crypto_enterprise_multilink_allowed"));
  const bool allowed = entitlement && entitlement(is_air ? 1 : 0) == 1;
  dlclose(handle);
  return allowed;
#else
  (void)is_air;
  return false;
#endif
}
