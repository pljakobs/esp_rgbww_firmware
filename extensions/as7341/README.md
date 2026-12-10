# AS7341 measurement protocol

When the extension is built, the firmware probes address `0x39` on the
configured shared I2C bus and exposes these methods only while a matching,
enabled sensor is detected. The fixed instance ID is `spectrum-1`. The
separate `extension-as7341` ConfigDB contains the sensor's settings. Detection occurs at
startup and after an I2C bus reconfiguration. There is no periodic
measurement; `interval_ms` in the storage schema has no runtime behavior.

## Configuration

Authenticated `GET /extensions/spectrum-1/config` returns `extension_id`,
`available`, and the persistent settings: `enabled` (boolean),
`interval_ms` (200-3600000, reserved; does not schedule measurements),
`atime` (0-255), `astep` (0-65535), and `gain` (register index 0-10).
`POST` to the same endpoint accepts a nonempty subset of those settings,
validates and saves them, then reprobes the sensor. Unknown keys or invalid
values return 400; changes during a measurement return 409 without interrupting
it. Save failures return 500. Configuration remains accessible when the sensor
or shared I2C bus is disabled or the device is disconnected.

The webapp Sensors card exposes these settings alongside a fitted plot through
all eight visible-channel ADC measurements. Clear brightness is shown separately
for each acquisition, not as lux. Home Assistant exposes native configuration
and measurement entities; use their history graphs for trends.

## Start a measurement

Send a JSON-RPC request over `/ws` using method
`extensions.start_measurement` and params
`{"extension_id":"spectrum-1"}`. A successful response has result
`{"extension_id":"spectrum-1","valid":false}`. An integer request ID is
required so the client can receive acceptance or an error; string IDs are not
supported by the current JSON-RPC transport.

Alternatively, send `POST /extensions/<id>/start_measurement` over HTTP. An
accepted request returns HTTP 202 and the same result object as its JSON body.
The ID in the path identifies the extension; no JSON body is needed.

Acceptance atomically clears the previously valid result before returning and
starts a new measurement. If a measurement is already in progress, reject the
request with JSON-RPC error code `-32010` or HTTP 409, without changing the
current measurement or its requesting client. A missing, disabled, or
undetected extension is an error, not an accepted measurement.

## Read the result

The initiating WebSocket connection receives an
`extensions.measurement` JSON-RPC notification on success or failure, with the
result object below as `params`. No other connection is notified, including
when the start request came from HTTP. If the initiating connection disconnects,
the measurement continues and the result remains available for polling.

Poll `GET /extensions/<id>/readings` over HTTP to obtain the latest result as
the JSON body, including while measurement is in progress. A missing, disabled,
or undetected extension returns an HTTP error rather than a readings object.

```json
{
  "extension_id": "spectrum-1",
  "valid": true,
  "state": "complete",
  "error": "",
  "age_ms": 42,
  "data": {
    "f1": 100, "f2": 101, "f3": 102, "f4": 103,
    "f5": 104, "f6": 105, "f7": 106, "f8": 107,
    "clear_low": 108, "nir_low": 109,
    "clear_high": 110, "nir_high": 111,
    "atime": 29, "astep": 599, "gain": 6
  }
}
```

The result is a consistent snapshot with these states:

| State | `valid` | `error` | Meaning |
| --- | --- | --- | --- |
| `idle` | false | empty | No measurement has completed since initialization. |
| `measuring` | false | empty | An accepted measurement is in progress. |
| `complete` | true | empty | All channels were acquired successfully. |
| `error` | false | nonempty | Acquisition failed; the string describes the error. |

`data` and `age_ms` are meaningful only when `valid` is true; clients must
ignore them otherwise. The schema includes these fields even for invalid
results so ConfigDB can serialize one fixed body. `age_ms` is the elapsed
milliseconds since completion, saturated at 2147483647.
On failure, the notification carries the `error` state, not a successful
reading. A subsequent accepted start clears the error and returns to
`measuring`.

The channel values are uncalibrated 16-bit ADC counts, not lux or calibrated
spectral power. F1-F4 and F5-F8 require separate SMUX acquisitions; clear and
NIR are reported separately for the low and high acquisitions rather than
combined. `atime`, `astep`, and `gain` are the sensor register settings used
for both acquisitions. A result becomes valid only after the complete set has
been acquired successfully. The runtime checks I2C operations and applies
timeouts to SMUX and integration; failures are reported as invalid results.

## Flicker-detection raw capture

Independent of spectral measurements, the extension can run the sensor's FD
(flicker detection) engine with `FIFO_WRITE_FD` enabled: every FD integration
result (16-bit counts from the dedicated flicker photodiode on ADC5) is
written to the 128-entry on-chip FIFO, which the firmware drains over I2C into
a RAM buffer. This is intended for closed-loop optical bench tests (PWM glitch
hunting, spread-spectrum sweep verification, dither smoothness); see
`tests/optical/` for the host harness.

A capture takes exclusive ownership of the sensor: if a spectral measurement
is in flight, the capture is accepted and deferred until that measurement
completes; new spectral measurements (and configuration changes) are rejected
until the capture ends. While deferred, `flicker_results` reports `idle`.

The sensor is never power-cycled between runs, so every capture starts by
scrubbing unknown previous state. A wedged FD/SMUX engine (bench: `ENABLE`
stayed `0x51` even after writing PON-only) ignores a plain bit-clear write, so
the analog block is power-cycled (`ENABLE` 0 then PON; the PON 0 -> 1
transition performs a power-on reset). `FIFO_WRITE_FD` is then cleared, the
FIFO is flushed via `CONTROL.FIFO_CLR`, and stale `FD_STATUS` latches are
cleared. The `ENABLE` read-back must confirm FDEN/SP_EN/SMUXEN are gone before
the SMUX command is issued. FD timing/gain are programmed only after SMUX
completes, and FDEN is enabled last. Every exit path (success, timeout, stall,
I2C error, bus reconfiguration) leaves the sensor in that same scrubbed state,
so a failed capture cannot poison the next one. The spectral measurement path
performs the same power-cycle recovery when it finds FDEN/SMUXEN stuck, so the
periodic front-end reading self-heals after a wedged capture.

### Start a capture

`POST /extensions/spectrum-1/flicker_capture` with an optional JSON body:

| Field | Range | Default | Meaning |
| --- | --- | --- | --- |
| `duration_ms` | 50-4000 | 1000 | capture window; samples are capped at 8000 |
| `gain` | 0-10 | 6 | `FD_GAIN` (AGAIN encoding, 0 = 0.5x ... 10 = 512x) |
| `fd_time` | 89-2047 | 179 | FD integration steps; period = (fd_time+1) * 2.78 us |
| `flash_sigma` | 1-16 | 5 | transient threshold in multiples of the rolling deviation |
| `flash_min_delta` | 0-65535 | 64 | absolute floor (counts) for the transient threshold |

The default `fd_time` of 179 gives a ~500 us sample period (~2 kS/s). The
buffer is bounded at 8000 samples (16 KB); the firmware refuses to start when
free heap would drop below a safety floor. HTTP 202 returns the EFFECTIVE
timing, which clients must use for any spectral analysis instead of assuming
a nominal rate:

```json
{
  "extension_id": "spectrum-1", "state": "capturing",
  "duration_ms": 2000, "gain": 6, "fd_time": 179,
  "sample_period_us": 500, "sample_rate_hz": 2000.0, "planned_samples": 4000
}
```

A busy extension returns 409; invalid settings return 400; allocation or
startup failures return 500 with an error body.

### Read results

`GET /extensions/spectrum-1/flicker_results` returns the capture state
(`idle`, `configuring`, `capturing`, `complete`, `error`), the effective
settings/timing, and device-side statistics:

```json
{
  "extension_id": "spectrum-1", "state": "complete", "error": "",
  "sample_count": 4000, "duration_ms": 2000, "gain": 6, "fd_time": 179,
  "flash_sigma": 5, "flash_min_delta": 64,
  "sample_period_us": 500, "sample_rate_hz": 2000.0, "age_ms": 12,
  "stats": {
    "min": 980, "max": 1020, "mean": 1000.2, "stddev": 4.1,
    "flash_count": 0, "saturated": false, "fifo_overflow": false
  }
}
```

On failure the result additionally carries a `debug` object with the ENABLE,
FD_STATUS and FIFO_LVL register values snapshotted at the moment of the error,
e.g. `"debug": {"enable": 17, "fd_status": 0, "fifo_level": 0}`, and the error
string names the failing phase.

`flash_count` counts runs of consecutive samples deviating more than
`max(flash_sigma * rolling_deviation, flash_min_delta)` from a rolling mean
(EMA, alpha = 1/16, 16-sample warm-up). `saturated` latches the FD saturation
flag; `fifo_overflow` latches when the FIFO level reaches capacity (samples
were lost — lower the sample rate via a larger `fd_time`).

### Fetch raw samples

`GET /extensions/spectrum-1/flicker_samples?offset=0&count=256` returns a
bounded chunk of the raw buffer (at most 256 samples per request):

```json
{"extension_id": "spectrum-1", "offset": 0, "count": 256, "total": 4000,
 "samples": [1001, 999, 1002]}
```

Iterate `offset` until `offset + count == total`. Requests during a running
capture return 409. The buffer persists until the next capture, bus
reconfiguration, or settings change.
