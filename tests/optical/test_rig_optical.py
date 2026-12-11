"""Bench suite for the dark-box optical rig.

Run (with the rig assembled and reachable):

    LIGHTINATOR_RIG_HOST=192.168.29.224 python3 -m pytest tests/optical -m rig -s

The sensor sees diffuse, integrated light (LED strip curled up inside a
cardboard box, AS7341 on a side wall), so all checks operate on levels and
spectra, never on geometry. The dark baseline and the automatic exposure
calibration run once per session before the first test.
"""

from __future__ import annotations

import time

import pytest

np = pytest.importorskip("numpy")

from . import analysis, config

pytestmark = pytest.mark.rig


def _settled_capture(client, duty, exposure, duration_ms=config.CAPTURE_MS_DEFAULT):
    client.set_brightness(duty, transition_ms=0)
    client.wait_brightness(duty)
    time.sleep(0.8)  # let dithering and the sensor settle on the new level
    return client.capture(duration_ms, exposure.gain_for_duty(duty), exposure.fd_time)


def test_no_transients_across_duties(client, exposure, dark_baseline, rig_report):
    """(a) Steady output at each duty: zero flash events above threshold."""
    failures = []
    for duty in config.TEST_DUTIES:
        capture = _settled_capture(client, duty, exposure)
        device_events = capture.stats["flash_count"]
        host_events = analysis.detect_flashes(
            capture.samples, config.FLASH_SIGMA, config.FLASH_MIN_DELTA
        )
        ok = (
            device_events <= config.TRANSIENT_MAX_EVENTS
            and len(host_events) <= config.TRANSIENT_MAX_EVENTS
        )
        rig_report.record_pass(
            f"no-transient @ {duty}% duty",
            "flash events (device/host)",
            f"{device_events}/{len(host_events)}",
            f"<= {config.TRANSIENT_MAX_EVENTS}",
            ok,
        )
        if capture.stats["saturated"]:
            rig_report.warn(f"no-transient @ {duty}% duty", "sensor saturation during capture")
        if capture.stats["fifo_overflow"]:
            rig_report.warn(f"no-transient @ {duty}% duty", "FD FIFO overflow: samples lost")
        if not ok:
            failures.append((duty, device_events, host_events[:5]))
    client.light_off()
    assert not failures, f"transient flashes detected: {failures}"


def test_spread_spectrum_gate(client, exposure, dark_baseline, rig_report):
    """(b) FM sweep gating: silent below the gate, bounded depth above it."""
    original = client.get_spread_spectrum()
    gate = int(original.get("gate", 30))
    low, high = config.SWEEP_BAND_HZ
    try:
        if original.get("mode") != "ON":
            client.set_spread_spectrum(mode="ON")

        failures = []
        for duty, limit, label in (
            (config.SWEEP_DUTY_BELOW_GATE, config.SWEEP_MAX_DEPTH_BELOW_GATE, "below gate"),
            (config.SWEEP_DUTY_ABOVE_GATE, config.SWEEP_MAX_DEPTH_ABOVE_GATE, "above gate"),
        ):
            if (duty < gate) != (label == "below gate"):
                rig_report.warn(
                    f"sweep-gate {label}",
                    f"duty {duty}% is not {label.replace('gate', f'gate {gate}%')}: "
                    "adjust SWEEP_DUTY_* in config.py",
                )
            capture = _settled_capture(client, duty, exposure)
            spectrum = analysis.subtract_baseline(
                analysis.amplitude_spectrum(capture.samples, capture.sample_rate_hz),
                dark_baseline.spectrum,
            )
            freq, amp = analysis.band_peak(spectrum, low, high, dark_baseline.untrusted_bins)
            depth = analysis.modulation_depth(amp, spectrum.dc - dark_baseline.mean)
            ok = depth <= limit
            rig_report.record_pass(
                f"sweep-gate {label} ({duty}% duty)",
                f"peak {freq:.1f} Hz depth",
                f"{depth * 100:.3f}%",
                f"<= {limit * 100:.1f}%",
                ok,
            )
            if not ok:
                failures.append((label, duty, freq, depth))
        assert not failures, f"sweep modulation out of bounds: {failures}"
    finally:
        client.light_off()
        client.set_spread_spectrum(
            mode=original.get("mode"), gate=original.get("gate")
        )


def test_spread_spectrum_on_vs_off(client, exposure, dark_baseline, rig_report):
    """(b2) Enabling the sweep must not add visible flicker.

    The sweep is an EMI measure, so it must stay optically invisible: an A/B
    capture of the same duty with the sweep OFF and ON may not change the
    20-120 Hz modulation depth by more than a small floor. This also proves
    the gate keeps the sweep quiet below its duty threshold.
    """
    original = client.get_spread_spectrum()
    gate = int(original.get("gate", 30))
    low, high = config.SWEEP_BAND_HZ
    try:
        depths: dict[tuple[str, int], float] = {}
        failures = []
        for mode in ("OFF", "ON"):
            if client.get_spread_spectrum().get("mode") != mode:
                client.set_spread_spectrum(mode=mode)
            for duty in config.SWEEP_ONOFF_DUTIES:
                capture = _settled_capture(client, duty, exposure)
                spectrum = analysis.subtract_baseline(
                    analysis.amplitude_spectrum(capture.samples, capture.sample_rate_hz),
                    dark_baseline.spectrum,
                )
                freq, amp = analysis.band_peak(
                    spectrum, low, high, dark_baseline.untrusted_bins
                )
                depth = analysis.modulation_depth(amp, spectrum.dc - dark_baseline.mean)
                depths[(mode, duty)] = depth
                # Enabled, the sweep must still stay below the gate's bound:
                # strict below the threshold, looser above it.
                limit = (
                    config.SWEEP_MAX_DEPTH_BELOW_GATE
                    if duty < gate
                    else config.SWEEP_MAX_DEPTH_ABOVE_GATE
                )
                ok = depth <= limit
                rig_report.record_pass(
                    f"sweep {mode} @ {duty}% duty",
                    f"peak {freq:.1f} Hz depth",
                    f"{depth * 100:.3f}%",
                    f"<= {limit * 100:.1f}%",
                    ok,
                )
                if capture.stats["saturated"]:
                    rig_report.warn(f"sweep {mode} @ {duty}% duty", "sensor saturated")
                if not ok:
                    failures.append((mode, duty, freq, depth))

        for duty in config.SWEEP_ONOFF_DUTIES:
            added = depths[("ON", duty)] - depths[("OFF", duty)]
            ok = added <= config.SWEEP_ONOFF_MAX_ADDED_DEPTH
            rig_report.record_pass(
                f"sweep ON/OFF delta @ {duty}% duty",
                "added depth (ON - OFF)",
                f"{added * 100:+.3f}%",
                f"<= +{config.SWEEP_ONOFF_MAX_ADDED_DEPTH * 100:.1f}%",
                ok,
            )
            if not ok:
                failures.append(("delta", duty, added))
        assert not failures, f"spread-spectrum ON/OFF check failed: {failures}"
    finally:
        client.light_off()
        client.set_spread_spectrum(
            mode=original.get("mode"), gate=original.get("gate")
        )


def test_dither_smoothness(client, exposure, dark_baseline, rig_report):
    """(c) Slow 0 -> 5% fade: monotonic envelope, no step discontinuities."""
    client.set_brightness(0, transition_ms=0)
    client.wait_brightness(0.0)
    time.sleep(1.0)
    # Dim band: use the dim gain so the low end stays above the noise floor.
    gain = exposure.gain_for_duty(config.DITHER_FADE_TARGET_PERCENT)
    client.fade_brightness(0, config.DITHER_FADE_TARGET_PERCENT, int(config.DITHER_FADE_S * 1000))
    time.sleep(0.5)  # skip the very start where the envelope sits in the noise
    capture = client.capture(config.DITHER_CAPTURE_MS, gain, exposure.fd_time)
    client.light_off()

    env = analysis.envelope(
        capture.samples, capture.sample_rate_hz, config.DITHER_ENVELOPE_WINDOW_S
    )
    window = max(1, int(round(config.DITHER_ENVELOPE_WINDOW_S * capture.sample_rate_hz)))
    # A clean linear fade gains about window/capture-duration of its range per window.
    expected_rise = config.DITHER_ENVELOPE_WINDOW_S / (config.DITHER_CAPTURE_MS / 1000.0)
    result = analysis.check_fade_envelope(
        env,
        config.DITHER_MONOTONIC_TOLERANCE,
        config.DITHER_MAX_STEP_FRACTION,
        window=window,
        expected_rise_fraction=expected_rise,
    )
    rig_report.record_pass(
        "dither fade 0->5%",
        "worst envelope dip",
        f"{result.worst_dip * 100:.2f}%",
        f"<= {config.DITHER_MONOTONIC_TOLERANCE * 100:.0f}%",
        result.worst_dip <= config.DITHER_MONOTONIC_TOLERANCE,
    )
    rig_report.record_pass(
        "dither fade 0->5%",
        "max envelope step",
        f"{result.max_step * 100:.2f}%",
        f"<= {config.DITHER_MAX_STEP_FRACTION * 100:.0f}%",
        result.max_step <= config.DITHER_MAX_STEP_FRACTION,
    )
    assert result.monotonic, (
        f"fade envelope not smooth: dip {result.worst_dip:.3f}, step {result.max_step:.3f}, "
        f"first violations at {result.violations}"
    )


def test_spectral_hygiene(client, exposure, dark_baseline, rig_report):
    """(d) Report dominant non-DC peaks at a steady duty for the log."""
    capture = _settled_capture(client, config.HYGIENE_DUTY, exposure)
    client.light_off()
    spectrum = analysis.subtract_baseline(
        analysis.amplitude_spectrum(capture.samples, capture.sample_rate_hz),
        dark_baseline.spectrum,
    )
    dc = spectrum.dc - dark_baseline.mean
    peaks = analysis.dominant_peaks(
        spectrum, config.HYGIENE_REPORT_PEAKS, config.HYGIENE_MIN_FREQ_HZ
    )
    worst_depth = 0.0
    for freq, amp in peaks:
        depth = analysis.modulation_depth(amp, dc)
        untrusted = any(lo <= freq <= hi for lo, hi in dark_baseline.untrusted_bins)
        rig_report.info(
            f"spectral hygiene @ {config.HYGIENE_DUTY}%",
            f"peak {freq:.1f} Hz" + (" [untrusted bin]" if untrusted else ""),
            f"{amp:.1f} counts = {depth * 100:.3f}%",
        )
        if not untrusted:
            worst_depth = max(worst_depth, depth)
    ok = worst_depth <= config.HYGIENE_MAX_DEPTH
    rig_report.record_pass(
        f"spectral hygiene @ {config.HYGIENE_DUTY}%",
        "worst trusted peak depth",
        f"{worst_depth * 100:.3f}%",
        f"<= {config.HYGIENE_MAX_DEPTH * 100:.1f}%",
        ok,
    )
    assert ok, f"spectral peak exceeds hygiene bound: {worst_depth:.4f}"
