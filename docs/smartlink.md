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
