# SmartLink range and loss control

Update **Air and Ground together**. On Ground, enable Fast video repair
(`WB_FAST_REPAIR`) and Auto MCS, width and FEC (`WB_AUTO_RATE`). Air needs
automatic video bitrate and a card with variable MCS. Start at 20 or 40 MHz.
RC control of width or MCS, FHSS and adaptive channel selection take priority.
Air keeps the manual profile until the first valid automatic report.

## What to expect

| Observation | Air response |
| --- | --- |
| RSSI or SNR falls below the current profile's threshold | Clamp MCS immediately, even when FEC can hide the loss. |
| Two distinct repair requests within 750 ms | Keep at least 30% parity for three seconds and pause upward steps. |
| At least 12% pre-FEC loss in a usable window | Drop up to two MCS steps, or further if RF requires it. Use 40% parity. |
| At least 4% loss in two of three windows | Step down one MCS after settling. Sustained 2% loss can also trigger a step near the RF limit. |
| Repeated encoder queue drops | Reduce the video budget and pause upward steps. |
| Feedback silent for 1.5 seconds after opt-in | Hold MCS 0 and 40% FEC. Request 20 MHz and retry if the retune fails. |
| Stable signal with headroom and at most 0.5% loss | Increase one MCS step after at least 15 usable reports. Retry failed rates progressively less often. |

Ground normally reports every 200 ms during video. It counts gaps in the
original video sequence before repairs. When video is sparse, Air pools short
windows. A repair request needs the sequence field, so a report carrying one
can still communicate loss but cannot carry RF measurements. Duplicate radio
reports do not renew the timer. The radio and UART packet sizes are unchanged.

The thresholds below are initial engineering values. Validate them for the
adapter, antenna placement and noise environment before relying on them.

| 20 MHz MCS | RSSI (dBm) | SNR (dB) |
| --- | ---: | ---: |
| 1 | -84 | 8 |
| 2 | -79 | 12 |
| 3 | -74 | 16 |
| 4 | -69 | 20 |
| 5 | -64 | 24 |

Air requires 3 dB more for 40 MHz and another 3 dB for an upward step.
A falling trend in either measurement can veto an increase. At startup a
changing signal needs 45 reports to establish the trend. Opening a wider
channel requires both measurements, support at both ends, and enough margin
to keep the current MCS. A failed wide link waits 15, 30, then up to 60
seconds between repeated probes.

## Diagnose an unexpected change

Look for `Video auto rate` in the Air log. Entries show the selected mode,
MCS, current width, video FEC, missing and expected packets, Ground RSSI and
SNR. The width changes asynchronously. Check the subsequent frequency
transaction to see whether it succeeded.

- A value of `-128` means the measurement is unavailable. Devourer uses
  validated primary video packets. Where per-packet noise is unavailable,
  non-Devourer cards can supply a recent same-card driver SNR.
- With just one measurement, upward recovery stops at MCS 2. With neither,
  including older loss-only Ground firmware, Air cannot step up. An older
  receiver can therefore leave Air at MCS 0 after a feedback outage.
- If the uplink is intentionally disabled, turn off automatic control while
  Ground can still send the release. When the release cannot arrive, an
  explicit Air MCS setting can leave fallback. Automatic control resumes
  when fresh automatic reports return.
- With UART feedback enabled, the UART must work in both directions. Check
  that path when the video looks healthy but the link enters fallback.

## Regression checks

The OpenHD `test_wb_auto_rate` and `test_bandwidth_allocation` targets run
under `make test`. The Linux `test_fast_repair` target in the wifibroadcast
submodule exercises packet loss, repairs, radio feedback and UART callbacks
using a local dummy link. Run it in an empty scratch directory because the
dummy link uses socket names `air` and `gnd`.

For bench validation, log a gradual attenuation sweep, a sudden fade, a
return-link interruption and a recovery at fixed power. Compare Air profile
changes with Ground loss and signal readings, frame gaps and actual applied
width. Repeat for each receiver family. Synthetic traces do not establish
usable flight range.
