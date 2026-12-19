# OpenHD Windows ground backend

The 64-bit Windows ZIP contains the receiver, a terminal dashboard and its
runtime libraries. Use QOpenHD or another compatible viewer to display video.
Check the build label and the [Code signing policy](https://github.com/OpenHD/OpenHD/blob/dev-release/docs/code-signing.md)
before running a download. Only use test-signed builds for internal checks.

Extract the portable ZIP and double-click **openhd_ground.exe**. No command-line
arguments are needed. This is the native Devourer ground backend with the same
shared terminal dashboard renderer used by the Linux OpenHD executable.
It links the repository-pinned `OpenHD/wifibroadcast` fork from
`OpenHD/ohd_interface/lib/wifibroadcast`. Devourer supplies USB radio access;
OpenHD's `WBTxRx`, `WBStreamRx`/`WBStreamTx`, encryption, FEC and radio ports
provide compatibility with the Linux air unit.

On the first launch, the settings screen opens. Choose the USB adapter (or leave
**Automatic discovery**), frequency, channel width and optional forwarding
settings, then press **S** to save and start. Defaults use the same built-in keypair
as Linux OpenHD; a custom 128-byte keypair file is optional.

Settings are stored in `%APPDATA%\OpenHD\ground.json`. Later launches restore them
and start the backend when **Start automatically** is enabled. If the adapter is
missing or cannot be opened, the dashboard stays open and shows the error in its
logs. Connect/fix the adapter and press **R**, then **Y**, to retry.

## Dashboard controls

| Key | Action |
| --- | --- |
| C | Ground settings: radio, channel, keys, UDP destinations and ports |
| R, then Y | Start or restart the ground backend |
| D | Debug-source filters, persistent logging and log export |
| N | Network addresses |
| Tab | Dashboard / full-screen logs |
| Up/Down, PgUp/PgDn, End | Scroll logs / return to live logs |
| P, then Y | Stop the backend; Windows keeps running |
| Q or Ctrl+C | Exit and close USB/receiver threads |

In Settings, use Up/Down and Enter. Type to replace a field, Backspace to edit,
Ctrl+U to clear, S to save/start, and Esc to cancel. Frequency/width must match the
air unit. The Windows adapter's Wi-Fi USB interface must use a libusb-compatible
driver such as WinUSB. It is then driven by Devourer rather than Windows Wi-Fi.

The dashboard shows the same OpenHD logo, resource meters, link/device/network
panels, live logs and debug menus as Linux. Windows CPU/RAM/disk/network values
come from Windows APIs; unavailable measurements such as CPU temperature remain
unknown. A configured radio does not prove reception from the air unit.

Log exports and optional persistent logs are stored beside the profile in
`%APPDATA%\OpenHD\logs`. Persistent logs rotate at 10 MiB, retaining one previous
file. QOpenHD remains the video/OSD application; this executable is the ground
backend and terminal dashboard.

## Streams and scope

Primary/secondary video are forwarded unchanged to UDP 5600/5601. Telemetry goes
to UDP 14550. Localhost UDP 14551 accepts telemetry uplink datagrams up to 1024
bytes. All endpoints can be changed in Settings. The backend uses the existing
OpenHD decryption, multiplexing and FEC pipeline in the same process as the UI.

This initial Windows target does not include the Linux system services, MAVLink
parameter/settings server, channel scanning, FHSS, camera support or plugin
crypto. The local Settings menu configures the Windows ground backend; it does
not change air-unit settings remotely. Actual RF, video and telemetry operation
still needs a compatible adapter and a matching air unit.

## Removal

Quit with **Q**, then remove the extracted directory. To remove saved data,
delete only `%APPDATA%\OpenHD\ground.json` and any ground logs you no longer
need from `%APPDATA%\OpenHD\logs`. Other OpenHD applications may share this
directory. If you changed the Wi-Fi adapter driver, restore the original
driver separately to use the adapter for ordinary Wi-Fi again.

## Build

Use a 64-bit MSYS2 UCRT64 shell:

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,pkgconf,libusb,libsodium,pdcurses}
git submodule update --init OpenHD/ohd_common/lib/spdlog OpenHD/ohd_common/lib/json OpenHD/ohd_interface/lib/wifibroadcast OpenHD/ohd_interface/lib/devourer
cmake -S OpenHD -B out/windows-ground -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DOPENHD_PORTABLE_GROUND=ON -Dsodium_DIR="$(cygpath -m "$MINGW_PREFIX")"
cmake --build out/windows-ground --target openhd_ground test_ground_udp test_ground_pipeline test_ground_dashboard test_ground_app -j4
ctest --test-dir out/windows-ground -R '^ground_' --output-on-failure
./out/windows-ground/platform/ground/openhd_ground.exe
```

GCC 13 or newer is supported initially. MSVC is not supported by this target yet.
PDCurses' Win32 console backend is linked statically. Outside the UCRT64 shell,
keep the packaged libusb, libsodium, libstdc++, libgcc and libwinpthread DLLs
beside the executable. Normal Linux builds keep their existing entry point and
startup behavior.

## SignPath signing

The **Windows ground backend** workflow builds, tests and packages the Windows
executable. Pushes to `dev-release` in the canonical repository request test
signing. Manual runs offer `test` (default) or `release`. Pull requests
and forks produce only `openhd-windows-ground-Unsigned`, without signing credentials.
The additional job signs only `openhd_ground.exe`, verifies
its timestamped signature and packages it with runtime DLLs and documentation.
Use `openhd-windows-ground-Test-Signed` only for internal verification.
Public releases require a valid `release-signing` policy, manual approval and
normal Windows trust. Only `openhd-windows-ground-Signed` is eligible for release.
Missing signing configuration or a rejected signing request fails the signing job;
there is no silent fallback to a successful unsigned build.

Required setup in the existing OpenHD SignPath project and GitHub repository:

1. Create `windows-ground` from `.github/signpath/windows-ground.xml`. It
   requires the product name `OpenHD` and the numeric major, minor, patch and
   workflow run number. Set the repository variable `SIGNPATH_GROUND_METADATA_ENABLED`
   to `true` once the configuration exists. Until then only test signing uses
   `windows-ground-test`. Release signing always requires `windows-ground`.
   Verify a strict test request before retiring the old configuration.
2. Give the CI submitter access to the appropriate policy and make the Actions
   secret `SIGNPATH_API_TOKEN` available to this repository.
3. Export the public test certificate as DER, base64-encode it, and store it in
   the repository Actions variable `SIGNPATH_TEST_CERTIFICATE_BASE64`.

The signing job temporarily trusts that pinned public certificate only on its
ephemeral GitHub-hosted runner to validate the signature; it does not execute
the returned binary or change trust on users' computers. It builds the workflow
revision from the canonical OpenHD repository and uses the GitHub artifact ID
for [SignPath origin verification](https://docs.signpath.io/trusted-build-systems/github).

## Optional headless operation

The original CLI remains available for scripts and diagnostics:

```powershell
.\openhd_ground.exe --list
.\openhd_ground.exe --no-ui --usb 0bda:8812 --frequency 5180 --width 20
```

Use `--help` for overrides, `--config FILE` for another saved profile and
`--configure` to open Settings immediately. A custom key is passed with
`--keypair FILE`; otherwise the Linux-compatible default is derived. Explicit
`--device devourer-usb-BUS-ADDR` addresses are available for advanced setups;
Windows bus numbering can change between libusb contexts, so prefer automatic
selection or stable VID/PID selection for a single adapter. Ambiguous identical
adapters are refused without resetting either one.
