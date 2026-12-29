# OpenHD interface on Linux

OpenHD 4.0 uses Wave for the radio link. The [systemd profile](../../systemd/README.md)
starts devourerd, openhd-wave and OpenHD in that order. Devourer owns the USB
adapters. Wave owns packet scheduling, FEC and the separately installed crypto
provider. OpenHD sends video, telemetry and control through WaveLink over local
IPC and keeps the encoder settings.

The Wave profile selects a single protected route. A missing service or failed
handshake stops startup. There is no fallback to another transport. For a
separate Ethernet, LTE, Microhard or Artosyn setup, omit the Wave drop-in and
leave OPENHD_WAVE_SOCKET unset.

See [SmartLink](../../docs/smartlink.md) for rate control. Existing MAVLink
statistics identifiers are retained for receiver compatibility. The optional
enterprise entitlement check in OpenHD is separate from packet encryption.
