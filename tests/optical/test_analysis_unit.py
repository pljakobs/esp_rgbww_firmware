"""Hardware-free unit tests for the optical analysis and calibration logic.

Synthetic signals (clean DC, injected flash, 50 Hz ripple, ramps) validate the
numpy analysis and the auto-exposure selection without the physical rig.
"""

from __future__ import annotations

import pytest

np = pytest.importorskip("numpy")

from . import analysis, calibration, config

FS = 1998.0  # effective sample rate for FD_TIME=179 (500 us period)


def _dc(level: float, seconds: float = 2.0, noise: float = 0.0, seed: int = 7):
    rng = np.random.default_rng(seed)
    n = int(FS * seconds)
    return level + noise * rng.standard_normal(n)


def test_clean_dc_has_no_flashes_and_no_peaks():
    samples = _dc(1000.0, noise=2.0)
    assert analysis.detect_flashes(samples, config.FLASH_SIGMA, config.FLASH_MIN_DELTA) == []
    spectrum = analysis.amplitude_spectrum(samples, FS)
    _, amp = analysis.band_peak(spectrum, 10.0, 500.0)
    assert amp < 1.0  # noise floor only
    assert abs(spectrum.dc - 1000.0) < 1.0


def test_injected_flash_is_detected_once():
    samples = _dc(1000.0, noise=2.0)
    samples[800] += 2000.0  # one PWM-glitch-like single-sample flash
    events = analysis.detect_flashes(samples, config.FLASH_SIGMA, config.FLASH_MIN_DELTA)
    assert events == [800]


def test_multi_sample_flash_counts_as_one_event():
    samples = _dc(1000.0, noise=2.0)
    samples[900:903] += 2000.0
    events = analysis.detect_flashes(samples, config.FLASH_SIGMA, config.FLASH_MIN_DELTA)
    assert events == [900]


def test_50hz_ripple_shows_at_the_right_bin_with_right_depth():
    t = np.arange(int(FS * 2)) / FS
    dc = 2000.0
    ripple = 100.0  # amplitude counts -> 5% modulation depth
    samples = dc + ripple * np.sin(2 * np.pi * 50.0 * t)
    spectrum = analysis.amplitude_spectrum(samples, FS)
    freq, amp = analysis.band_peak(spectrum, 20.0, 120.0)
    assert abs(freq - 50.0) < 1.0
    assert abs(amp - ripple) / ripple < 0.05  # Hann-window amplitude accuracy
    assert abs(analysis.modulation_depth(amp, spectrum.dc) - 0.05) < 0.005


def test_frequency_axis_follows_the_actual_sample_rate():
    """The FFT axis must come from the device-reported rate (FD_TIME-dependent)."""
    t_slow = np.arange(2000) / 999.0  # fd_time=359 -> ~1 kS/s
    samples = 1000.0 + 50.0 * np.sin(2 * np.pi * 50.0 * t_slow)
    wrong = analysis.amplitude_spectrum(samples, FS)  # pretending 2 kS/s
    right = analysis.amplitude_spectrum(samples, 999.0)
    freq_wrong, _ = analysis.band_peak(wrong, 20.0, 240.0)
    freq_right, _ = analysis.band_peak(right, 20.0, 240.0)
    assert abs(freq_right - 50.0) < 1.0
    assert abs(freq_wrong - 100.0) < 2.0  # halving the period doubles the apparent bin


def test_baseline_subtraction_removes_leakage_peak():
    t = np.arange(int(FS * 2)) / FS
    leak = 20.0 * np.sin(2 * np.pi * 100.0 * t)  # mains leakage in the dark
    dark = analysis.amplitude_spectrum(50.0 + leak, FS)
    lit = analysis.amplitude_spectrum(2000.0 + leak, FS)
    corrected = analysis.subtract_baseline(lit, dark)
    _, amp = analysis.band_peak(corrected, 95.0, 105.0)
    assert amp < 2.0


def test_untrusted_bins_are_excluded_from_band_peak():
    t = np.arange(int(FS * 2)) / FS
    samples = 2000.0 + 30.0 * np.sin(2 * np.pi * 100.0 * t)
    spectrum = analysis.amplitude_spectrum(samples, FS)
    freq, amp = analysis.band_peak(spectrum, 20.0, 120.0, excluded_bins=[(97.0, 103.0)])
    assert not (97.0 <= freq <= 103.0)
    assert amp < 5.0


def test_mains_bins_report_dark_leakage():
    t = np.arange(int(FS * 2)) / FS
    samples = 50.0 + 10.0 * np.sin(2 * np.pi * 100.0 * t)
    spectrum = analysis.amplitude_spectrum(samples, FS)
    bins = analysis.mains_bins(spectrum, [100.0, 120.0], 3.0)
    assert bins[100.0] > config.DARK_MAINS_WARN_COUNTS
    assert bins[120.0] < config.DARK_MAINS_WARN_COUNTS


WINDOW = max(1, int(round(config.DITHER_ENVELOPE_WINDOW_S * FS)))
EXPECTED_RISE = config.DITHER_ENVELOPE_WINDOW_S / 4.0  # linear fade over a 4 s capture


def test_smooth_ramp_envelope_passes():
    n = int(FS * 4)
    samples = np.linspace(100.0, 3000.0, n) + 3.0 * np.random.default_rng(3).standard_normal(n)
    env = analysis.envelope(samples, FS, config.DITHER_ENVELOPE_WINDOW_S)
    result = analysis.check_fade_envelope(
        env, config.DITHER_MONOTONIC_TOLERANCE, config.DITHER_MAX_STEP_FRACTION,
        window=WINDOW, expected_rise_fraction=EXPECTED_RISE,
    )
    assert result.monotonic, (result.worst_dip, result.max_step)


def test_step_discontinuity_fails_the_fade_check():
    n = int(FS * 4)
    samples = np.linspace(100.0, 3000.0, n)
    samples[n // 2:] += 1500.0  # hard step mid-fade
    env = analysis.envelope(samples, FS, config.DITHER_ENVELOPE_WINDOW_S)
    result = analysis.check_fade_envelope(
        env, config.DITHER_MONOTONIC_TOLERANCE, config.DITHER_MAX_STEP_FRACTION,
        window=WINDOW, expected_rise_fraction=EXPECTED_RISE,
    )
    assert not result.monotonic
    assert result.max_step > config.DITHER_MAX_STEP_FRACTION


def test_sag_mid_fade_fails_the_monotonic_check():
    n = int(FS * 4)
    samples = np.linspace(100.0, 3000.0, n)
    samples[n // 2 : n // 2 + 400] -= 800.0  # pronounced dip
    env = analysis.envelope(samples, FS, config.DITHER_ENVELOPE_WINDOW_S)
    result = analysis.check_fade_envelope(
        env, config.DITHER_MONOTONIC_TOLERANCE, config.DITHER_MAX_STEP_FRACTION,
        window=WINDOW, expected_rise_fraction=EXPECTED_RISE,
    )
    assert not result.monotonic
    assert result.worst_dip > config.DITHER_MONOTONIC_TOLERANCE


def test_dominant_peaks_orders_and_separates():
    t = np.arange(int(FS * 2)) / FS
    samples = (
        1000.0
        + 50.0 * np.sin(2 * np.pi * 50.0 * t)
        + 20.0 * np.sin(2 * np.pi * 200.0 * t)
    )
    spectrum = analysis.amplitude_spectrum(samples, FS)
    peaks = analysis.dominant_peaks(spectrum, count=2)
    assert abs(peaks[0][0] - 50.0) < 1.0
    assert abs(peaks[1][0] - 200.0) < 1.0
    assert peaks[0][1] > peaks[1][1]


# ---------------------------------------------------------------------------
# Auto-exposure selection (pure logic, synthetic sensor model)
# ---------------------------------------------------------------------------

def _sensor_model(sensitivity: float, scale: int | None = None):
    """Probe model: mean counts = duty * gain_factor * fd_time * sensitivity.

    ``scale`` overrides the ceiling (default: the real FD_TIME+1 counter
    limit) so the fixed-ceiling fallback path can be unit-tested.
    """

    def probe(duty: float, gain: int, fd_time: int) -> calibration.ExposureProbe:
        gain_factor = 0.5 * (2 ** gain)  # AGAIN encoding: 0 -> 0.5x, 10 -> 512x
        fs = scale if scale is not None else calibration.full_scale(fd_time)
        mean = duty / 100.0 * gain_factor * fd_time * sensitivity
        peak = mean * 1.1
        return calibration.ExposureProbe(
            saturated=peak >= fs,
            max_value=int(min(peak, fs)),
            mean=min(mean, float(fs)),
            full_scale=fs,
        )

    return probe


def test_choose_exposure_picks_highest_non_saturating_gain():
    exposure = calibration.choose_exposure(_sensor_model(sensitivity=1.0))
    probe = _sensor_model(1.0)
    bright_gain = exposure.gain_for_duty(config.BRIGHTEST_DUTY)
    chosen = probe(config.BRIGHTEST_DUTY, bright_gain, exposure.fd_time)
    assert calibration.probe_ok(chosen, config.EXPOSURE_MAX_PEAK_FRACTION)
    if bright_gain < max(config.EXPOSURE_GAIN_LADDER):
        above = probe(config.BRIGHTEST_DUTY, bright_gain + 1, exposure.fd_time)
        assert not calibration.probe_ok(above, config.EXPOSURE_MAX_PEAK_FRACTION)
    assert exposure.fd_time == config.EXPOSURE_FD_TIME_LADDER[0]  # no fallback needed


def test_choose_exposure_shortens_fd_time_when_all_gains_saturate():
    # A fixed 180-count ceiling: the whole gain ladder saturates at the default
    # FD_TIME, but a shorter integration brings the bright duty back in range.
    exposure = calibration.choose_exposure(_sensor_model(sensitivity=3.0, scale=180))
    assert exposure.fd_time < config.EXPOSURE_FD_TIME_LADDER[0]
    assert exposure.notes  # records the saturation fallback


def test_choose_exposure_splits_gain_for_the_dim_band():
    # Low sensitivity: the bright duty tolerates a high gain, but at 2% the
    # mean lands below the SNR floor -> a separate dim-band gain is selected.
    probe = _sensor_model(sensitivity=0.02)
    exposure = calibration.choose_exposure(probe)
    dim = probe(config.DIMMEST_DUTY, exposure.gain_dim, exposure.fd_time)
    bright = probe(config.BRIGHTEST_DUTY, exposure.gain_bright, exposure.fd_time)
    assert calibration.probe_ok(bright, config.EXPOSURE_MAX_PEAK_FRACTION)
    assert exposure.split
    assert exposure.gain_dim > exposure.gain_bright
    assert dim.mean >= config.EXPOSURE_MIN_DIM_MEAN or exposure.notes


def test_gain_schedule_stops_before_a_wrapping_gain():
    # Above gain 3 the counter folds back (reads lower than gain 3); the
    # scheduler must not pick the wrapped gains even though they fit headroom.
    means = {0: 50.0, 1: 100.0, 2: 200.0, 3: 390.0, 4: 230.0, 5: 330.0}

    def probe(duty, gain, fd_time):
        mean = means[gain]
        return calibration.ExposureProbe(
            saturated=False, max_value=int(mean), mean=mean, full_scale=501,
        )

    schedule = calibration._gain_schedule(
        probe, [50.0], list(means), 500, config.EXPOSURE_MAX_PEAK_FRACTION
    )
    assert schedule == [(50.0, 3)]


def test_choose_exposure_raises_when_nothing_fits():
    def always_saturated(duty, gain, fd_time):
        return calibration.ExposureProbe(
            saturated=True, max_value=fd_time + 1, mean=float(fd_time + 1),
            full_scale=calibration.full_scale(fd_time),
        )

    with pytest.raises(RuntimeError, match="auto-exposure failed"):
        calibration.choose_exposure(always_saturated)


def test_gain_for_duty_uses_the_schedule():
    exposure = calibration.Exposure(gains=[(10, 7), (25, 5), (80, 4)], fd_time=179)
    assert exposure.split
    assert exposure.gain_dim == 7
    assert exposure.gain_bright == 4
    assert exposure.gain_for_duty(2) == 7
    assert exposure.gain_for_duty(10) == 7
    assert exposure.gain_for_duty(15) == 5
    assert exposure.gain_for_duty(80) == 4
    assert exposure.gain_for_duty(100) == 4
