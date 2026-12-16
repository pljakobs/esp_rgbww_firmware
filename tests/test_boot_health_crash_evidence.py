import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_boot_health_crash_evidence_interface(tmp_path):
    executable = tmp_path / "boot-health-crash-evidence-test"
    subprocess.run(
        [
            "c++",
            "-std=c++17",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I" + str(ROOT / "include"),
            "-I" + str(ROOT / "Components/BootHealth/include"),
            str(ROOT / "tests/boot_health_crash_evidence_test.cpp"),
            "-o",
            str(executable),
        ],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
