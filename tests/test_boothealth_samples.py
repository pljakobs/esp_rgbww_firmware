import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_boothealth_samples_compile_and_run(tmp_path):
    env = dict(os.environ)
    env["BOOTHEALTH_SAMPLE_OUT"] = str(tmp_path)
    subprocess.run(
        [
            "sh",
            str(ROOT / "Components/BootHealth/samples/run.sh"),
        ],
        check=True,
        env=env,
    )
