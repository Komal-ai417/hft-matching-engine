#!/usr/bin/env python3
"""Exercise summary replacement, trace comparison and dashboard verdicts on synthetic data."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    scripts = Path(__file__).resolve().parents[1] / "scripts"
    env = dict(os.environ, HFT_REPLAY=str(Path(sys.argv[1]).resolve()))
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        report = root / "historical_checks_summary.txt"
        summary = ["bash", scripts / "regen_summary.sh", root, report]
        dashboard = [sys.executable, scripts / "dashboard.py", "--results", root]

        def run(args, expected=0):
            result = subprocess.run(args, cwd=root, env=env, capture_output=True,
                                    encoding="utf-8", errors="replace", timeout=30)
            if result.returncode != expected:
                raise AssertionError(f"{args} returned {result.returncode}\n{result.stdout}\n{result.stderr}")
            return result.stdout

        for symbol in ("AAPL", "MSFT"):
            for depth in (1, 5):
                stem = f"{symbol}_2012-06-21"
                directory = root / f"LOBSTER_SampleFile_{stem}_{depth}"
                directory.mkdir()
                prefix = f"{stem}_34200000_57600000"
                message = directory / f"{prefix}_message_{depth}.csv"
                book = directory / f"{prefix}_orderbook_{depth}.csv"
                message.write_text("34200,1,41,10,101,-1\n")
                # A pre-existing bid causes a legitimate reconstruction mismatch.
                book.write_text("101,10,90,5" + ",9999999999,0,-9999999999,0" * (depth - 1) + "\n")

        run(summary)
        prior = report.read_text(encoding="utf-8")
        if prior.count("VERDICT: PASS") != 4 or prior.count("VERDICT: MISMATCH") != 4:
            raise AssertionError(prior)
        run(dashboard)
        debug = ["bash", scripts / "replay_debug.sh", message]
        if "3 identical command and fill traces" not in run(debug):
            raise AssertionError("Successful feeds must also run the determinism check")
        run(debug + [book], 1)
        message.write_text("34200,5,0,10,101,-1\n")
        run(summary, 1)
        book.unlink()
        run(summary, 1)
        if report.read_text(encoding="utf-8") != prior:
            raise AssertionError("Invalid data replaced the last complete report")

        report.write_text("### valid — differential\n"
                          "messages: 1 -> commands: 1 (accepted 1, rejected 0)\nVERDICT: PASS\n"
                          "### empty — differential\n"
                          "messages: 1 -> commands: 0 (accepted 0, rejected 0)\nVERDICT: PASS\n"
                          "### missing — differential\nVERDICT: PASS\n", encoding="utf-8")
        run(dashboard, 1)
        output = (root / "dashboard.html").read_text(encoding="utf-8")
        if output.count('pill ok">PASS') != 1 or output.count('pill bad">BLOCKED') != 2:
            raise AssertionError("Missing or zero coverage was certified")


if __name__ == "__main__":
    main()
