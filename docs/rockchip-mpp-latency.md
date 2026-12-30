# Native Rockchip MPP latency and recording

## Reference evidence from Consti's RV1126 work

The saved [720p120 capture/ISP log](https://github.com/OpenHD/rv1126_ohd_sushi/blob/master/a_consti/proc_and_isp/imx415_csi0_720p_120fps.txt)
requests 120 fps and reports an 8 ms capture interval (`fps:125`), with zero CSI
errors. The advertised 134 fps sensor mode is not a measured output rate. A
[later timestamp investigation](https://github.com/OpenHD/rv1126_ohd_sushi/blob/master/a_consti/with_timestamp_fix_from_pdf/with_sof_changed.txt)
also shows 1280x720 NV12 output at an 8 ms driver-reported interval.
These coarse interval snapshots support approximately 120 fps capture/ISP
operation; they do not establish a precise sustained encoded or RF frame rate.

His [1080p90 log](https://github.com/OpenHD/rv1126_ohd_sushi/blob/master/a_consti/proc_and_isp/imx415_csi0_1080p_90.txt)
shows 1920x1080 capture/ISP at 11 ms intervals and zero CSI errors, but the final
NV12 output is scaled to 1280x720. The results are from RV1126 with IMX415 and
must be measured again for the RV1126B, camera and pipeline used on X21B.

## Input ownership

The OpenHD native MPP backend uses V4L2 DMA buffers directly when single-plane
NV12 has the exact encoder stride and UV offset. Failed exports/imports and
incompatible padding use the existing row-copy path. Debug noise always uses a
copy, so capture buffers are never modified. Negotiated dimensions must match
the encoder; unsupported multi-plane layouts are rejected.

Capture buffers handed to transmission remain dequeued until all encoder output
partitions complete. A bounded two-slot transmit queue retains at most two of
the four capture buffers; rejected raw transmit frames return their buffer
immediately. Capture continues feeding recording when transmission is delayed.
Encoder failure ends the stream and destroys the encoder before returning or
releasing its input. Input/output waits use 250 ms MPP timeouts, with a two-second
partition deadline. File-system calls can still block the recording worker.

## Live H.264 with cyclic intra refresh

For receivers that support H.264 recovery points, set
`OPENHD_MPP_PERIODIC_IDR=0` in the Air process environment before starting the
camera. This skips the scheduled bootstrap IDR and subsequent timer-driven
IDRs. MPP can still produce an initial IDR on encoder creation. Explicit
recovery requests remain effective. Live slicing, intra refresh, repeated
parameter sets, the HEVC path and the separate recording encoder retain their
existing configuration.

The native Rockchip receiver in QOpenHD 4.0 can start on repeated SPS/PPS
and a complete recovery-point picture. Some areas may show artifacts while
the encoder refreshes the picture. At 1080p60 with eight AVC macroblock rows
per picture a sweep spans nine pictures (about 150 ms). The receiver can
display decoded pictures during the sweep.

Leave the variable unset for receivers that join only on IDRs, including
mixed fleets where client support is unknown. Verify the Air log contains
`MPP live AVC periodic IDR disabled` when testing refresh-only operation.

## Abrupt changes in brightness

On the Zero 3W native DMA path at 1920×1080, 60 fps, H.264 and a target
of 12,000 kbit/s, the live encoder samples an 8×8 grid in the visible Y
plane before submission. A change of at least six levels in the rounded
mean raises the P-picture minimum QP to 32 within the configured QP limits
for the current and next picture. Another step renews the limit. Missing
samples reset the detector. The existing startup limit still applies.

This trades some detail during changes for shorter bursts into the Wave TX
ring. It adds no lookahead, extra frame buffer or forced IDR. Recording,
copy fallback and other profiles keep their existing rate control.
For a hardware check, compare peak RTP fragments per picture, incomplete
pictures and displayed light transitions with the same manual radio profile.
Check fast motion separately, since it can also change the sampled mean.

## Timing logs

Every five seconds the `mpp_stream` logger reports p50, p95 and maximum timings
in milliseconds for the latest at most 512 observations per stage:

- `capture-buffer-age`: kernel timestamp to V4L2 dequeue. Reported only for a
  nonzero timestamp explicitly marked `V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC`.
  The timestamp source is logged as start of exposure or end of frame.
- `transmit-copy`: fallback NV12 copy and debug modification. Absent on DMA input.
- `transmit-encode-and-output`: frame submission through the final encoded
  partition and synchronous RTP/output callback work.
- `output-callback`: synchronous handoff to the link; it does not measure RF delivery.
- `dequeue-to-output`: application capture dequeue to encoded output handoff.
- `capture-timestamp-to-output`: capture-buffer age plus dequeue-to-output.
- `recording-copy`, `recording-queue`, `recording-encode-and-enqueue`,
  `recording-writer-queue`, `recording-write`, `recording-dequeue-to-write`:
  isolated recording stages, including time waiting for the SD writer.

Totals distinguish DMA/copy frames, capture sequence gaps, invalid capture frames,
and dropped raw recording inputs. Sequence wrap is handled; backward sequence
resets are not interpreted as billions of missing frames. These are sender-side
measurements, not glass-to-glass latency. The video frame creation time passed
to the existing link timing statistics now uses application dequeue time.

## Recording ownership and overload

A recording worker owns its encoder and ROI metadata. A separate writer owns
the Matroska file and recording counter. Three preallocated MPP input buffers
bound copying, queued and encoding work. Capture submits recording input before
handing transmission to its own worker; transmit rate-control, encoding and
output callbacks never run on the capture thread. Capture never waits for a
recording or transmission slot.
When full, it drops the new raw recording frame before encoding; it never drops
an already encoded reference frame. Matroska timestamps preserve elapsed time
across those gaps and complete Annex-B access units are split into their NALUs.

The file writer buffers up to 32 MiB of complete encoded access units, including
the in-flight write, to absorb short SD stalls without retaining raw encoder
inputs. Counter/open/write failures are contained by the writer. A full byte
budget or writer failure ends that recording session; it never drops encoded
reference frames from a continuing file. Accepted data drains on normal close.
Stopping/disarming discards pending raw work. Encoder failure retires its context
before recycling input and retries with a fresh file and codec headers after one
second. Transmission and recording retain independent MPP contexts and rate
settings, but still share the SoC's encoder hardware and memory bandwidth.

Recording defaults to QP 4–51 so rate control can meet its 40 Mbit/s target even
with a complex/noisy scene; the recording maximum bitrate hint equals its target.
Existing persisted QP settings are preserved. A restrictive maximum QP can still
make the requested rate unattainable. Encoder rate control is not a per-packet
traffic shaper.

## Copy-versus-DMA benchmark on X21B

Use the same camera mode, codec, bitrate, GOP, ROI, exposure, scene, transport,
and thermal conditions for both runs. Disable debug noise. Warm up each run,
then record at least 60 seconds of timing logs with recording off and again with
recording on. Separately collect CPU load, temperature and actual encoded FPS.

Run the native backend with `OPENHD_MPP_FORCE_COPY=1` in its process environment
for the baseline; unset it for automatic DMA input. Keep the backend selector
on native MPP for both runs. Verify the input totals actually increment `DMA`
in the automatic run: a layout that falls back to copies is not a DMA benchmark.
Changing the environment requires restarting the process. For a systemd-managed
process, apply the environment to that service's existing launch configuration.

Compare per-window timing distributions, sequence gaps, recording drops, CPU,
and FPS. Per-window p95 values must not be pooled as if they were raw samples.
Perform an independent visual/end-to-end check for color, padding, frame
corruption and decode recovery. No measured DMA speedup is claimed by host tests.

## Host regression checks

```sh
scripts/test_rockchip_mpp_stream.sh
```

Requires a C++17 compiler, Python 3, FFmpeg with libx264/libx265, and ffprobe.
The checks cover padded/truncated layouts, sequence wrap/reset, bounded latency
samples, slot ownership under a stalled consumer, stop wakeups, and H.264/H.265
Matroska decoding with explicit timing gaps. ARM64/legacy-MPP compilation is a
separate check; neither proves DMA coherency or sustained throughput on X21B.

## Early slice delivery

The native Zero 3W H.264 path requests low-delay partition output from MPP
by default. X21 still checks its driver capability first. To compare against
the previous end-of-picture path, start Air with `OPENHD_MPP_EARLY_SLICE=0`.
This switch leaves the slice count, cyclic refresh, periodic IDR setting,
recording encoder and radio profile alone.

Check the worker's `MPP slice delivery` diagnostic after the request.

- `partition before EOI` means MPP returned data before its end-of-image
  packet. OpenHD sends each available slice immediately. Only these sequences
  contribute to the first-slice and slice-span timing samples.
- `whole at EOI, split RTP` means the encoder returned one complete picture.
  On Zero 3W AVC, OpenHD can submit the first slice to Wave while it
  packetizes the second. There is no overlap with encoding that picture.
- `whole at EOI` means a single submission without a second AVC boundary.

The parts share the capture timestamp. Parameter sets and recovery SEI stay
with the first slice and the RTP marker closes the picture once. An invalid
partition sequence aborts the partial picture. If the worker exits while
streaming, its supervisor retries with the early-output request disabled.

On a Zero 3W with RK3566, kernel 5.10.160-radxa-rk356x and the installed
OpenHD MPP library, 1080p60 AVC with 4080 macroblocks per slice produced
only whole pictures. The same happened in a direct MPP test with and without
a caller-supplied output buffer. Support for the configuration key alone
does not establish that the driver and HAL deliver completed slices before
the picture ends.

### Installing matching encoder and driver sources

Use [the patch set](../scripts/vepu541/) on a build host. Run the
following commands from this repository. Each kernel argument is the
root of a **clean** source tree. Apply only the line for the target SoC.
The script checks every modified input file before changing the tree.

| Board | Encoder | Kernel source | Capability under `/proc/mpp_service/` |
| --- | --- | --- | --- |
| Radxa Zero 3W / RK3566 | VEPU541, RKVENC v1 | [Radxa 5.10.160](https://github.com/radxa/kernel/tree/e2ce225bd) | `rkvenc/vepu541_slice_output` reads 1 |
| X21B / RV1126B | VEPU511, RKVENC v2 | [OpenHD 6.1.141](https://github.com/OpenHD/openhd_x21b_kernel/tree/5e4b90aabfb674471df93e0d69d828bf9b0ddd5e) | `rkvenc0/vepu511_slice_output` reads 2 |

```sh
scripts/vepu541/apply.sh rk3566 /path/to/radxa-kernel
scripts/vepu541/apply.sh rv1126b /path/to/x21b-kernel
```

Build and boot the matching board kernel with MPP service, procfs and
RKVENC (RK3566) or RKVENC2 (X21B) enabled. The Radxa kernel links the
encoder into the image. Installing a userspace library alone retains the
original driver behavior. The X21 component build and ARM64 CI prepare the
MPP library automatically. For a native build on the Radxa use a fresh
work directory, with no system library replacement during the probe.

```sh
work=$(mktemp -d)
scripts/vepu541/prepare-mpp.sh "$work/src"
cmake -S "$work/src" -B "$work/build" -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TEST=OFF -DBUILD_SHARED_LIBS=ON -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_INSTALL_PREFIX="$work/stage"
cmake --build "$work/build" --parallel 3
cmake --install "$work/build"
export LD_LIBRARY_PATH="$work/stage/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

The preparation script checks the archive of
[HermanChen/mpp](https://github.com/HermanChen/mpp/tree/20959ec3dabb313b8c33ca0b7b09c06ffd2a9caa)
and applies both the OpenHD refresh fix and the slice changes. The generic
portable sysroot uses a separate upstream revision.

### Task ownership and interrupt handling

* The live partition path enqueues one input task through MPP's public
  port API. Blocking `encode_put_frame` can wait through EOI, hiding the
  first packet from the caller. OpenHD reads via `encode_get_packet` so MPP
  synchronizes each returned range, then reclaims the input after EOI. On
  failure the context is destroyed before the captured image is released.
  Recording keeps its independent encoder and synchronous input path.
* RK3566 enables FIFO and slice IRQ only for the matching driver and eligible
  two-slice AVC requests up to 1920 pixels wide. Stream amendments and pass
  one use ordinary completion. The handler for hardware ID `0x50600311`
  consumes the first length on a slice-only interrupt. It leaves the task,
  DMA mappings and watchdog active. Coalesced completion, errors and the
  final byte count stay with the original handler. A late poll can return
  just the completed picture. No bytes are inferred from timing.
* RV1126B has its own interrupt handler and FIFO. The driver translates
  LAST (bit 30) and SID (bit 31) at both queue boundaries, including an
  empty terminal result. The old capability value 1 cannot guarantee this
  for synthetic EOI. OpenHD therefore requests early reads only with v2.
  Both AVC and HEVC validate the returned count, stream and buffer bounds.
  The host test exercises flag conversion and the RK3566 interrupt/poll
  helpers with simulated registers. Run `scripts/vepu541/test.sh`.

### Validation status

The RK3566 driver objects compiled against the running Radxa kernel headers.
A temporary test module exercised the IRQ and poll helpers on live hardware
using the installed driver's operations. The built-in patch uses a direct
IRQ entry point and per-task storage. Booting that complete image remains
an acceptance test. Across three 1080p60 AVC runs the board counted 14,979
intermediate interrupts and 14,979 frame completions. A second set of three
runs used whole-picture delivery. Median V4L2 dequeue to first Air RTP
submission fell from 13.86 to 7.97 ms. See the
[Wave measurements](https://github.com/OpenHD-Technologies/OpenHD-Wave/tree/main/docs/bench/2026-12-30/slice-irq)
for packet losses, timing limitations and the 300 ms presentation gap.
The X21B `rockchip_linux_ohd_defconfig` driver object and both MPP HALs
compiled for ARM64. Camera and interrupt behavior on RV1126B remain untested.

### Checking a new MPP library or driver

Build the optional `test_mpp_slice_output` target in a native Rockchip MPP
build. On the board, stop the camera worker and run the test from the
build's `ohd_video` directory. Check `ldd ./test_mpp_slice_output` first to
confirm it resolves the same library as OpenHD.

```sh
./test_mpp_slice_output 0 reuse
./test_mpp_slice_output 1 reuse
./test_mpp_slice_output 1 auto
./test_mpp_slice_output 3 reuse
./test_mpp_slice_output verify
```

These cases request baseline, low-delay with a reusable buffer, low-delay
with MPP allocation, and low-delay plus segment metadata. Each sends five
flat NV12 frames with a 1080p60 AVC configuration, two slices and a
12 Mbit/s CBR target. CSV fields are split mode flags, buffer reuse,
picture index, packet index, bytes, partition, SOI, EOI and microseconds
since submission. Exit 77 means a low-delay request returned only whole
pictures. Exit 1 indicates an error. For low-delay tests, exit 0 means at
least one picture arrived in multiple valid packets. Compare the first
packet's time with the EOI time and confirm on a live stream before
attributing any latency gain to the encoder.


The stricter `verify` run compares all five whole AVC pictures byte for
byte with the concatenated partitions in both buffer modes. Each packet
is copied when returned, before the next poll. All ten comparisons passed
on the instrumented Radxa. Without the test driver the same library
returned five whole pictures and the low-delay probe exited with 77.
