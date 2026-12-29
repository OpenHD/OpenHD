1) OpenHD service: automatically starts (and restarts in case of a crash) the openhd main executable
2) custom unmanaged camera service: For development / custom camera scripting. By default, does nothing.
    Started by openhd if custom unmanaged camera(s) are selected via sysutils hardware settings
3) crash dump capture service: stores previous boot logs in /Config/openhd/logs for debugging

On standard Linux packages, SysUtils handles the `0bda:1a2b` Realtek switch
when its socket is listening. OpenHD's fallback helper handles other supported
ZeroCD IDs and can also handle `0bda:1a2b` on standalone installs. If OpenHD
sees a Realtek ZeroCD device and has no usable Wi-Fi radio, it allows up to
100 seconds for discovery to finish, including USB re-enumeration.

Optional Pi 4 ZeroCD recovery: `openhd-zerocd-recovery.timer` runs
   `scripts/openhd-zerocd-recovery.py` every 15 seconds. Install the script in
   `/usr/local/sbin/` and both recovery units in `/etc/systemd/system/`, then run
   `systemctl daemon-reload` and `systemctl enable --now openhd-zerocd-recovery.timer`.
   Requires `python3` and `uhubctl`; this is opt-in and is not enabled by image
   builds. Pi 4 USB power is ganged, so recovery only runs with a lone Realtek
   `0bda:1a2b` device behind the onboard hub and no other external USB devices.
   After 90 seconds in CD mode it stops OpenHD/SysUtils, cuts all external USB
   power for 10 seconds, lets normal mode switching run, and starts OpenHD after
   enumeration. Healthy radios do not trigger a reset. Attempts are limited to
   three per boot, at least 120 seconds apart. Inspect
   `journalctl -u openhd-zerocd-recovery.service` for results; disable with
   `systemctl disable --now openhd-zerocd-recovery.timer`.
   Live Pi 4/CU testing showed a stalled CD-mode adapter switch to `0bda:c812`
   after a full-hub cycle; a single-port cycle had not cleared the failure.

4) Artosyn service: `openhd-artosyn.service` owns the L4/P401 daemon when an
   Artosyn-enabled package is built. The package includes the daemon and tunnel
   helper produced from https://github.com/KUTIAN-VT/L4_Linux_SDK. Output is
   discarded because the vendor daemon can log continuously; OpenHD and
   SysUtils expose the useful link state separately. The service is deliberately
   disabled at boot: SysUtils detects supported Artosyn USB/SDIO hardware and
   starts it on demand.

   USB is the default SDK transport (`ARTOSYN_INTERFACE=0`). Override it in
   `/etc/default/openhd-artosyn` when building an image for another transport:

       ARTOSYN_INTERFACE=1
       ARTOSYN_PORT=50000

   The SDK resolver stores clones, extracted archives and build products below
   `out/build/artosyn-sdk/<architecture>`. Set `OPENHD_ARTOSYN_WORK_ROOT` to use
   another persistent build directory. No runtime configuration or build step
   depends on `/tmp`.

## Optional Linux Wave profile

On standard Linux Air and Ground images, the package stages two systemd
services and an opt-in drop-in for openhd.service. Install compatible
standalone executables in /usr/local/bin (devourerd with RAD1 support and
openhd-wave with WAVE/2), the provider and a matching device certificate
separately. The OpenHD package contains no provider or USB daemon binary.
Use one transmitter and at most one extra receive-only adapter on Ground.
The passive role requires a provider that authorizes passive reception.

Copy wave.conf.example from /usr/share/openhd/wave to /etc/openhd/wave.conf
as root with mode 0600. Set the role, adapter selectors, certificate paths
and a matching RF profile for each station. Remove WAVE_RX on Air and on
single-card Ground. The example is a shielded lab configuration. Offset
sets the bandwidth. Manual operation is the default. Set an Air ceiling
only for SmartLink. No camera or encoder is required on Ground.

After configuring both stations, enable the profile on each image.

```sh
install -D -m 0644 /usr/share/openhd/wave/40-wave.conf /etc/systemd/system/openhd.service.d/40-wave.conf
systemctl daemon-reload
systemctl restart openhd.service
systemctl status openhd-devourer openhd-wave openhd
```

The startup program replaces itself with each executable. It checks Linux
abstract listeners without opening a radio session. OpenHD and Wave run
under the same UID. Devourer owns USB. Each service runs in its own cgroup.
Stopping OpenHD stops both dependencies. A lost IPC session causes OpenHD
to exit so systemd can reopen fresh rings. An absent provider, missing
peer or incompatible service prevents protected startup. There is no
automatic fallback. To switch back, stop openhd.service, remove only the
40-wave.conf drop-in, reload systemd and start openhd.service.

Run `python3 systemd/test_wave_start.py` for configuration and readiness
checks. For a shielded video test, build the optional wave_camera target
with gstreamer-app-1.0 development files. Invoke it with the Wave socket
name, role, fixed kbit/s and duration in seconds. Air uses /dev/video0 and
Rockchip MPP by default. The optional final --test-pattern argument uses
x264 on a synthetic Air endpoint. Ground feeds RTP into v4l2h264dec and
counts decoded buffers without a display. PTS age is local to Ground.
