#!/usr/bin/env python3
"""Cyclomatic complexity (CCN <= 15) gate for HedgehogWSI first-party sources."""
import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PATHS = ["include", "src", "bench", "tests"]
FALLBACK_LIZARD = ROOT / ".cache" / "lint-venv" / "bin" / "lizard"


def find_lizard() -> str:
    env_lizard = os.environ.get("LIZARD_BIN")
    if env_lizard and Path(env_lizard).is_file():
        return env_lizard
    found = shutil.which("lizard")
    if found:
        return found
    if FALLBACK_LIZARD.is_file():
        return str(FALLBACK_LIZARD)
    raise SystemExit(
        "lizard executable not found in PATH, LIZARD_BIN, or .cache/lint-venv/bin/lizard"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="Enforce CCN <= 15 across HedgehogWSI.")
    parser.add_argument("--threshold", type=int, default=15)
    parser.add_argument("--report", type=Path, default=None)
    parser.add_argument("paths", nargs="*", default=DEFAULT_PATHS)
    args = parser.parse_args()

    lizard = find_lizard()
    scan_dirs = [str(ROOT / p) for p in args.paths if (ROOT / p).exists()]
    if not scan_dirs:
        print("No source directories found to scan.", file=sys.stderr)
        return 1

    cmd = [
        lizard,
        "-C", str(args.threshold),
        "-l", "cpp",
        "-l", "c",
        "-l", "objectivec",
        "-x", "./.cache/*",
        "-x", "./build/*",
        "-x", "./upstream/*",
        "-x", "*_spv.h",
    ] + [str(Path(p)) for p in args.paths if (ROOT / p).exists()]

    proc = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(
            json.dumps(
                {
                    "threshold": args.threshold,
                    "exit_code": proc.returncode,
                    "stdout": proc.stdout,
                    "stderr": proc.stderr,
                },
                indent=2,
            ),
            encoding="utf-8",
        )
    sys.stdout.write(proc.stdout)
    if proc.stderr:
        sys.stderr.write(proc.stderr)
    return proc.returncode


if __name__ == "__main__":
    raise SystemExit(main())
