// Isolated Zero 3W bench. Capture once, then compare identical camera bursts.
// Binary stdout: little-endian uint32 offset_us, uint32 length, Annex B AU.
#include "wave_mpp_capture.h"

int main(int argc, char** argv) {
  const int seconds = argc == 2 ? std::atoi(argv[1]) : 0;
  if (seconds < 1 || seconds > 120 || isatty(STDOUT_FILENO)) return 2;
  wave_bench::capture_mpp(
      seconds, [](uint32_t elapsed, const uint8_t* data, uint32_t n, uint64_t) {
        const uint32_t h[] = {elapsed, n};
        wave_bench::check(fwrite(h, sizeof h, 1, stdout) == 1 &&
                              fwrite(data, n, 1, stdout) == 1,
                          "write");
      });
  wave_bench::check(!fflush(stdout), "flush");
}
