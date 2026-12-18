import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_boothealth_library_host_suite(tmp_path):
    executable = tmp_path / "boothealth-library-test"
    subprocess.run(
        [
            "c++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I" + str(ROOT / "Components/BootHealth/include"),
            str(ROOT / "Components/BootHealth/src/boot_health.cpp"),
            str(ROOT / "Components/BootHealth/src/crash_report.cpp"),
            str(ROOT / "Components/BootHealth/src/Arch/Host/crash_report_format.cpp"),
            str(ROOT / "Components/BootHealth/src/Arch/Host/crash_evidence_store.cpp"),
            str(ROOT / "Components/BootHealth/src/Arch/Host/boot_state_store.cpp"),
            str(ROOT / "Components/BootHealth/tests/boot_health_test.cpp"),
            "-o",
            str(executable),
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
