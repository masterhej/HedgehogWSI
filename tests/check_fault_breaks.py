#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check fault patches, optionally proving that their targeted tests detect them."""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[1]
BREAKS = ROOT / "tests/breaks"


def apply_patch(source, patch, *flags):
    # The scratch copy has no .git. Prevent Git from finding the enclosing
    # checkout and silently skipping paths outside the scratch subdirectory.
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(source.parent))
    env.pop("GIT_DIR", None)
    env.pop("GIT_WORK_TREE", None)
    subprocess.run(["git", "apply", *flags, patch], cwd=source, env=env, check=True)


def check_patches():
    targets = {}
    for patch in sorted(BREAKS.glob("*.patch")):
        header = patch.read_text(encoding="utf-8").partition("\n")[0]
        match = re.fullmatch(r"# target_test: (test_[A-Za-z0-9_]+)", header)
        if not match:
            raise ValueError(f"{patch.name} requires a '# target_test: test_name' header")
        apply_patch(ROOT, patch, "--check")
        targets[patch] = match[1]
        print(f"{patch.name} applies ({match[1]})", flush=True)
    if not targets:
        raise ValueError("No patches found in tests/breaks")
    return targets


def run_test(source, env, preset, target, broken=False):
    command = ["ctest", "--preset", preset, "-R", f"^{target}$", "--no-tests=error",
               "--output-on-failure", "--timeout", "60"]
    if not broken:
        subprocess.run(command, cwd=source, env=env, check=True)
        return

    # A build error, missing test, crash or timeout is not a detected fault.
    report = source / "build/fault-result.xml"
    report.parent.mkdir(parents=True, exist_ok=True)
    for _ in range(2):
        report.unlink(missing_ok=True)
        result = subprocess.run([*command, "--output-junit", report], cwd=source, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        cases = ET.parse(report).findall("testcase") if report.is_file() else []
        assertion_failed = "check failed:" in result.stdout or "FAIL " in result.stdout
        if (result.returncode != 8 or len(cases) != 1 or cases[0].get("name") != target
                or cases[0].find("failure") is None or not assertion_failed):
            raise RuntimeError(f"Expected a failing assertion in {target}\n{result.stdout}")


def verify_fail(targets, preset, work_dir):
    work = (ROOT / work_dir).resolve()
    if (ROOT / "build").resolve() not in work.parents:
        raise ValueError("--work-dir must be a subdirectory of the project build directory")
    work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=work, prefix="run-") as scratch:
        source = Path(scratch) / "source"
        ignore = shutil.ignore_patterns(".*", "build", "out", "upstream", "__pycache__", "CMakeUserPresets.json")
        shutil.copytree(ROOT, source, ignore=ignore, symlinks=True)
        env = dict(os.environ, TMPDIR=scratch, TMP=scratch, TEMP=scratch,
                   SDL_VIDEO_DRIVER="offscreen", SDL_VIDEODRIVER="offscreen", SDL_AUDIO_DRIVER="dummy")
        subprocess.run(["cmake", "--preset", preset], cwd=source, env=env, check=True)
        build = ["cmake", "--build", "--preset", preset, "--target"]
        tests = sorted(set(targets.values()))
        subprocess.run([*build, *tests], cwd=source, env=env, check=True)
        for test in tests:
            run_test(source, env, preset, test)
        for patch, test in targets.items():
            print(f"Injecting {patch.name}", flush=True)
            apply_patch(source, patch)
            subprocess.run([*build, test], cwd=source, env=env, check=True)
            run_test(source, env, preset, test, broken=True)
            print(f"{test} detected {patch.name} twice", flush=True)
            apply_patch(source, patch, "--reverse")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check-only", action="store_true", help="check headers and applicability (default)")
    mode.add_argument("--verify-fail", action="store_true", help="also build and exercise each fault")
    parser.add_argument("--preset", default="sdk-only")
    parser.add_argument("--work-dir", type=Path, default=Path("build/fault-breaks-check"))
    args = parser.parse_args()
    try:
        targets = check_patches()
        if args.verify_fail:
            verify_fail(targets, args.preset, args.work_dir)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError, ET.ParseError) as error:
        print(f"Fault check failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
