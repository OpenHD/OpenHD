# OpenHD 4.0 telemetry

## Following a frame

The receive endpoint owns parsing and passes a batch by move to its callback. Air and Ground own the connections and decide where to send each batch. Local components borrow immutable input for the duration of a call. A component that needs to keep data after the callback must retain its own copy.

| Source | Forwarding | Local work |
| --- | --- | --- |
| Flight controller | Air sends the original batch to Ground, tethered clients and optional UART | GPS time, firmware detection and FC actions |
| Ground to Air | Omit ground heartbeats and messages addressed to Air from FC forwarding | Relay budget, SBUS, camera controls, component responses |
| Ground client or tracker | Forward nonlocal messages to Air with per-message retry counts | Ground components respond to clients and tracker |
| Air to Ground | All frames go to clients. The tracker receives its configured source, falling back to Betaflight only if absent | Ascent reports, time sync and FC observations |

The local target filter covers FTP, COMMAND_LONG, gimbal manager pitch/yaw and manual control, and extended parameter set/read/list. Unrecognized and broadcast traffic keeps its prior forwarding behavior. Ordinary parameter traffic still goes over the link. Transports use the highest requested retry count in each packet. The radio assembles RC and telemetry separately and sends RC first.

## Where to make changes

All paths below are relative to OpenHD/ohd_telemetry/src.

| Change | Entry point |
| --- | --- |
| Local filtering, retry policy and tracker source | routing/Routes.h |
| Add a message consumer or periodic publisher | Implement routing/MavlinkComponent.hpp and register with m_components.add in the appropriate role constructor |
| Registration, ADS-B lifecycle and dispatch | routing/ComponentBus.h |
| Camera and gimbal commands | internal/CameraControlComponent.cpp |
| Timing and shutdown | routing/PeriodicLoop.h and OHDTelemetry.cpp |
| Parameter callbacks | AirTelemetryParameters.cpp and GroundTelemetryParameters.cpp |
| Persistent defaults and JSON migration | AirTelemetrySettings.cpp and GroundTelemetrySettings.cpp with their headers |
| Recording | routing/TrafficLog.h and the common telemetry recorder |
| Framing, packet sizes, RC separation | mav_include.h and endpoints/LinkEndpoint.cpp |
| UART priority | internal/UartPrioritizer.cpp |

Components dispatch in registration order. The bus serializes receive, generation and response delivery with a mutex. Keep synchronous work short. Do not call back into add, configure, receive or tick from a component or its response sink. Queue long-running device work separately. ADS-B requests are atomic and applied on the next tick. The scheduler uses steady-clock deadlines at 100 ms intervals and skips missed periods. Stop wakes the wait but cannot interrupt a running callback.

## Validation

Build and run test_telemetry_core, test_fc_firmware_detector, test_statistics_contract and test_battery. The optional benchmark_telemetry target measures byte counting, packet aggregation and UART ordering together. Build in Release mode and compare the same harness across revisions. It excludes parsing, transport I/O, logging, driver queues and actual link latency.

Before deployment, test simultaneous TCP, UDP, UART and radio delivery on an Air/Ground pair. Verify camera command acknowledgements, telemetry logging toggles, ADS-B reconfiguration and shutdown under load. Rebuild all consumers of the changed C++ callback and component interfaces.
