"""Configuration constants for the optical rig harness.

All thresholds live here so a rig recalibration touches one file only.
Environment overrides:
  LIGHTINATOR_RIG_HOST   rig controller IP/hostname (required to run rig tests)
  LIGHTINATOR_RIG_LIGHT  virtual light name to drive (default "weiß")
"""

from __future__ import annotations

import os

# ---------------------------------------------------------------------------
# Rig addressing
# ---------------------------------------------------------------------------
RIG_HOST = os.environ.get("LIGHTINATOR_RIG_HOST")  # e.g. "192.168.29.224"
# The test device hosts several virtual lights; all commands go to this one.
# UTF-8 names are supported ("weiß"); resolution happens by name at startup.
RIG_LIGHT_NAME = os.environ.get("LIGHTINATOR_RIG_LIGHT", "weiß")
# Optional API password (device currently unsecured in rig setups).
RIG_PASSWORD = os.environ.get("LIGHTINATOR_RIG_PASSWORD")

HTTP_TIMEOUT_S = 10.0
# How long to retry a /color POST that the controller rejected with
# "Queue full" (its transition command queue is momentarily saturated).
COLOR_QUEUE_TIMEOUT_S = 10.0
# Stream raw FD samples over a websocket as binary frames while the capture
# runs (no 16 KB retention buffer on the device). Falls back to the HTTP
# start/result/samples flow when the websocket path is unavailable.
STREAM_SAMPLES = os.environ.get("LIGHTINATOR_RIG_STREAM", "1").lower() not in ("0", "false", "off")
# Delay after POST /system restart before polling /ping again.
RESTART_GRACE_S = 4.0
RESTART_TIMEOUT_S = 60.0

# ---------------------------------------------------------------------------
# Capture defaults (see extensions/as7341/fd_capture.h for the device bounds)
# ---------------------------------------------------------------------------
# FD_TIME=500 -> 501-step FD integration (~1.4 ms) -> ~718 S/s. The FDATA
# counter saturates at FD_TIME+1 counts, so a longer window raises both the
# ceiling and the counts proportionally; the gain, not the window, is the
# exposure control. 500 still gives >350 Hz Nyquist for the 20-120 Hz band.
FD_TIME_DEFAULT = 500
FD_GAIN_DEFAULT = 6          # AGAIN encoding: 6 = 32x
CAPTURE_MS_DEFAULT = 2000    # per-condition capture window
CAPTURE_MS_CALIBRATION = 300  # short probe captures during auto-exposure
DARK_BASELINE_MS = 2000      # dark-noise capture window

# Device-side transient detector defaults (mirrored by analysis.detect_flashes).
FLASH_SIGMA = 5              # outlier threshold in multiples of the rolling MAD
FLASH_MIN_DELTA = 64         # absolute floor in ADC counts to ignore shot noise

# ---------------------------------------------------------------------------
# Brightness test points (percent of full duty, applied as HSV v)
# ---------------------------------------------------------------------------
TEST_DUTIES = [2, 10, 25, 50, 80]
BRIGHTEST_DUTY = max(TEST_DUTIES)
DIMMEST_DUTY = min(TEST_DUTIES)

# ---------------------------------------------------------------------------
# Auto-exposure (gain + FD integration time) calibration
# ---------------------------------------------------------------------------
# Candidate FD gains probed in ascending order per duty.
EXPOSURE_GAIN_LADDER = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
# FD_TIME candidates. The FDATA ceiling scales with FD_TIME, so shortening the
# window does not buy headroom on a real sensor; the first entry is used unless
# even gain 0 saturates at the brightest duty (only a fixed-ceiling model gains
# from the fallback).
EXPOSURE_FD_TIME_LADDER = [500, 300, 179, 143, 119, 89]
# Duties (percent) for which the auto-exposure builds a gain bucket. The FDATA
# transfer curve is strongly non-linear and wraps when a gain overdrives it, so
# one gain cannot serve 2%..100%; each bucket covers everything up to its duty.
EXPOSURE_DUTIES = [2, 5, 10, 25, 50, 80, 100]
# Maximum acceptable peak as a fraction of the per-capture FDATA ceiling
# (FD_TIME+1): headroom for flashes on top of the DC level.
EXPOSURE_MAX_PEAK_FRACTION = 0.85
# Minimum mean (counts) at the dimmest duty for a usable SNR; below this a
# warning is recorded (the highest safe gain is already in use).
EXPOSURE_MIN_DIM_MEAN = 50.0
# Retained for reporting only: the lowest duty that uses the bright bucket.
EXPOSURE_SPLIT_DUTY = 25

# ---------------------------------------------------------------------------
# Dark baseline / ambient leakage
# ---------------------------------------------------------------------------
# Mean dark level above this (counts) suggests the box leaks light: WARN only.
DARK_LEAK_WARN_COUNTS = 100.0
# Mains flicker leakage check: bins around these frequencies (Hz).
MAINS_FREQUENCIES_HZ = [100.0, 120.0]
MAINS_BIN_HALF_WIDTH_HZ = 3.0
# Amplitude (counts) in a mains bin of the DARK capture above which that bin
# is marked untrusted for later spectral assertions.
DARK_MAINS_WARN_COUNTS = 5.0

# ---------------------------------------------------------------------------
# Test thresholds
# ---------------------------------------------------------------------------
# (a) No-transient check: zero flash events above the device/host detectors.
TRANSIENT_MAX_EVENTS = 0

# (b) Spread-spectrum sweep gate: the FM sweep modulates in roughly this band.
SWEEP_BAND_HZ = (20.0, 120.0)
# Below the gate the sweep must pause: any peak in the band must stay below
# this modulation depth (peak amplitude / DC mean).
SWEEP_MAX_DEPTH_BELOW_GATE = 0.005   # 0.5 %
# Above the gate the sweep runs; its visible modulation must stay bounded.
SWEEP_MAX_DEPTH_ABOVE_GATE = 0.03    # 3 %
# Duty points used for the gate check (gate default is 30 % of full duty).
SWEEP_DUTY_BELOW_GATE = 10
SWEEP_DUTY_ABOVE_GATE = 50

# (b2) ON/OFF sweep comparison: spread spectrum must not add *visible* flicker
# when it is enabled. These duties span both sides of the gate but stay above
# the dim-noise floor (2 % is too dark for a reliable spectral depth).
SWEEP_ONOFF_DUTIES = [10, 25, 50, 80]
# Enabling the sweep may raise the 20-120 Hz modulation depth by at most this
# much versus the same duty with the sweep OFF.
SWEEP_ONOFF_MAX_ADDED_DEPTH = 0.005  # 0.5 %

# (c) Dither smoothness: slow 0 -> 5 % fade.
DITHER_FADE_TARGET_PERCENT = 5
DITHER_FADE_S = 8.0
DITHER_CAPTURE_MS = 4000
DITHER_ENVELOPE_WINDOW_S = 0.05
# The smoothed envelope may locally dip by at most this fraction of its range.
DITHER_MONOTONIC_TOLERANCE = 0.03
# No single envelope step may exceed this fraction of the total fade range.
DITHER_MAX_STEP_FRACTION = 0.10

# (d) Spectral hygiene: informational peak listing, flagged above this depth.
HYGIENE_DUTY = 50
HYGIENE_MAX_DEPTH = 0.02             # 2 % modulation depth
HYGIENE_REPORT_PEAKS = 5
HYGIENE_MIN_FREQ_HZ = 5.0            # ignore the DC skirt
