"""Rig calibration: dark baseline and automatic FD exposure selection.

The exposure search is fully automatic and covers both FD_GAIN and FD_TIME
(the FD integration time, which also sets the sample period). The pure
selection logic lives in choose_exposure() so it can be unit-tested without
hardware; the rig entry points wrap it with real captures.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Callable

from . import analysis, config

def full_scale(fd_time: int) -> int:
    """True full scale of FDATA for a given FD integration time.

    FDATA is a digital counter of FD clock cycles (2.78 us each) inside the
    integration window, so it saturates at exactly ``FD_TIME + 1`` counts
    regardless of gain. The 16-bit register width is *not* the full scale;
    using 65535 made auto-exposure think a clipped capture still had room.
    """
    return max(0, int(fd_time)) + 1


@dataclass
class ExposureProbe:
    """What a short probe capture tells us about one (duty, gain, fd_time)."""
    saturated: bool
    max_value: int
    mean: float
    full_scale: int


@dataclass
class Exposure:
    """Chosen FD exposure: a fixed FD_TIME and one gain per duty bucket.

    FDATA is a wrap-around counter scaled by FD_TIME: a single gain cannot
    cover the 2%..100% brightness range, and a too-high gain does not clip
    cleanly but folds back (reads *lower* than a smaller gain). ``gains`` is
    a sorted list of (max_duty_percent, gain); a duty uses the first bucket
    whose bound is >= that duty.
    """
    gains: list[tuple[float, int]]
    fd_time: int
    sample_rate_hz: float = 0.0
    notes: list[str] = field(default_factory=list)

    def gain_for_duty(self, duty_percent: float) -> int:
        for max_duty, gain in self.gains:
            if duty_percent <= max_duty:
                return gain
        return self.gains[-1][1]

    @property
    def gain_bright(self) -> int:
        """Gain for the brightest calibrated duty (used for dark baseline)."""
        return self.gains[-1][1]

    @property
    def gain_dim(self) -> int:
        """Gain for the dimmest calibrated duty."""
        return self.gains[0][1]

    @property
    def split(self) -> bool:
        return len({gain for _, gain in self.gains}) > 1


def probe_ok(probe: ExposureProbe, max_peak_fraction: float) -> bool:
    return not probe.saturated and probe.max_value <= max_peak_fraction * probe.full_scale


def _gain_schedule(
    probe: Callable[[float, int, int], ExposureProbe],
    duties: list[float],
    gains: list[int],
    fd_time: int,
    max_peak_fraction: float,
) -> list[tuple[float, int]] | None:
    """Highest safe gain per duty, walking the gain ladder upwards.

    Stops at the first gain that saturates, exceeds the headroom, or reads no
    higher than the previous gain. That last condition is essential: above a
    duty-dependent gain the FDATA counter wraps, so ``g+1`` can read lower
    than ``g`` and would silently corrupt the measurement.
    """
    schedule: list[tuple[float, int]] = []
    for duty in duties:
        best: int | None = None
        previous_mean: float | None = None
        for gain in sorted(gains):
            result = probe(duty, gain, fd_time)
            if not probe_ok(result, max_peak_fraction):
                break
            if previous_mean is not None and result.mean <= previous_mean:
                break
            best = gain
            previous_mean = result.mean
        if best is None:
            return None
        schedule.append((duty, best))
    return schedule


def choose_exposure(
    probe: Callable[[float, int, int], ExposureProbe],
    gains: list[int] = config.EXPOSURE_GAIN_LADDER,
    fd_times: list[int] = config.EXPOSURE_FD_TIME_LADDER,
    duties: list[float] = config.EXPOSURE_DUTIES,
    max_peak_fraction: float = config.EXPOSURE_MAX_PEAK_FRACTION,
    min_dim_mean: float = config.EXPOSURE_MIN_DIM_MEAN,
) -> Exposure:
    """Pick FD_TIME and a per-duty FD_GAIN schedule automatically.

    For each calibration duty, walk the gain ladder up to the highest gain
    that still has headroom and a monotonic response, then store it as the
    gain for all duties up to that point. If even gain 0 saturates at the
    brightest duty, the next FD_TIME is tried (a real FDATA counter scales
    with the window, so this rarely helps; it supports fixed-ceiling sensors).
    """
    notes: list[str] = []
    ordered_duties = sorted(set(duties))
    chosen_fd_time: int | None = None
    schedule: list[tuple[float, int]] | None = None
    for fd_time in fd_times:
        schedule = _gain_schedule(probe, ordered_duties, gains, fd_time, max_peak_fraction)
        if schedule is not None:
            chosen_fd_time = fd_time
            break
        notes.append(
            f"fd_time={fd_time}: even gain {min(gains)} saturates at "
            f"{ordered_duties[-1]}% duty"
        )
    if chosen_fd_time is None or schedule is None:
        raise RuntimeError(
            "auto-exposure failed: sensor saturates at the brightest duty even at "
            f"gain {min(gains)} and fd_time {fd_times[-1]}"
        )

    dim_duty = ordered_duties[0]
    dim_gain = schedule[0][1]
    dim_mean = probe(dim_duty, dim_gain, chosen_fd_time).mean
    if dim_mean < min_dim_mean:
        notes.append(
            f"dim duty {dim_duty}%: mean {dim_mean:.1f} below target "
            f"{min_dim_mean} even at the highest safe gain {dim_gain}; "
            "dim-band SNR is degraded"
        )
    if len({gain for _, gain in schedule}) > 1:
        notes.append(
            "per-duty gain schedule: "
            + ", ".join(f"<={duty:g}%:g{gain}" for duty, gain in schedule)
        )
    return Exposure(gains=schedule, fd_time=chosen_fd_time, notes=notes)


@dataclass
class DarkBaseline:
    fd_time: int
    gain: int
    sample_rate_hz: float
    mean: float
    stddev: float
    spectrum: analysis.Spectrum
    # Frequency intervals (lo, hi) polluted by ambient leakage (mains flicker
    # through the cardboard): excluded from later spectral assertions.
    untrusted_bins: list[tuple[float, float]] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)


def measure_dark_baseline(client, gain: int, fd_time: int) -> DarkBaseline:
    """Capture with the light OFF: noise floor, ambient DC leak and mains bins."""
    client.light_off()
    client.wait_brightness(0.0)
    import time

    time.sleep(1.0)  # allow the LED driver and sensor to settle in the dark
    capture = client.capture(config.DARK_BASELINE_MS, gain, fd_time)
    spectrum = analysis.amplitude_spectrum(capture.samples, capture.sample_rate_hz)
    warnings: list[str] = []
    untrusted: list[tuple[float, float]] = []
    if capture.stats["mean"] > config.DARK_LEAK_WARN_COUNTS:
        warnings.append(
            f"dark DC level {capture.stats['mean']:.1f} counts exceeds "
            f"{config.DARK_LEAK_WARN_COUNTS}: the box leaks ambient light"
        )
    for frequency, amp in analysis.mains_bins(
        spectrum, config.MAINS_FREQUENCIES_HZ, config.MAINS_BIN_HALF_WIDTH_HZ
    ).items():
        if amp > config.DARK_MAINS_WARN_COUNTS:
            untrusted.append(
                (frequency - config.MAINS_BIN_HALF_WIDTH_HZ, frequency + config.MAINS_BIN_HALF_WIDTH_HZ)
            )
            warnings.append(
                f"mains flicker leakage at {frequency:.0f} Hz "
                f"({amp:.1f} counts in the dark): bin marked untrusted"
            )
    return DarkBaseline(
        fd_time=capture.fd_time,
        gain=capture.gain,
        sample_rate_hz=capture.sample_rate_hz,
        mean=capture.stats["mean"],
        stddev=capture.stats["stddev"],
        spectrum=spectrum,
        untrusted_bins=untrusted,
        warnings=warnings,
    )


def rig_probe(client) -> Callable[[float, int, int], ExposureProbe]:
    """Probe function for choose_exposure backed by real short captures."""
    import time

    def probe(duty_percent: float, gain: int, fd_time: int) -> ExposureProbe:
        client.set_brightness(duty_percent, transition_ms=0)
        client.wait_brightness(duty_percent)
        time.sleep(0.5)
        capture = client.capture(
            config.CAPTURE_MS_CALIBRATION, gain, fd_time, fetch_raw=False
        )
        return ExposureProbe(
            saturated=bool(capture.stats["saturated"]),
            max_value=int(capture.stats["max"]),
            mean=float(capture.stats["mean"]),
            full_scale=full_scale(capture.fd_time),
        )

    return probe
