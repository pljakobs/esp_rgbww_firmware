# Optical anomaly-detection bench harness

Closed-loop optical tests for the Lightinator firmware: an LED light (strip
with diffuse coating, curled up) and an AS7341 spectral sensor on the SAME
controller sit inside a cardboard dark box. The sensor sees diffuse,
integrated light. The harness drives the device's own color API and the
AS7341 extension's FD (flicker detection) raw-FIFO capture API
(`/extensions/spectrum-1/flicker_*`, see `extensions/as7341/README.md`) and
analyzes the raw samples with numpy FFTs on the host.

Raw samples are streamed over the device websocket as binary frames while the
capture runs (method `extensions.flicker_capture`), so the firmware does not
retain a 8-16 KB sample buffer. If the `websockets` package is missing or the
firmware predates streaming, the client falls back to the HTTP
`flicker_capture`/`flicker_results`/`flicker_samples` flow. Set
`LIGHTINATOR_RIG_STREAM=0` to force the HTTP path.

These tests are NOT part of default CI: the rig tests only run when
`LIGHTINATOR_RIG_HOST` is set (plus the `rig` pytest marker). The analysis
unit tests (`test_analysis_unit.py`) run anywhere numpy is available.

## Rig setup

1. Put the LED strip (connected to the controller's PWM outputs, light
   "weiß") and the AS7341 (on the controller's I2C bus) into the box.
   The sensor should face the interior, not a bare emitter.
2. Close the box. Cardboard is not fully light-tight — the suite measures a
   dark baseline first and WARNs about DC leakage; 100/120 Hz mains leakage
   bins are automatically flagged and excluded from spectral assertions.
3. Make sure the controller is reachable and the AS7341 is detected
   (`GET /extensions/spectrum-1/config` shows `"available": true`).

## First run

```sh
LIGHTINATOR_RIG_HOST=192.168.29.224 python3 -m pytest tests/optical -m rig -s
```

`-s` shows the final report table live; it is also written to
`tests/optical/last_rig_report.txt`. To drive a different virtual light than
"weiß", set `LIGHTINATOR_RIG_LIGHT` (names are matched exactly, UTF-8 aware).

Suite flow (session fixtures, in order):

1. **Startup sanity**: resolves the virtual light by NAME to its index, sets a
   known brightness and reads it back; fails with a clear error if the light
   is missing or inert.
2. **Auto-exposure**: at the brightest test duty, walks the FD gain ladder
   (high to low) and, if necessary, the FD_TIME ladder to find maximum
   headroom without saturation; at 2 % duty it verifies SNR and may select a
   separate dim-band gain. Gain(s), FD_TIME and the device-reported effective
   sample rate appear in the report header.
3. **Dark baseline**: capture with the light OFF at the final exposure
   (so no re-measurement is ever needed); measures the noise floor, warns on
   ambient DC leaks, and marks polluted mains bins untrusted.

### Sensor read-rate limit

The FD FIFO is drained over I2C from the Sming dispatch thread. At the stock
100 kHz I2C clock the drain cannot sustain the sensor's 2 kS/s rate
(FD_TIME 179): a 2 s capture overruns and reports `fifo_overflow`. Lower the
rate (FD_TIME 359 ≈ 1 kS/s, or 719 ≈ 0.5 kS/s) and/or raise the hardware
config's I2C bus frequency to 400000. 1 kS/s still resolves 100/120 Hz mains
flicker and the 20-120 Hz sweep band with plenty of margin.

Test cases:

| Test | Checks |
| --- | --- |
| `test_no_transients_across_duties` | zero flash events at 2/10/25/50/80 % duty (device counter AND host re-detection) |
| `test_spread_spectrum_gate` | SS sweep silent below the brightness gate, bounded modulation depth above it (20-120 Hz band, baseline-corrected) |
| `test_dither_smoothness` | slow 0→5 % fade: monotonic envelope, no step discontinuities |
| `test_spectral_hygiene` | reports dominant non-DC peaks with amplitudes; fails above a depth bound |

All thresholds are commented constants in `config.py`.

The spread-spectrum test toggles `hardware.pwm.spreadSpectrum` via `/config`
and restarts the controller (settings are restored afterwards); expect the
run to take several minutes.
