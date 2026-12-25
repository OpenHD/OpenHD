# Ascent Lite+ 472 telemetry target

The GitHub Actions workflow **Build Ascent Lite+ ArtLink telemetry** builds the
OpenHD version at the selected ref. It runs on dev-release pushes, v-prefixed
tags, relevant pull requests, manual dispatch and workflow calls. The artifact
contains an application overlay, checksum and source manifest. It is not a
flashable image. No updater, flash command, private credentials, SDK libraries
or stock firmware are published.

This is a minimal ARMv7 musl softfp target. The regular Debian armhf packages
use another loader and calling convention. The C++ host tool reads the actual
OpenHD release and system IDs. The target uses the repository's MAVLink pin and
shares heartbeat and TIMESYNC reply code with the regular daemon. It announces
the release, sends heartbeats every 500 ms while connected and answers ground
TIMESYNC requests. Video transmission, FC telemetry forwarding, parameter
services, SysUtils and QOpenHD are outside this target. Kestrel still initializes
the camera, thermal management and radio. The application keeps the launcher
filename kestrel-air.

The intended ground peer is OpenHD ArtLink in datagram mode on shared slot 0,
port 3, with P401 stream ID 1. The socket uses TX/RX flags without the stock
encryption flag. Only use on an isolated bench. QEMU checks wire handling and
loading with the fpvOS runtime. It cannot verify RF, thermal behavior, boot or
pairing. The overlay leaves the base firmware and radio firmware selection
unchanged.

## Local build

Use a clean checkout on x86-64 Ubuntu with the packages and Python environment
listed in .github/workflows/build_ascent_air.yml. From the repository root run

```sh
inputs=$(mktemp -d)
scripts/fetch_ascent_air.sh "$inputs"
scripts/build_ascent_air.sh "$inputs" ascent-output
(cd ascent-output && sha256sum -c *.sha256)
```

The fetch script uses the OpenHD MAVLink gitlink, pinned gehee/kestrel-air
and gehee/ar_libre commits, fpvOS 2026.12.beta1 H_Sky 18.21.10 and musl
1.2.5. Update these together with the hashes in the build script. The fpvOS
application metadata must match both driver and Kestrel pins. The build
applies kestrel.patch to a disposable tree and builds the radio client from
source. Neither upstream repository needs a fork or a write token.
