"""Signal analysis for optical captures: FFT, transient detection, envelopes.

All functions take plain sample arrays plus the EFFECTIVE sample rate reported
by the device (which depends on the configured FD_TIME) — never a nominal rate.
"""

from __future__ import annotations

from dataclasses import dataclass, field

import numpy as np


@dataclass
class Spectrum:
    freqs: np.ndarray  # Hz
    amps: np.ndarray   # amplitude in ADC counts (sinusoid of amplitude A -> ~A)
    dc: float          # mean level in ADC counts


def amplitude_spectrum(samples, sample_rate_hz: float) -> Spectrum:
    """Amplitude spectrum with the DC component removed and a Hann window.

    Normalised so a sinusoid of amplitude A counts shows up as ~A at its bin.
    """
    data = np.asarray(samples, dtype=np.float64)
    if data.size < 8:
        raise ValueError("need at least 8 samples for a spectrum")
    dc = float(np.mean(data))
    window = np.hanning(data.size)
    spectrum = np.fft.rfft((data - dc) * window)
    # 2/sum(window) makes the one-sided amplitude estimate window-independent.
    amps = np.abs(spectrum) * 2.0 / np.sum(window)
    freqs = np.fft.rfftfreq(data.size, d=1.0 / sample_rate_hz)
    return Spectrum(freqs=freqs, amps=amps, dc=dc)


def subtract_baseline(spectrum: Spectrum, baseline: Spectrum | None) -> Spectrum:
    """Dark-baseline-corrected spectrum: interpolate the baseline onto the
    capture's frequency grid and subtract, clipping at zero."""
    if baseline is None:
        return spectrum
    corrected = spectrum.amps - np.interp(
        spectrum.freqs, baseline.freqs, baseline.amps, left=0.0, right=0.0
    )
    return Spectrum(freqs=spectrum.freqs, amps=np.clip(corrected, 0.0, None), dc=spectrum.dc)


def band_peak(
    spectrum: Spectrum,
    low_hz: float,
    high_hz: float,
    excluded_bins: list[tuple[float, float]] | None = None,
) -> tuple[float, float]:
    """(frequency, amplitude) of the strongest component inside [low, high],
    skipping any excluded (untrusted) frequency intervals."""
    mask = (spectrum.freqs >= low_hz) & (spectrum.freqs <= high_hz)
    for lo, hi in excluded_bins or []:
        mask &= ~((spectrum.freqs >= lo) & (spectrum.freqs <= hi))
    if not np.any(mask):
        return (0.0, 0.0)
    amps = np.where(mask, spectrum.amps, 0.0)
    index = int(np.argmax(amps))
    return (float(spectrum.freqs[index]), float(amps[index]))


def modulation_depth(amplitude: float, dc: float) -> float:
    """Peak amplitude relative to the DC light level."""
    return amplitude / dc if dc > 0 else float("inf")


def dominant_peaks(
    spectrum: Spectrum,
    count: int = 5,
    min_freq_hz: float = 5.0,
    min_separation_hz: float = 2.0,
) -> list[tuple[float, float]]:
    """Strongest non-DC components for the report, greedily separated."""
    mask = spectrum.freqs >= min_freq_hz
    freqs = spectrum.freqs[mask]
    amps = spectrum.amps[mask].copy()
    peaks: list[tuple[float, float]] = []
    for _ in range(count):
        if amps.size == 0 or np.max(amps) <= 0:
            break
        index = int(np.argmax(amps))
        peaks.append((float(freqs[index]), float(amps[index])))
        suppress = np.abs(freqs - freqs[index]) < min_separation_hz
        amps[suppress] = 0.0
    return peaks


def detect_flashes(samples, sigma: int, min_delta: int) -> list[int]:
    """Host-side mirror of the device's transient detector (fd_capture.cpp):
    EMA mean / EMA absolute deviation (alpha = 1/16), warm-up of 16 samples,
    consecutive outliers collapse to one event. Returns event start indices."""
    events: list[int] = []
    ema_mean16 = 0
    ema_dev16 = 0
    in_flash = False
    for i, raw in enumerate(np.asarray(samples, dtype=np.int64)):
        value = int(raw)
        if i == 0:
            ema_mean16 = value << 4
        mean = ema_mean16 >> 4
        deviation = abs(value - mean)
        if i + 1 > 16:
            threshold = max(sigma * (ema_dev16 >> 4), min_delta)
            if deviation > threshold:
                if not in_flash:
                    events.append(i)
                    in_flash = True
            else:
                in_flash = False
        ema_mean16 = ema_mean16 - (ema_mean16 >> 4) + value
        ema_dev16 = ema_dev16 - (ema_dev16 >> 4) + deviation
    return events


def envelope(samples, sample_rate_hz: float, window_s: float) -> np.ndarray:
    """Moving-average envelope used for fade smoothness checks."""
    data = np.asarray(samples, dtype=np.float64)
    window = max(1, int(round(window_s * sample_rate_hz)))
    kernel = np.ones(window) / window
    return np.convolve(data, kernel, mode="valid")


@dataclass
class FadeCheck:
    monotonic: bool
    worst_dip: float        # largest local decrease, fraction of the fade range
    max_step: float         # largest rise across one window length, fraction of the range
    range_counts: float
    violations: list[int] = field(default_factory=list)


def check_fade_envelope(
    env: np.ndarray,
    dip_tolerance: float,
    max_step_fraction: float,
    window: int = 1,
    expected_rise_fraction: float = 0.0,
) -> FadeCheck:
    """Check that a fade envelope rises monotonically (within tolerance) and
    without step discontinuities.

    A step is measured as the rise across one smoothing-window length (a hard
    step passes through the moving average within one window, while a clean
    fade only gains expected_rise_fraction there). The threshold applied is
    max_step_fraction + expected_rise_fraction.
    """
    span = float(np.max(env) - np.min(env))
    if span <= 0:
        return FadeCheck(monotonic=False, worst_dip=0.0, max_step=0.0, range_counts=span)
    window = max(1, min(window, env.size - 1))
    # Largest cumulative decrease from a running maximum (drawdown).
    running_max = np.maximum.accumulate(env)
    drawdown = float(np.max(running_max - env))
    worst_dip = drawdown / span
    max_step = float(np.max(env[window:] - env[:-window])) / span
    violations = list(np.nonzero((running_max - env) / span > dip_tolerance)[0][:10])
    step_limit = max_step_fraction + expected_rise_fraction
    return FadeCheck(
        monotonic=worst_dip <= dip_tolerance and max_step <= step_limit,
        worst_dip=worst_dip,
        max_step=max_step,
        range_counts=span,
        violations=[int(v) for v in violations],
    )


def mains_bins(
    spectrum: Spectrum,
    frequencies_hz: list[float],
    half_width_hz: float,
) -> dict[float, float]:
    """Peak amplitude inside each mains-frequency bin of the given spectrum."""
    result = {}
    for frequency in frequencies_hz:
        _, amp = band_peak(spectrum, frequency - half_width_hz, frequency + half_width_hz)
        result[frequency] = amp
    return result
