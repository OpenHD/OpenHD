# SmartLink range and loss control

Update **Air and Ground together**. On Ground, enable Fast video repair
(`WB_FAST_REPAIR`) and Auto MCS, width and FEC (`WB_AUTO_RATE`). Air needs
automatic video bitrate and a card with variable MCS. Start at 20 or 40 MHz.
RC control of width or MCS, FHSS and adaptive channel selection take priority.
Air keeps the manual profile until the first valid automatic report.

## What to expect

| Observation | Air response |
| --- | --- |
| RSSI or SNR falls below the current threshold | Increase protection immediately. Defer a single-metric dip for one report only on an established, lossless link. A second dip within three reports, joint fade or packet loss bypasses the filter. |
| Two distinct repair requests within 750 ms | Keep at least 30% parity for three seconds and pause upward steps. |
| At least 12% pre-FEC loss in a usable window | Drop up to two MCS steps, or further if RF requires it. Use 40% parity. |
| At least 4% loss in two of three windows | Step down one MCS after settling. Sustained 2% loss can also trigger a step near the RF limit. |
| Repeated primary TX backlog or dropped frames | Reduce the primary camera target and pause upward steps. The other camera retains its allocation. |
| Feedback silent for 1.5 seconds after opt-in | Hold MCS 0 and 40% FEC. Request 20 MHz and retry if the retune fails. |
| Three fresh, strong, lossless reports during recovery | At normal cadence the first increase takes about 600 ms. A recently proven profile can recover several steps at once. |
| Ordinary increase | Require 12 qualifying reports out of 15, the most recent two good and no more than 0.5% aggregate packet loss. Keep failed-rate retry timers. |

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

Air requires 3 dB more for 40 MHz and another 3 dB for an ordinary
upward step. A declining trend in either measurement can veto an increase.
A changing signal at startup needs 45 reports for the ordinary trend test.
Widening requires support at both ends, 15 consecutive reports with both RF
measurements and sufficient margin at the current MCS, including at least
13 good reports. Failed width probes wait 15, 30 and up to 60 seconds.
Fallback holds off widening for eight seconds after feedback returns,
respecting any longer retry timer.

### Returning from a fade

Recovery starts at MCS 0 or 1 or after a downshift. Three fresh reports
140–325 ms apart with zero loss and at least 6 dB extra margin on both
metrics allow one step. The fast path rejects bursts, pressure, sparse
reports and recent dips greater than 1 dB. Ten healthy reports establish
a proven profile for 15 seconds. With 9 dB extra margin across all three
reports, Air may jump up to one step below the proven MCS at the same or a
narrower width. A jump consumes the evidence. Failed profiles still have a
5–20 second cooldown. Reception time, retuning, encoder response and the
OSD refresh interval affect what the pilot sees.

### Primary video queue

Air samples occupied FIFO entries just before each primary picture arrives.
A PI controller adjusts the primary encoder cap around a target of 0.22
queued blocks with a ±0.06 deadband. It normally samples every 200 ms
and needs at least three pictures. Two busy windows trigger a decrease.
Two drops in three seconds trigger an immediate 10% cut down to a 2 Mbit/s
floor for this cap. Lower link budgets still take precedence. After 600 ms
without drops and with healthy feedback, a drained queue can start raising
the cap. Each PI change is bounded by 12% and 3 Mbit/s. A repeat overload
within 12 seconds reduces growth near that rate for ten seconds. Stale
observations reset the integral. Manual mode clears the controller.

## Diagnose an unexpected change

Tap the primary video bitrate widget in QOpenHD. The main value is Ground
RX including FEC, or Air injected bitrate when Ground data is unavailable.
Compare the Smart Link state, post-FEC video budget before allocation, CAM1
limit, encoder target, measured encoder rate and injected rate. A low
measured rate with a high target can reflect scene content or the encoder.
Only a binding queue cap is labelled TX queue. The new rows disappear after
three seconds without diagnostics. Older clients ignore them.

The primary Air FEC performance message carries version 1 in dummy0,
Smart Link state in the low byte of dummy1, allocation limit in its high
byte and the video budget in kbit/s in dummy2. Manual mode and legacy Air
send zero. The dialect, packet size and feedback cadence are unchanged.

Look for `SmartLink TX queue cap` in debug logs and `Video auto rate` in the Air log. Entries show the selected mode,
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
