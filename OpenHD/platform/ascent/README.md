# Ascent Lite+ 472 ArtLink firmware

**Build Ascent Lite+ ArtLink firmware** runs on dev-release pushes, v-prefixed
tags, relevant pull requests, manual dispatch and workflow calls. The artifact
contains the H_Sky USB update image, application overlay, checksums and manifest.
Use only `Ascent_H_Sky_18_21_10.img` for the Lite+ 472 in the fpvOS Companion.
Keep its filename. Do not write it to an SD card or select a VRX or a Goggles X.
The firmware uses the fpvOS 2026.12.beta1 H_Sky 18.21.10 base, including its
original update flags. Boot and environment may be written in place. Maintain
power and cooling. Verify the unit and firmware before starting an update.

This is a minimal ARMv7 musl softfp target. The regular Debian armhf packages
use another loader and calling convention. The C++ host tool reads the actual
OpenHD release and system IDs. The target uses the repository's MAVLink pin and
shares heartbeat and TIMESYNC reply code with the regular daemon. It announces
the release, sends heartbeats every 500 ms while connected and answers ground
and QOpenHD TIMESYNC requests. Radio lock starts H.265 transmission.
The camera reports the format and dimensions. Read-only PARAM_EXT lists
cover the radio, primary camera and absent second camera. Writes return
UNSUPPORTED. Platform ID 70 identifies the Lite+ 472. OpenHD core and power
reports use Kestrel's CPU temperature and filtered supply ADC. Battery
percentage is unknown. The onboard report uses OpenHD's existing RAM units
(KiB total and percent used). System storage describes the /fpv filesystem.
Kestrel provides camera, thermal and radio services under its original launcher
filename. FC telemetry forwarding, SysUtils and QOpenHD are outside the air
target.

The intended ground peer is OpenHD ArtLink in stream mode on shared slot 0,
port 3, with P401 stream ID 1 for telemetry and 2 for RTP video. The air side retains the SDK envelope for older receivers.
The Caddx stream reader scans for P401 directly. Stream 3 carries the six
bytes O, H, D, 1, bitrate in Mbps, and its bitwise complement. Zero removes
the cap. Values above 40 are ignored. The ground repeats the cap every two
seconds, including when a peer joins late. An older ground carrying telemetry
without cap messages releases a stale cap after ten seconds. Radio lock starts video without a separate ground trigger. As on Rockchip,
the initial IDR is followed by two bootstrap requests five seconds apart.
With intra refresh enabled, request a real IDR every max(300, sweep + 1)
complete pictures, and on renewed ground contact after a three-second gap.
The encoder supplies VPS/SPS/PPS with the IDR. With refresh disabled,
normal GOP timing applies after bootstrap.

The VRX board loader selects OHD_ASCENT_RADIO=caddx only for the Caddx
profile. Fresh settings use AR_DGRAM=0 and AR_BW_MD=1 with AR_BW_VAL=5.
The CX485 starts at 5 MHz. After association the VRX requests 20 MHz in
Auto, limited by AR_BW_VAL (gears 2 to 5 select 5, 10, 20 and 40 MHz).
Five seconds at MCS 8 or above with video allow another step up. Sustained
MCS 3 or below steps down with a 30-second cooldown. Manual (AR_BW_MD=0)
requests the saved width directly. Existing settings take precedence.
AR_V_MAX limits encoded video in Mbit/s. A 40 MHz channel does not guarantee
40 Mbit/s of video. X21 retains its own SDK bandwidth policy.

The VRX controls both ends. After RF lock it requests manual SDK bandwidth
control, then sends P401 stream 3 with O, H, D, 2, the requested gear and
its bitwise complement. The AP consumes it on the radio timer (100 ms).
The receiver gives it 150 ms before setting its own RX width. Older Lite+
builds ignore type 2 and can still respond to the receiver's SDK request.
Type 1 remains independent. Kestrel's separate automatic 40 MHz controller
stays disabled so it cannot change the width behind the VRX.

The air unit reports the TX gear from radio events in MAVLink link statistics.
After 1.6 seconds without a valid report the receiver uses local RX status.
An accepted request with traffic still at the wrong width is retried up to
twice. The AP rolls back on lost RF after three seconds. The VRX allows
4.5 seconds for reassociation, restores the previous width after a failed
trial and waits one minute before trying to widen again. Continued telemetry
at the requested width keeps a paused encoder from repeatedly narrowing the
link. The Lite+ reports thermal camera shutdown and recovery via STATUSTEXT.

For bench validation, compare the air TX width, VRX log field rx_mhz,
measured video bitrate and RTP loss after startup and each power cycle.
The uplink tx_gear is independent. Check the ArtLink association first,
use active cooling and test with antennas fitted.

The socket uses
TX/RX flags without the stock encryption flag. Only use on an isolated bench.
The image selects the CX472 vendor radio firmware and removes the default SSH
password. It leaves the fpvOS updater in place. The build verifies ASW CRC,
UBIFS round-trip, recovery files and unchanged non-application sections. QEMU
checks MAVLink handling and loading with the fpvOS runtime. The FFmpeg test
checks video packetization and reassembly. Neither verifies the physical radio,
thermal behavior, boot, latency or pairing.

## Local build

Use a clean checkout on x86-64 Ubuntu with the packages and Python environment
listed in .github/workflows/build_ascent_air.yml. From the repository root run

```sh
inputs=$(mktemp -d)
scripts/fetch_ascent_air.sh "$inputs"
python3 OpenHD/platform/ascent/test_hevc.py
scripts/build_ascent_air.sh "$inputs" ascent-output
(cd ascent-output && sha256sum -c *.sha256)
```

The fetch script uses the OpenHD MAVLink gitlink, pinned gehee/kestrel-air
and gehee/ar_libre commits, fpvOS 2026.12.beta1 H_Sky 18.21.10 and musl
1.2.5. Update these together with the hashes in the build script. The fpvOS
application metadata must match both driver and Kestrel pins. The build
applies kestrel.patch to a disposable tree and builds the radio client from
source. Neither upstream repository needs a fork or a write token.
