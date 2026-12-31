#!/usr/bin/env python3
"""Black-box replay checks for hft_replay.

Run with Python 3.8 or later. Pass the path to an already built hft_replay.
Only synthetic CSV files are used. Exit 1 means a regression was observed.
"""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("executable", type=Path, help="Path to hft_replay")
    args = cli.parse_args()
    binary = args.executable.resolve()
    if not binary.is_file():
        cli.error(f"Cannot find {binary}")

    # The second submission improves the best ask from 101 to 100.
    a = "34200,1,41,10,101,-1\n"
    b = "34201,1,42,7,100,-1\n"
    first = "101,10,-9999999999,0\n"
    second = "100,7,-9999999999,0\n"
    correct = first + second
    malformed = a + "bad row\n" + b
    cases = []

    def check(name, mode, msg, book, code, pattern=None, flags=()):
        cases.append((name, mode, msg, book, code, pattern, flags))

    # Control cases catch binaries that always succeed or always fail.
    check("correct best ask", "reconstruct", a + b, correct, 0)
    check("wrong visible size", "reconstruct", a + b, first + "100,8,-9999999999,0\n", 1)
    check("extra snapshot", "reconstruct", a, correct, 1)
    check("valid differential input", "differential", a + b, correct, 0)
    check("stale best ask", "reconstruct", a + b, first + first, 1)
    check("missing snapshot", "reconstruct", a + b, first, 1)
    check("malformed message after valid prefix", "differential", malformed, correct, 1)
    check("malformed message followed by valid row", "reconstruct", malformed, first, 1)
    check("malformed message in manifest", "manifest", malformed, first, 1)
    check("malformed snapshot in manifest", "manifest", a, first + "bad row\n", 1)
    check("quantity exceeds uint32", "reconstruct",
          "34200,1,41,4294967297,101,-1\n", "101,1,-9999999999,0\n", 1)
    check("nonnumeric timestamp suffix", "reconstruct",
          "34200.123456789x,1,41,10,101,-1\n", first, 1)
    check("limit counts processed rows", "differential", a + b, correct, 0,
          r"messages:\s*1\s*->\s*commands:\s*1\b", ("--limit", "1"))
    # Trigger the diagnostic with a pre-existing bid. Row two only reduces
    # the ask by four. Its volume changes from 10 to 6, as expected.
    for kind, label in [(2, "reduction"), (4, "execution")]:
        check("one-step " + label, "reconstruct",
              a + f"34201,{kind},41,4,101,-1\n", "101,10,90,5\n101,6,90,5\n", 1,
              r"1 checked:\s*1 consistent,\s*0 inconsistent")

    check("zero coverage", "differential", "34200,5,0,1,100,-1\n", first, 1, "VERDICT: BLOCKED")
    check("empty data", "manifest", "", "", 1)
    check("timestamp overflow", "differential", "18446744073.709551616,1,41,10,101,-1\n", first, 1)
    check("order id overflow", "differential", "34200,1,18446744073709551616,10,101,-1\n", first, 1)
    check("extra malformed snapshot", "reconstruct", a, first + "bad row\n", 1, "line 2")
    check("full trace", "reconstruct", a + b, correct, 0, "row 2: matched", ("--full",))
    check("trade trace", "differential", a + "34201,4,41,4,101,-1\n", first, 0,
          r"fill 1 3 101 4\b", ("--trace",))
    check("bad benchmark input", "bench", malformed, correct, 1, "line 2")
    check("benchmark mismatched lengths", "bench", a + b, first, 1, "missing snapshot")
    check("zero runs", "bench", a, first, 2, "usage:", ("--runs", "0"))
    check("benchmark reports agreement", "bench", a + b, correct, 0,
          "2/2 matched", ("--runs", "1"))
    empty = "9999999999,0,-9999999999,0\n"
    first_l2 = first.rstrip() + "," + empty
    check("empty depth padding", "reconstruct", a + b, first_l2 + second.rstrip() + "," + first, 0)
    check("missing occupied second rank", "reconstruct", a + b, first_l2 + second.rstrip() + "," + empty,
          1, "rank 2 ask")
    check("stale best bid", "reconstruct", "1,1,1,2,91,1\n2,1,2,3,92,1\n",
          "9999999999,0,91,2\n" * 2, 1, "rank 1 bid")

    failed = 0
    with tempfile.TemporaryDirectory(prefix="hft-replay-checks-") as temp:
        root = Path(temp)
        m, s = root / "message.csv", root / "book.csv"
        for name, mode, msg, book, code, pattern, flags in cases:
            m.write_bytes(msg.encode("ascii"))
            s.write_bytes(book.encode("ascii"))
            try:
                result = subprocess.run(
                    [str(binary), mode, str(m), str(s), *flags], cwd=root,
                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                    encoding="utf-8", errors="replace", timeout=15, check=False)
            except (subprocess.TimeoutExpired, OSError) as exc:
                print(f"FAIL  {name}  {exc}")
                failed += 1
                continue
            passed = result.returncode == code and (
                pattern is None or re.search(pattern, result.stdout))
            if passed:
                print(f"PASS  {name}")
            else:
                failed += 1
                if result.returncode != code:
                    print(f"FAIL  {name}  expected exit {code}, got {result.returncode}")
                else:
                    print(f"FAIL  {name}  unexpected summary with exit {code}")
                if pattern:
                    print(f"      expected output matching {pattern}")
                for line in result.stdout.splitlines()[-4:]:
                    print("      " + line)
    print(f"{len(cases) - failed}/{len(cases)} checks passed, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
