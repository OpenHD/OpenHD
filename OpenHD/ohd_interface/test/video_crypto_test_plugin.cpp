#ifndef OPENHD_TEST_CRYPTO_INCOMPLETE
extern "C" int openhd_video_crypto_enterprise_multilink_allowed(int is_air) {
  return is_air == 1;
}
#else
extern "C" int unrelated_entrypoint() { return 1; }
#endif
