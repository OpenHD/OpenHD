1) OpenHD service: automatically starts (and restarts in case of a crash) the openhd main executable
2) custom unmanaged camera service: For development / custom camera scripting. By default, does nothing.
    Started by openhd if custom unmanaged camera(s) are selected via sysutils hardware settings
3) crash dump capture service: stores previous boot logs in /Config/openhd/logs for debugging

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

## OpenHD 4.0 Linux Wave profile

The standard ARM64 Alpha package installs openhd.service and its Wave
drop-in. It depends on openhd-wave and openhd-wave-group. The transport
depends on the exact matching openhd-devourer version. Each daemon owns
its own static unit in /lib/systemd/system. The armhf package continues
to install both units itself.
Set OPENHD_WAVE_ONLY=1 to select this package profile explicitly. It omits
the Python Fleet setup, NPU and ZeroCD helpers. Build tooling and test
fixtures can run on a separate machine. OPENHD_WAVE_ONLY=0 stages the units
without enabling the drop-in for non-radio and vendor configurations.
Neither profile includes the legacy broadcast library. On ARM64 install all four matching packages together with apt.
Before updating, stop openhd.service. Preserve /var/lib/openhd-wave and
the device certificate. Check systemctl cat for local overrides of either
daemon from earlier manual installs. A local unit in /etc takes precedence.
Never replace custom station settings with another station's profile.

On a new installation prepare /etc/openhd/wave.conf (root, 0600) from
/usr/share/openhd/wave/wave.conf.example. Set the role, the actual USB
selector and the matching certificate path. Check channel, offset and
power on each station. With no configuration the profile stays inactive.
The sample uses MCS2, HT40, FEC 8+1 and one adapter. Set WAVE_RX only for
a second receive adapter. The SmartLink ceiling is optional and Air-only.
Start openhd.service after provisioning and check all three units with
systemctl status. Do not enable the two static dependencies individually.
The OpenHD package contains no provider or USB daemon binary.
Use one transmitter and at most one extra receive-only adapter on Ground.
The passive role requires a provider that authorizes passive reception.

For a protected group, select the same group provider on all stations.
Provision a distinct device-bound certificate for each role. Set WAVE_ROLE
to air on the sender, ground on the single controller and passive on each
additional listener. A listener receives all downlink streams, including
management data. The Wave unit keeps persistent state in /var/lib/openhd-wave.
Keep that directory private across restarts. Reprovision the group after
state loss, rollback or membership removal.

Passive OpenHD can start before Air. While waiting it reports no active
media generation and rejects outbound traffic. A verified RX event activates
the generation. The group bench supports WAVE_BENCH_LATE_AIR=1 with the
passive role. Start the receiver without Air, wait for the WAITING line,
then start a provisioned Air after 17 seconds and send an initial 1,400-byte
all-zero video packet within 35 seconds of WAITING. An ARM64 socket test
on the Zero 3W verified this path without radio hardware.

For the shielded three-station test, start one wave_group_bench per
provisioned Wave socket. Start the clients together after all three daemons
are listening. Air sends 6,480 fragments. The controller issues 600 RC
commands. The listener attempts 600 commands with a disjoint sequence range
and one update. Require all clients to exit successfully and check the
listener's Devourer and USB TX counters independently. The application drop
counter includes expired input as well as local rejections.

For an independent RF check set WAVE_BENCH_RF_GAP=1 on both clients in a
two-board test. Use WAVE_BENCH_NO_CONTROLLER=1 on Air when testing with a
listener only. Start recording after CLIENT_READY. Stop the Air daemon and
radio when its client exits. The receiver continues attempting RC for several
seconds with Air off. Compare a passive run with active runs on both sides
using the same receiver, RF settings and SDR gain. Check that the samples
fall inside the RC interval. This mode cannot score RC delivery because Air
intentionally stops early. Keep the normal run for the 99% delivery check.

The optional GStreamer fixture wave_camera accepts --av-decode on Ground
for boards with avdec_h264. Set WAVE_ROLE=passive for a listener. Start
Ground clients first and wait for PIPE_READY before launching the sender.
This line reports pipeline preparation in microseconds. The link can still
be waiting for admission. FIRST_PICTURE_US reports the first accepted RTP
packet, decoder input and decoded output relative to the local start of
WaveLink. The rtp_to_output field excludes that initial wait. Neither
interval includes the display or compares clocks between hosts.

Copy wave.conf.example from /usr/share/openhd/wave to /etc/openhd/wave.conf
as root with mode 0600. Set the role, adapter selectors, certificate paths
and a matching RF profile for each station. Remove WAVE_RX on Air and on
single-card Ground. The example is a shielded lab configuration. Offset
sets the bandwidth. Manual operation is the default. Set an Air ceiling
only for SmartLink. No camera or encoder is required on Ground.

The drop-in requires the local openhd-devourer.ctl socket. Upgrade devourerd
together with OpenHD. See [Wave radio controls](../docs/smartlink.md) for
stored settings, power limits and opt-in channel changes.

Provision the role and credentials before the first start. The drop-in
installation below is only needed if the image did not install it already.

```sh
install -D -m 0644 /usr/share/openhd/wave/40-wave.conf /etc/systemd/system/openhd.service.d/40-wave.conf
systemctl daemon-reload
systemctl restart openhd.service
systemctl status openhd-devourer openhd-wave openhd
```

systemd executes all three binaries directly. Both daemons send READY=1
on NOTIFY_SOCKET after opening their listeners. The protected peer
handshake starts when OpenHD attaches. OpenHD and Wave run
under the same UID. Devourer owns USB. Each service runs in its own cgroup.
Stopping OpenHD stops both dependencies. A lost IPC session causes OpenHD
to exit so systemd can reopen fresh rings. An absent provider, missing
peer or incompatible service prevents protected startup. There is no
automatic fallback.

A passive receiver stays up while waiting for Air. The supervisor checks
the local IPC session independently of permission to transmit. When
runtime control is enabled, OpenHD checks the Devourer control socket
once per second. A lost connection, malformed report or stopped primary
RX worker triggers the same supervised recovery as a lost Wave session.
A daemon without diagnostic counters is monitored with a status query.
Changes to local reject, queue, driver, RX socket and USB error counters
appear in the OpenHD service log. Counters can overlap. Their presence
alone does not restart OpenHD or establish an over-the-air loss.

Removing the drop-in disables Wave and permits separate
IP or vendor transports. Images upgrading from the Python starter must
replace the old drop-in and update both daemons together.

Build and run the C++ test_wave_profile target to check profile validation. For a shielded video test, build the optional wave_camera target
with gstreamer-app-1.0 development files. Invoke it with the Wave socket
name, role, fixed kbit/s and duration in seconds. Air uses /dev/video0 and
Rockchip MPP by default. The optional final --test-pattern argument uses
x264 on a synthetic Air endpoint. Ground feeds RTP into v4l2h264dec and
counts decoded buffers without a display. PTS age is local to Ground.
