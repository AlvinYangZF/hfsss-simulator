#!/usr/bin/env python3
"""Portable command timeout (macOS lacks GNU coreutils `timeout`).

Usage: run_with_timeout.py <timeout_seconds> <cmd> [args...]

Exit codes:
  - command's exit status on normal completion
  - 124 if the command was killed due to timeout (GNU timeout convention)
"""

from __future__ import annotations

import subprocess
import sys


def main() -> int:
    if len(sys.argv) < 3:
        print(
            "usage: run_with_timeout.py <timeout_seconds> <cmd> [args...]",
            file=sys.stderr,
        )
        return 2

    try:
        timeout_s = float(sys.argv[1])
    except ValueError:
        print(f"invalid timeout: {sys.argv[1]!r}", file=sys.stderr)
        return 2

    if timeout_s <= 0:
        print("timeout must be > 0", file=sys.stderr)
        return 2

    cmd = sys.argv[2:]
    proc = subprocess.Popen(cmd)
    try:
        return int(proc.wait(timeout=timeout_s))
    except subprocess.TimeoutExpired:
        print(
            f"ERROR: command timed out after {timeout_s:.0f}s: {' '.join(cmd)}",
            file=sys.stderr,
        )
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        return 124


if __name__ == "__main__":
    sys.exit(main())
