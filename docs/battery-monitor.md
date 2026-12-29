# OpenHD battery monitoring

Use the OpenHD MAVLink parameter service on the air unit (system 101) or
ground unit (100). Each unit has three independent slots. Accepted changes
take effect on the next sampling cycle and persist under `batteries` in the
existing `air_settings.json` or `ground_settings.json`. No additional file or
restart is required. Old settings without this key retain the INA219 default.

Replace N with 0, 1 or 2. Each parameter is an integer.

| Parameter | Meaning | Default |
| --- | --- | --- |
| BATN_TYPE | 0 disabled, 219 INA219, 260 INA260, 3221 INA3221 | 219, 0, 0 |
| BATN_BUS | Linux I²C bus number or -1 for platform selection | -1 |
| BATN_ADDR | 7-bit address in decimal, 64–79 or 64–67 for INA3221 | 64 |
| BATN_CH | 1 for single-channel devices, 1–3 for INA3221 | 1, 2, 3 |
| BATN_SHUNT | External shunt in microohms, 1–1000000. INA260 ignores this | 100000 |

Automatic bus selection uses 3 on Radxa Zero 3W, 2 on CM3, 7 on Rock 5B,
8 on Rock 5A and 1 elsewhere. The address and model are explicit. There is
no bus scan. One address on one bus may serve multiple slots only for distinct
channels of the same INA3221.

## Setup examples

Disable affected slots with TYPE 0 before changing their mappings. Set bus,
address, channel and actual shunt first, then enable each sensor. A rejected
write leaves the previous mapping intact. Read back the parameter after each
change.

* **One INA3221 with three batteries** — Starting from defaults with address
  0x40 on the default bus and three 100 mΩ shunts, set BAT0_TYPE to 3221,
  then BAT1_TYPE and BAT2_TYPE to 3221. The default channels are already 1–3.
* **Mixed devices** — Keep the default INA219. For an INA260 at 0x41 set
  BAT1_ADDR to 65, BAT1_CH to 1 and BAT1_TYPE to 260. For channel 3 of an
  INA3221 at 0x42 with a 10 mΩ shunt, set BAT2_ADDR to 66, BAT2_SHUNT to
  10000 and BAT2_TYPE to 3221.

## Interpreting readings

Each detected slot sends MAVLink BATTERY_STATUS (147). Identify a battery by
source system, component and slot ID together. The first voltage field is the
whole pack in mV. Current is signed in centiamps. A value of -1 is reserved
for unknown, including currents rounding to -1 cA. Remaining capacity,
consumption, temperature and individual cell voltages are unknown. Out-of-range
current uses the unknown sentinel. A lost or disabled pack sends unknown
readings for one sampling interval, then stops. Receivers should also time
out stale data. Missing devices are retried on each poll.

Only ID 0 feeds the existing OpenHD power display in mV and mA. The legacy
16-bit current field uses -1 outside its range. When ID 0 is absent the
existing Ascent or Linux power-supply fallback remains available. IDs 1 and 2
never take over the primary display. Multi-pack display depends on the client.

## Driver and verification

The Linux backend requires access to the I²C device and combined I²C transfers.
It does not force ownership from kernel drivers or write sensor configuration.
It expects continuous bus and current/shunt conversion and enabled channels.
The INA219 lacks a chip ID, so the driver checks for its default 0x399F
profile. INA260 and INA3221 use TI manufacturer and die ID checks.

The C++17 OHDBattery target reads voltage and signed shunt measurements
directly for [INA219](https://www.ti.com/lit/ds/symlink/ina219.pdf) and
[INA3221](https://www.ti.com/lit/ds/symlink/ina3221.pdf). It uses the integrated
current measurement on [INA260](https://www.ti.com/lit/ds/symlink/ina260.pdf).
The telemetry adapter handles parameter validation, persistence and encoding.

Run the test_battery target to exercise simulated registers, callbacks, JSON
and MAVLink. Before deployment, compare readings against reference instruments
on each board, verify polarity, disconnect and reconnect a sensor, check the
other IDs, and verify settings after restarting OpenHD.
