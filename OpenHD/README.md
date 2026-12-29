# OpenHD 4.0 Linux application

OpenHD owns video, telemetry and local networking. Wave handles the
protected Wi-Fi link over shared memory and a Unix control socket.
Devourer is a standalone USB daemon. See the [service setup](../systemd/README.md)
for radio selection, provisioning and the manual and SmartLink profiles.

Build the openhd target with CMake. No driver, Wave source or private
provider is required to compile it. The optional wave_camera target exercises
the hardware video pipeline. The Ground role requires no camera.

The MAVLink video statistics retain their existing message identifiers for
QOpenHD. The old radio controls and packet format are no longer available.
Ethernet, LTE, Microhard, Artosyn and serial telemetry remain separate paths.
