#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Checks that `alcy run --profiler` writes a readable profile bundle.

The fake mode puts a small perf stand-in on PATH, so the wrapper, the
conversion, and the bundle layout are checked without depending on the
host's perf permissions. The real mode runs the host profiler and is used
on the macOS runner, where xctrace is the only way to check its export.
"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from utils import timing
from utils.paths import project_root_dir

FAKE_PERF = """#!/bin/sh
if [ "$1" = "record" ]; then
  out=""
  shift
  while [ "$#" -gt 0 ]; do
    if [ "$1" = "-o" ]; then
      out="$2"
      shift 2
      continue
    fi
    if [ "$1" = "--" ]; then
      shift
      break
    fi
    shift
  done
  printf 'fake perf data\\n' > "$out"
  exec "$@"
fi
if [ "$1" = "script" ]; then
  printf 'app 1 [000] 1.0: cycles:\\n'
  printf '        fake_leaf (/tmp/app)\\n'
  printf '        fake_main (/tmp/app)\\n'
  printf '\\n'
  exit 0
fi
exit 1
"""

MANIFEST = """[package]
name = "profileprobe"
version = "0.1.0"
license = ""

[[bin]]
name = "profileprobe"
path = "main.al"
"""

MAIN = """fn main() -> i32 {
  ret 0
}
"""

BUSY_MAIN = """fn main() -> i32 {
  mut i := 0
  while i < 100000000 {
    i = i + 1
  }
  ret 0
}
"""


def alcy_binary(build_subdir: str) -> Path:
    binary = project_root_dir / "out" / build_subdir / "alcy"
    if not binary.is_file():
        binary = binary.with_suffix(".exe")
    return binary


def check_bundle(directory: Path) -> None:
    for name in ("perf.data", "folded.txt", "profile.pb", "flamegraph.svg"):
        path = directory / name
        if not path.is_file() or path.stat().st_size == 0:
            raise SystemExit(f"profile bundle is missing {name}")
    folded = (directory / "folded.txt").read_text(encoding="utf-8")
    if "fake_main;fake_leaf" not in folded:
        raise SystemExit(f"unexpected folded stacks: {folded!r}")
    svg = (directory / "flamegraph.svg").read_text(encoding="utf-8")
    if "<svg" not in svg or "fake_main" not in svg:
        raise SystemExit("flamegraph does not name the sampled frames")
    pprof = (directory / "profile.pb").read_bytes()
    if b"fake_main" not in pprof or b"samples" not in pprof:
        raise SystemExit("pprof does not name the sampled frames")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-subdir", default="build")
    parser.add_argument("--mode", choices=("fake", "real", "wasm"), default="fake")
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    binary = alcy_binary(args.build_subdir)
    if not binary.is_file():
        raise SystemExit(f"no alcy binary at {binary}")
    with tempfile.TemporaryDirectory(prefix="alcy_check_profile_") as scratch:
        root = Path(scratch)
        package = root / "pkg"
        package.mkdir()
        (package / "alcy.toml").write_text(MANIFEST, encoding="utf-8")
        (package / "main.al").write_text(
            BUSY_MAIN if args.mode == "real" else MAIN, encoding="utf-8"
        )
        out = root / "out"
        env = os.environ.copy()
        fake_dir = root / "bin"
        if args.mode == "fake":
            fake_dir.mkdir()
            perf = fake_dir / "perf"
            perf.write_text(FAKE_PERF, encoding="utf-8")
            perf.chmod(0o755)
            env["PATH"] = f"{fake_dir}{os.pathsep}{env.get('PATH', '')}"
        timing.mark("setup")
        command = [str(binary), "run"]
        if args.mode == "wasm":
            command += ["--target=wasm32-unknown-emscripten", "--profiler=wasm"]
        else:
            command += ["--profiler=native"]
        command += ["--profile-out", str(out), str(package)]
        result = subprocess.run(command, env=env, capture_output=True, text=True)
        if result.returncode != 0:
            print(result.stdout, file=sys.stdout)
            print(result.stderr, file=sys.stderr)
            raise SystemExit(f"alcy run exited {result.returncode}")
        timing.mark("run")
        if args.mode == "fake":
            check_bundle(out)
        else:
            names = ["folded.txt", "profile.pb", "flamegraph.svg"]
            if args.mode == "wasm":
                names.append("profile.cpuprofile")
            for name in names:
                path = out / name
                if not path.is_file() or path.stat().st_size == 0:
                    raise SystemExit(f"profile bundle is missing {name}")
            if not (out / "folded.txt").read_text(encoding="utf-8").strip():
                if sys.platform.startswith("linux"):
                    print("profile: skipped (perf produced no samples)")
                    return 0
                raise SystemExit("folded stacks are empty")
        timing.mark("bundle")
    print("profile: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
