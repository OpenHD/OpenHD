# OpenHD 4.0 link telemetry

Deploy matching OpenHD, QOpenHD and Ascent Air builds. The standard MAVLink
envelopes use the pinned generated headers. The following payloads are
OpenHD application formats. They have no new MAVLink message IDs. Multi-byte
fields use little endian. Validate system, component 191, type, logical length
and four-byte identifier before decoding. MAVLink 2 trims trailing zeroes.

| Sender | Envelope | Type | Length | Identifier and contents |
| --- | --- | --- | --- | --- |
| Ground 100 | DATA96 | 0x57 | 56 | WVR1, local receiver statistics |
| Air 101 | DATA96 | 0x57 | 12 | WVT1, selected profile, parity, SmartLink flag, reserved byte and u32 local rejects |
| Ground 100 | DATA96 | 0x57 | 9 | WVC1, scan progress, u16 frequency in MHz, width and success |
| Ground or Air | V2_EXTENSION | 0x5753 | 194 used | WVS1, survey progress, source, u32 batch, u16 offset, u16 total and 30 triples of u16 frequency, packet count and metric |
| Independent links | DATA96 | 0x41 | 96 | OHL1, Artosyn/Ascent, Ethernet and Microhard |

WVS1 source 0 carries packet counts, 1 sampled occupancy in hundredths of
a percent and 2 Devourer survey metrics. Air may publish source 1. Zero
frequency ends a partially filled page.

WVR1 stores u32 expected, missing and FEC-recovered fragments at offsets 4,
8 and 12. Two 16-byte adapter records begin at 16 and 32. Each contains
u32 observations, video and parity counts, then profile, power, SNR and age.
Power minus 110 gives dBm, signed SNR divided by two gives dB. Zero means
unavailable. The last video profile, video age and passive flag occupy bytes
48–50. The session tag is at 52. Age units are 100 ms. Profiles 1–6 map to
MCS 0–5 at 20 MHz and 7–12 to 40 MHz. Missing divided by expected estimates
pre-FEC gaps. Ground publishes at up to 5 Hz locally. Air publishes at 2 Hz.

## Ascent and independent radios

OHL1 preserves native MCS and width values. Ascent uses adapter type 16
and flags 0x18 for a connected Artosyn radio. Ground uses the width at
offset 6 for its existing receiver policy. Wave profile limits never apply
to OHL1. The Air endpoint and Ground receiver must be upgraded together.

| Offset | Fields |
| --- | --- |
| 4 | Adapter type, flags, width, MCS, u16 MHz, u16 capacity in kbit/s |
| 12 | TX/RX bps (u32), TX/RX pps (u16), u32 write errors |
| 28 | Loss, RX MCS, i16 PHY rate, i32 RX rate in kbit/s |
| 36 | RSSI, SNR, noise, quality, i16 power, state, subtype |
| 44 | u32 received and sent counts, telemetry TX/RX bps (u32) and pps (u16) |
| 64 | Adapter present, adapter loss, two reserved bytes, u32 dropped packets |
| 72 | Video present, stream, i16 target kbit/s, u32 measured bps, injected bps, injected pps, dropped frames and incoming bps |

OpenHD no longer generates radio IDs 1211–1217, 1222–1225 or 1231.
The generic MAVLink router still forwards external traffic. No special
legacy CRC exception is applied. Camera status, battery telemetry, PARAM_EXT
and MAVLink FTP continue to use their existing formats.
