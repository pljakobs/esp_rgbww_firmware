"""Fixtures for the optical rig harness.

Rig tests only run when LIGHTINATOR_RIG_HOST is set (they need the physical
dark-box rig); the analysis unit tests always run when numpy is available.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from . import config


# NOTE: the hook parameter must be named "config" (pytest hookspec); it shadows
# the harness config module inside these two functions only.
def pytest_configure(config):
    config.addinivalue_line(
        "markers", "rig: needs the physical dark-box rig (set LIGHTINATOR_RIG_HOST)"
    )


def pytest_collection_modifyitems(items):
    from . import config as harness_config

    if harness_config.RIG_HOST:
        return
    skip = pytest.mark.skip(reason="LIGHTINATOR_RIG_HOST is not set: no physical rig available")
    for item in items:
        if "rig" in item.keywords:
            item.add_marker(skip)


@pytest.fixture(scope="session")
def rig_report():
    from .report import RigReport

    report = RigReport()
    yield report
    text = report.render()
    print(text)
    out = Path(__file__).parent / "last_rig_report.txt"
    out.write_text(text + "\n", encoding="utf-8")
    print(f"(report written to {out})")


@pytest.fixture(scope="session")
def client(rig_report):
    """Connected client with the target virtual light resolved and verified."""
    from .client import LightinatorClient, RigError

    assert config.RIG_HOST, "rig fixtures require LIGHTINATOR_RIG_HOST"
    rig = LightinatorClient(config.RIG_HOST)
    if not rig.ping():
        raise RigError(f"rig controller {config.RIG_HOST} does not answer /ping")
    # Startup sanity check: the named light must exist and be controllable.
    rig.resolve_light(config.RIG_LIGHT_NAME)
    rig.sanity_check_light()
    rig_report.header["rig"] = rig.base_url
    rig_report.header["light"] = f"{rig.light_name!r} (index {rig.light_index}, id {rig.light_id})"
    yield rig
    try:
        rig.light_off()
    except RigError:
        pass


@pytest.fixture(scope="session")
def exposure(client, rig_report):
    """Automatic FD exposure (gain + integration time) for the whole run."""
    from . import calibration

    chosen = calibration.choose_exposure(calibration.rig_probe(client))
    client.light_off()
    # The effective sample rate comes from the device, never guessed.
    started = client.start_capture(100, chosen.gain_for_duty(config.BRIGHTEST_DUTY), chosen.fd_time)
    chosen.sample_rate_hz = float(started["sample_rate_hz"])
    client.wait_capture(100)
    rig_report.header["fd_gain schedule"] = (
        ", ".join(f"<={duty:g}%:g{gain}" for duty, gain in chosen.gains)
    )
    rig_report.header["fd_time"] = chosen.fd_time
    rig_report.header["sample_rate_hz"] = f"{chosen.sample_rate_hz:.1f}"
    for note in chosen.notes:
        rig_report.warn("auto-exposure", note)
    return chosen


@pytest.fixture(scope="session")
def dark_baseline(client, exposure, rig_report):
    """Dark noise floor + ambient leakage, measured at the chosen exposure."""
    from . import calibration

    baseline = calibration.measure_dark_baseline(
        client, exposure.gain_for_duty(config.HYGIENE_DUTY), exposure.fd_time
    )
    rig_report.header["dark mean / stddev"] = f"{baseline.mean:.1f} / {baseline.stddev:.1f} counts"
    for warning in baseline.warnings:
        rig_report.warn("dark baseline", warning)
    rig_report.info(
        "dark baseline",
        "untrusted bins",
        baseline.untrusted_bins if baseline.untrusted_bins else "none",
    )
    return baseline
