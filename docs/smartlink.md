# Wave radio modes on OpenHD 4.0

Start with the [systemd profile](../systemd/README.md). Set the radio parameters
in /etc/openhd/wave.conf on each station and restart the services after changes.
The service profile validates the configuration before attaching WaveLink.

* Choose WAVE_ROLE=air, ground or passive. Only the controlling ground station
  may send feedback. A passive station cannot control SmartLink.
* Manual mode uses OPENHD_WAVE_MCS (0–5), OPENHD_WAVE_FEC (0–2) and
  WAVE_OFFSET (0 for HT20, 1 or 2 for HT40). Leave OPENHD_WAVE_MAX_KBITS
  unset. Manual mode sends no retransmissions.
* On Air, enable SmartLink with HT40, OPENHD_WAVE_MAX_KBITS=30000 and
  V_AUTO_BITRATE enabled. The ceiling may be lowered to 1000 kbit/s.
  The ceiling is a limit, not a measured throughput guarantee.
  OPENHD_WAVE_LOSS_BP=100 tolerates 1% loss. The accepted range is 0–1000
  basis points. Leave the bitrate ceiling unset on both ground roles.

Run test_wave_profile for configuration checks, test_wave_smartlink for the
controller and test_bandwidth_allocation for encoder budgeting. These tests
do not establish RF performance or end-to-end video latency.

## Runtime settings over MAVLink

Air publishes the Wave controls after a radio-capable WAVE/2 handshake.
The controls change the current session. Restarting OpenHD restores the
service profile. The existing V_AUTO_BITRATE preference remains persistent.

| Parameter | Meaning |
| --- | --- |
| WAVE_MCS | Manual MCS or SmartLink ceiling, 0–5 |
| WAVE_FEC | Manual parity count, 0–2. Adaptive parity takes precedence while SmartLink runs |
| WAVE_MAX_KBITS | SmartLink ceiling from 1000 kbit/s up to the Air profile limit |
| WAVE_LOSS_BP | SmartLink pre-FEC loss tolerance in basis points, 0–1000 |
| WAVE_SMART | SmartLink enabled in the last Wave acknowledgement |
| WAVE_CUR_MCS, WAVE_CUR_BW, WAVE_CUR_FEC | Acknowledged MCS, width in MHz and parity count |
| WAVE_CHANNEL, WAVE_PWR_IDX | Local service configuration on either station, read-only |

The two SmartLink tuning parameters appear only when the Air service has
a bitrate ceiling. V_AUTO_BITRATE switches that profile between automatic
and manual operation. SmartLink may use a lower MCS than WAVE_MCS. A manual
FEC change during automatic operation takes effect on return to manual mode.

Parameter acceptance confirms the local setting. The existing 100 ms control
loop forwards changes asynchronously. WAVE_CUR_* reports the service reply,
which does not establish over-the-air delivery. Channel, physical sideband and
power changes still require service configuration and a coordinated restart.
