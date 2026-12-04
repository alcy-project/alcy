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
import shutil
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

[modules]
include = ["*"]

[dependencies]
"alcy/std/*" = {}

[[bin]]
name = "profileprobe"
path = "main.al"
"""

MAIN = """fn main() -> i32 {
  ret 0
}
"""

ALLOC_MAIN = """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  mut i := 0
  while i < 1000 {
    v.push(i)
    i = i + 1
  }
  ret 0
}
"""

COMBINED_MAIN = """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  mut i := 0
  while i < 5000000 {
    v.push(i)
    i = i + 1
  }
  // Time Profiler needs samples as well as the allocation record: a
  // short CPU burst on a fast host exports an empty trace on macOS.
  i = 0
  while i < 100000000 {
    i = i + 1
  }
  if v.len() > 0 {
    ret 0
  }
  ret 1
}
"""

TEST_MAIN = """fn main() -> i32 {
  ret 0
}

#[test] fn one() {
  mut i := 0
  while i < 100000000 {
    i = i + 1
  }
}

#[test] fn failing() {
  mut j := 0
  while j < 100000000 {
    j = j + 1
  }
  panic("fail")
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
    for name in ("perf.data", "cpu.folded", "cpu.pb", "cpu.svg"):
        path = directory / name
        if not path.is_file() or path.stat().st_size == 0:
            raise SystemExit(f"profile bundle is missing {name}")
    folded = (directory / "cpu.folded").read_text(encoding="utf-8")
    if "fake_main;fake_leaf" not in folded:
        raise SystemExit(f"unexpected folded stacks: {folded!r}")
    svg = (directory / "cpu.svg").read_text(encoding="utf-8")
    if "<svg" not in svg or "fake_main" not in svg:
        raise SystemExit("flamegraph does not name the sampled frames")
    pprof = (directory / "cpu.pb").read_bytes()
    if b"fake_main" not in pprof or b"samples" not in pprof:
        raise SystemExit("pprof does not name the sampled frames")


def check_memory(directory: Path) -> None:
    for name in ("memory.raw", "memory.folded", "memory.pb", "memory.svg"):
        path = directory / name
        if not path.is_file() or path.stat().st_size == 0:
            raise SystemExit(f"memory bundle is missing {name}")
    pprof = (directory / "memory.pb").read_bytes()
    if b"alloc_space" not in pprof or b"alloc_objects" not in pprof:
        raise SystemExit("pprof is missing the allocation sample types")
    go = shutil.which("go")
    if go is not None:
        read = subprocess.run(
            [go, "tool", "pprof", "-top", "-alloc_space", str(directory / "memory.pb")],
            capture_output=True,
            text=True,
        )
        if read.returncode != 0 or "alloc_space" not in read.stdout:
            raise SystemExit("go tool pprof cannot read the allocation profile")


def raw_totals(directory: Path) -> tuple[int, int]:
    raw = (directory / "memory.raw").read_bytes()
    return int.from_bytes(raw[:8], "little"), int.from_bytes(raw[8:16], "little")


def check_test_bundle(directory: Path) -> None:
    dirs = [path for path in directory.iterdir() if path.is_dir()]
    if len(dirs) != 2:
        raise SystemExit(f"expected two per-test bundles, found {len(dirs)}")
    for path in dirs:
        for name in ("cpu.folded", "cpu.pb", "cpu.svg"):
            if not (path / name).is_file():
                raise SystemExit(f"per-test bundle is missing {name}")
    names = [path.name for path in dirs]
    if not all(name.split("-", 1)[0].isdigit() for name in names):
        raise SystemExit(f"per-test bundles are not index-prefixed: {names}")
    if not any("one" in name for name in names) or not any(
        "failing" in name for name in names
    ):
        raise SystemExit(f"bundles do not name both selected tests: {names}")


def check_unavailable(returncode: int, text: str) -> None:
    if returncode == 0:
        raise SystemExit("a memory profile on wasm was accepted")
    if "Memory profiling is not available for this build" not in text:
        raise SystemExit(f"missing memory profiler diagnostic: {text!r}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-subdir", default="build")
    parser.add_argument(
        "--mode",
        choices=(
            "fake",
            "real",
            "wasm",
            "memory",
            "combined",
            "sampling",
            "test",
            "unavailable",
            "unavailable-windows",
            "unavailable-debug",
            "unavailable-json",
        ),
        default="fake",
    )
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
        source = MAIN
        if args.mode == "real":
            source = BUSY_MAIN
        elif args.mode in ("memory", "sampling"):
            source = ALLOC_MAIN
        elif args.mode == "combined":
            source = COMBINED_MAIN
        elif args.mode in ("test", "unavailable-json"):
            source = TEST_MAIN
        (package / "main.al").write_text(source, encoding="utf-8")
        out = root / "out"
        env = os.environ.copy()
        if args.mode == "fake":
            fake_dir = root / "bin"
            fake_dir.mkdir()
            perf = fake_dir / "perf"
            perf.write_text(FAKE_PERF, encoding="utf-8")
            perf.chmod(0o755)
            env["PATH"] = f"{fake_dir}{os.pathsep}{env.get('PATH', '')}"
        timing.mark("setup")
        if args.mode == "combined":
            command = [
                str(binary),
                "run",
                "--release",
                "--profiler=cpu",
                "--profiler=memory",
            ]
        elif args.mode == "memory":
            command = [str(binary), "run", "--release", "--profiler=memory"]
        elif args.mode == "test":
            command = [str(binary), "test", "--profiler=cpu"]
        elif args.mode == "unavailable":
            command = [
                str(binary),
                "run",
                "--profiler=memory",
                "--target=wasm32-unknown-emscripten",
            ]
        elif args.mode == "unavailable-windows":
            command = [
                str(binary),
                "run",
                "--profiler=memory",
                "--target=x86_64-pc-windows-msvc",
            ]
        elif args.mode == "unavailable-debug":
            command = [str(binary), "run", "--no-cache", "--profiler=memory"]
        elif args.mode == "unavailable-json":
            command = [str(binary), "test", "--json", "--profiler=memory"]
        else:
            command = [str(binary), "run", "--profiler=cpu"]
            if args.mode == "wasm":
                command += ["--target=wasm32-unknown-emscripten"]
        if args.mode == "sampling":
            sampled = [
                str(binary),
                "run",
                "--release",
                "--profiler=memory",
                "--memory-sample-rate=4",
                "--profile-out",
            ]
            first = subprocess.run(
                sampled + [str(out), str(package)],
                env=env,
                capture_output=True,
                text=True,
            )
            if first.returncode != 0:
                print(first.stdout, file=sys.stdout)
                print(first.stderr, file=sys.stderr)
                raise SystemExit(f"alcy exited {first.returncode}")
            check_memory(out)
            second_out = root / "out2"
            second = subprocess.run(
                sampled + [str(second_out), str(package)],
                env=env,
                capture_output=True,
                text=True,
            )
            if second.returncode != 0:
                print(second.stdout, file=sys.stdout)
                print(second.stderr, file=sys.stderr)
                raise SystemExit(f"alcy exited {second.returncode}")
            check_memory(second_out)
            if (out / "memory.pb").read_bytes() != (
                second_out / "memory.pb"
            ).read_bytes():
                raise SystemExit("the sampled pprof is not byte-identical")
            unsampled = sampled.copy()
            unsampled[unsampled.index("--memory-sample-rate=4")] = (
                "--memory-sample-rate=1"
            )
            full_out = root / "out3"
            full = subprocess.run(
                unsampled + [str(full_out), str(package)],
                env=env,
                capture_output=True,
                text=True,
            )
            if full.returncode != 0:
                print(full.stdout, file=sys.stdout)
                print(full.stderr, file=sys.stderr)
                raise SystemExit(f"alcy exited {full.returncode}")
            sampled_bytes, sampled_objects = raw_totals(out)
            full_bytes, full_objects = raw_totals(full_out)
            if sampled_bytes >= full_bytes or sampled_objects >= full_objects:
                raise SystemExit("the sample rate did not reduce the raw record")
            timing.mark("run")
            timing.mark("bundle")
            print("profile: ok")
            return 0
        command += ["--profile-out", str(out), str(package)]
        # A profiler can leave a helper holding the child's stdout after
        # alcy has exited. A pipe would then keep communicate() waiting for
        # an EOF nobody writes; a file has no such dependency.
        log = root / "alcy.log"
        with log.open("w", encoding="utf-8", errors="replace") as stream:
            try:
                result = subprocess.run(
                    command,
                    env=env,
                    stdout=stream,
                    stderr=subprocess.STDOUT,
                    text=True,
                    timeout=300,
                )
            except subprocess.TimeoutExpired as error:
                print(
                    log.read_text(encoding="utf-8", errors="replace"), file=sys.stderr
                )
                raise SystemExit(f"alcy did not finish in 300s: {error.cmd}") from error
        output = log.read_text(encoding="utf-8", errors="replace")
        timing.mark("run")
        if args.mode.startswith("unavailable"):
            check_unavailable(result.returncode, output)
            timing.mark("bundle")
            print("profile: ok")
            return 0
        allowed = (0, 1) if args.mode == "test" else (0,)
        if result.returncode not in allowed:
            print(output, file=sys.stderr)
            raise SystemExit(f"alcy exited {result.returncode}")
        if args.mode == "fake":
            check_bundle(out)
        elif args.mode == "combined":
            check_memory(out)
            for name in ("cpu.folded", "cpu.pb", "cpu.svg"):
                if not (out / name).is_file() or (out / name).stat().st_size == 0:
                    raise SystemExit(f"combined bundle is missing {name}")
        elif args.mode == "memory":
            check_memory(out)
        elif args.mode == "test":
            check_test_bundle(out)
        else:
            names = ["cpu.folded", "cpu.pb", "cpu.svg"]
            if args.mode == "wasm":
                names.append("profile.cpuprofile")
            for name in names:
                path = out / name
                if not path.is_file() or path.stat().st_size == 0:
                    raise SystemExit(f"profile bundle is missing {name}")
            if not (out / "cpu.folded").read_text(encoding="utf-8").strip():
                if sys.platform.startswith("linux"):
                    print("profile: skipped (perf produced no samples)")
                    return 0
                raise SystemExit("folded stacks are empty")
        timing.mark("bundle")
    print("profile: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
