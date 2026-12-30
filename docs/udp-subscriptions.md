# UDP outputs in OpenHD 4.0

OpenHD Ground sends primary video to `127.0.0.1:5600`, secondary video to
`127.0.0.1:5601`, audio to `127.0.0.1:5610` and MAVLink to
`127.0.0.1:14550`. Local QOpenHD needs no registration. Tools talk to
OpenHD. They do not need a connection to Wave or Devourer.

## QGroundControl

1. Attach the receiver through a Ground connection that OpenHD discovers,
   such as USB tethering. Alternatively, connect QGroundControl via MAVLink
   TCP to Ground port 5760.
2. Keep GCS heartbeats enabled. UDP discovery sends a Ground heartbeat from
   port 14551 to port 14550. A valid MAVLink GCS heartbeat back to Ground
   enables full telemetry for the discovered UDP peer. TCP already carries
   telemetry on its connection.
3. For automatic video, set Ground parameter `G_UDP_GCS` to **1** on
   system 100, component 191. Select the matching UDP video format on port
   5600 in QGroundControl. No restart is required. This setting persists.
   With **0** (default), a heartbeat only activates telemetry.

The compatibility setting applies to **any** discovered GCS that sends
`HEARTBEAT` with `MAV_TYPE_GCS` and `MAV_AUTOPILOT_INVALID` over UDP or TCP.
It requests only primary video. It cannot tell whether the viewer is open.
Turning the setting off removes heartbeat-based video requests immediately.
Explicit requests and configured addresses keep their own lifetimes.

QGroundControl [learns the UDP sender and port](https://github.com/mavlink/qgroundcontrol/blob/master/src/Comms/UDPLink.cc)
and [sends GCS heartbeats](https://github.com/mavlink/qgroundcontrol/blob/master/src/Vehicle/MultiVehicleManager.cc)
[by default](https://github.com/mavlink/qgroundcontrol/blob/master/src/Settings/Mavlink.SettingsGroup.json).
The [default UDP video port is 5600](https://github.com/mavlink/qgroundcontrol/blob/master/src/Settings/Video.SettingsGroup.json).
The bench used a MAVLink test client with this behavior. An interactive
QGroundControl session remains to be verified.

## Requesting a specific output

Send one ASCII datagram to Ground UDP port **14551**, without a newline
or terminating zero. Renew every two seconds while consuming a stream.
Stop renewing to release the port. Requests expire after five seconds.
Ground checks media expiry on its 100 ms telemetry tick. Closing the last
connection for an external address removes its routes on disconnect.

| Source | Datagram | Output |
|---|---|---|
| Local WebRTC bridge on 127.0.0.1 | `OHD-SUB 5800` | Primary video on 5800 |
| Local WebRTC bridge on 127.0.0.1 | `OHD-SUB 5801` | Secondary video on 5801 |
| Discovered external device | `OHD-SUB 5600` | Primary video on 5600 |
| Discovered external device | `OHD-SUB 5601` | Secondary video on 5601 |
| Discovered external device | `OHD-SUB 5610` | Audio on 5610 |
| Discovered UDP telemetry peer | `OHD-SUB 14550` | Full MAVLink on 14550 |

The requester cannot name a different IP or choose arbitrary ports.
Each destination IP and port receives one copy, even when several tools on
that host renew it. Each tool must keep renewing while it needs the output.
A local WebRTC bridge can request a five-second preview with this command.

```sh
printf 'OHD-SUB 5800' | nc -u -w 1 127.0.0.1 14551
```

Discovery, TCP connections and MAVLink heartbeats indicate activity.
They do not authenticate the user. Restrict Ground's client network to trusted
devices. The local UDP outputs carry decoded link payloads.

## Always-on outputs

For a passive receiver with no return path, set `nw_manual_forwarding_ips`
in the system settings and restart OpenHD. Ground sends both video streams,
audio and telemetry to these destinations. Air sends media only to explicitly
configured addresses. A telemetry connection to Air no longer starts a mirror.
For a legacy local WebRTC bridge on Ground, `nw_forward_to_localhost_58xx`
keeps both mirrors on. Leave this option off for on-demand subscriptions.
Native LTE fleet video continues to use its own negotiated route.
