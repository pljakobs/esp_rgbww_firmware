import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_boot_health_restart_policy(tmp_path):
    library = ROOT / "Components/BootHealth"
    executable = tmp_path / "boot-health-restart-test"
    subprocess.run(
        [
            "c++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I" + str(library / "include"),
            str(library / "src/boot_health.cpp"),
            str(library / "src/crash_report.cpp"),
            str(library / "src/Arch/Host/crash_report_format.cpp"),
            str(ROOT / "tests/boot_health_restart_test.cpp"),
            "-o",
            str(executable),
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
