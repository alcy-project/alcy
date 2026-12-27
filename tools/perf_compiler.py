#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Generates compiler corpora and measures a run against them.

A performance change is a claim about a number, and on a shared machine the
only number that repeats is the instruction count: it is what the program
asked the machine to do, so it does not move with load, caches or frequency.
Wall clock is the second question, and it is answered by running two binaries
against the same corpus in an interleaved order and taking the minimum, which
is what `ab` does. See `src/docs/performance.md` for the loop these
commands are steps in.

    uv run ./tools/perf_compiler.py corpus --shape plain --modules 300
    uv run ./tools/perf_compiler.py scale --shape plain --sizes 300 600 1200
    uv run ./tools/perf_compiler.py ab out/perf/plain1200 old-alcy new-alcy
    uv run ./tools/perf_compiler.py instructions out/perf/plain1200 old-alcy new-alcy
    uv run ./tools/perf_compiler.py costs out/perf/plain1200 --limit 25

The corpora are packages of generated modules with the shape of a real one.
They are written under `out/`, which is not tracked, and the tool reports the
directory it wrote so a command can point at it.

`corpus` is a generator, not a benchmark project: its shapes exist to put
weight where a cost can hide. `plain` is the same module repeated, `generic`
gives every module a generic type and two instantiations of it, and `drop`
gives every module a destructor, and `closure` gives every module a closure
that borrows a local. A package with one module per file and a
`main` that names every one of them is what makes a cost proportional to the
package visible: a shape whose modules do not mention each other would not.

`scale` measures the same package at several sizes and reports the cost per
module. A cost that grows with the package shows there: per-module
instructions that rise with the module count are work no single module asked
for, because instructions do not grow from cache effects.

`args` and `find` point at the linter's diagnostics rather than the
checker's work: `args` declares each module's function so every finding
it reports sits on the one line that names the parameters, and `find`
spreads the same finding count over lines too short to measure twice.
What the pair differs by is the text a finding is rendered against.

`instructions` is `ab` scored on the count the tool trusts: the same
interleaved order and minimum, read per binary against the first one
named. `diff` reads two callgrind dumps of one shape at two sizes and
ranks the functions by the self cost they added, which is how a cost
only the larger run pays names itself.
`profile` is the step that names the work: it records the same shape at two
sizes, reads each symbol's self time from `perf report`, and reports it per
module at both sizes. A symbol whose per-module cost rises is the one to read.
The shares are samples of cycles, so a rise can also be locality rather than
work; `scale` is what says which. It needs a build with symbols, which
`src/docs/performance.md` shows how to make without committing the
change.

`costs` is the other half of that: callgrind counts instructions per function
without sampling, so it says how many a symbol costs of itself, and it does not
need symbols or a perf-capable machine. It is slower by an order of magnitude,
which is why the loop starts with `scale`. `--callees` and `--callers` read
one pattern each and report the call edges around it, which is how a cost that
is spread over callers is attributed to the interface that causes it. A dump
written on one build stays usable with `--dump`, so two rounds can be compared
without a second run.

`hotspots` is that same dump read the other way: the self instructions summed
by module rather than by function. A flat profile of a healthy run is a couple
of hundred rows of a tenth of a percent each, and which module they belong to
is the question that says where to look next; `--by function` keeps the rows
when one of them is worth reading on its own.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from utils.measure import instructions as measure_instructions
from utils.paths import project_root_dir

REPO_ROOT = project_root_dir

DEFAULT_BINARY = "out/build_release/alcy"

# Where generated corpora and their build outputs go. Tracked nowhere.
WORK_DIR = "out/perf"

# The phases a run reports, in pipeline order. Their durations are summed per
# name over the trace, so a scope that nests inside another adds to both:
# compare a phase with itself across two runs, not with its neighbour.
PHASES = ("parse", "targets", "analyze", "lower", "borrow")

SHAPES = [
    "plain",
    "generic",
    "drop",
    "adapt",
    "closure",
    "print",
    "comp",
    "compir",
    "inst",
    "wide",
    "arms",
    "args",
    "find",
]

# How many compile-time calls one module of the comp shape makes.
COMP_CALLS = 8

# How many names the wide shape's function declares. Past 32, a name is
# settled on its key rather than scanned for, so the shape covers the path a
# narrow body never reaches.
WIDE_WIDTH = 64

# How many variants the arms shape's enum declares, one match arm each. Past
# 64, coverage is settled on an index over the arms rather than on a scan of
# them, and the shape covers the path a narrow enum never reaches.
ARMS_WIDTH = 128

# How many parameters the args shape's one function declares, all on the one
# line that names them, one finding per parameter past the limit: the shape
# exists to put every finding the linter reports on the same long line.
ARGS_WIDTH = 400

# How many lets the find shape's one function declares, one to a line: the
# finding count grows with the function while the text a finding names
# stays short, which is what the args shape holds fixed instead.
FIND_WIDTH = 400

# How many distinct instantiations of one generic nominal the inst shape's
# one function declares. An instantiation request reads the nominal's
# instance list, so a package that spells many instances of one generic
# asks that read once per instance count.
INST_WIDTH = 256


# The subcommand a measurement runs; the others are reachable through
# --subcommand, so the formatter and the linter scale the same way as check.
DEFAULT_COMMAND = "check"

# One line of `perf report --no-children`, which is a share, a few columns, the
# object kind, and the symbol.
PROFILE_LINE = re.compile(r"^\s*([0-9]+\.[0-9]+)%\s+.*?\[([.k])\]\s+(.*)$")

# One line of `perf report -g folded`: a share and a call chain, leaf first,
# joined by semicolons. The plain self-time lines carry no semicolon.
FOLDED_LINE = re.compile(r"^\s*([0-9]+\.[0-9]+)%\s+(\S.*)$")

# One line of a callgrind dump that carries a cost: a position, either absolute
# or compressed against the previous one, and the instruction count there.
COST_LINE = re.compile(r"^[0-9+\-*]")

# A function name in a callgrind dump is written once, under an id: the first
# mention spells it, and later ones are the bare id.
COMPRESSED_NAME = re.compile(r"^\((\d+)\)(?: (.*))?$")

# A function written down twice in a dump carries a number after its name.
INSTANCE_MARKER = re.compile(r"'\d+$")

# The namespace a symbol's name opens with, which is the module whose code it
# is. A stripped binary has no file to group by, and the name is what is left.
NAMESPACE = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*)::")

# Code the compiler carries that no namespace names: the replacement allocator
# spans the operators, and the function that carves its chunks is anonymous.
UNSCOPED_OWN = (
    "(anonymous namespace)::carve",
    "operator new",
    "operator delete",
)


def shape_width(shape: str, width: int | None) -> int:
    """The width a shape is built at: the count asked for, or its own."""
    if width is not None:
        return width
    if shape == "arms":
        return ARMS_WIDTH
    if shape == "args":
        return ARGS_WIDTH
    if shape == "find":
        return FIND_WIDTH
    if shape == "inst":
        return INST_WIDTH
    return WIDE_WIDTH


def module_source(shape: str, index: int, width: int) -> str:
    """One module of a corpus, whose shape is the corpus's shape."""
    i = index
    if shape == "plain":
        return f"""// A module with the shape a real one has: named types, methods, a
// variant enum, a match, a loop, and string literals.
struct Point{i} {{
  x: i32,
  y: i32,
  label: str,
}}

impl Point{i} {{
  fn length_squared(self: Self) -> i32 {{
    ret self.x * self.x + self.y * self.y
  }}

  fn advance(mut self: &mut Self, dx: i32, dy: i32) -> i32 {{
    self.x = self.x + dx
    self.y = self.y + dy
    ret self.x * self.x + self.y * self.y
  }}
}}

enum Shape{i} {{
  Circle(i32),
  Rect(i32, i32),
  Empty,
}}

fn area{i}(s: Shape{i}) -> i32 {{
  match s {{
    Shape{i}::Circle(r) => {{ ret r * 3 * r }}
    Shape{i}::Rect(w, h) => {{ ret w * h }}
    Shape{i}::Empty => {{ ret 0 }}
  }}
}}

pub fn describe{i}(p: Point{i}) -> i32 {{
  mut total := 0
  mut n := p.x
  while n > 0 {{
    total = total + n
    n = n - 1
  }}
  ret total
}}

pub fn make{i}(k: i32) -> Point{i} {{
  ret Point{i} {{ x: k, y: k, label: "p" }}
}}
"""
    if shape == "generic":
        return f"""// A module whose generic box owns storage and drops it, so every
// instantiation mints a type with a destructor.
struct Box{i}<T> {{
  item: T,
  buf: &mut MaybeUninit<u8>,
}}

impl<T> Box{i}<T> {{
  fn drop(self: Box{i}<T>) {{
  }}

  fn peek(self: &Self) -> T {{
    ret self.item
  }}
}}

pub fn use{i}(k: i32) -> i32 {{
  big: Box{i}<i32> := Box{i} {{ item: k, buf: unsafe {{ alloc::<u8>(1) }} }}
  small: Box{i}<u8> := Box{i} {{ item: 3 as u8, buf: unsafe {{ alloc::<u8>(1) }} }}
  ret big.peek() + (small.peek() as i32)
}}
"""
    if shape == "drop":
        return f"""// A module whose point owns storage and drops it, so finding a
// destructor is part of checking every use.
struct Point{i} {{
  x: i32,
  y: i32,
  label: str,
  buf: &mut MaybeUninit<u8>,
}}

impl Point{i} {{
  fn drop(self: Point{i}) {{
  }}

  fn length_squared(self: Self) -> i32 {{
    ret self.x * self.x + self.y * self.y
  }}
}}

pub fn describe{i}(p: Point{i}) -> i32 {{
  mut total := 0
  mut n := p.x
  while n > 0 {{
    total = total + n
    n = n - 1
  }}
  ret total
}}

pub fn make{i}(k: i32) -> Point{i} {{
  ret Point{i} {{ x: k, y: k, label: "p", buf: unsafe {{ alloc::<u8>(1) }} }}
}}
"""
    if shape == "adapt":
        return f"""// A function value crosses a call: the checker finds the named
// function by walking the package, and the lowerer keys the closure the
// expression becomes.
pub fn inc{i}(x: i32) -> i32 {{
  ret x + 1
}}

pub fn apply{i}(f: (i32) -> i32, x: i32) -> i32 {{
  ret f(x)
}}

pub fn run{i}(x: i32) -> i32 {{
  g := (v: i32) -> v + 2
  ret apply{i}(g, x) + apply{i}(inc{i}, x)
}}
"""
    if shape == "closure":
        return f"""// Closures that borrow an enclosing local: every module carries
// capture addresses, which the checker seeds before a function runs.
pub fn run{i}(x: i32) -> i32 {{
  base := x + 1
  g := [&base] (v: i32) -> v + base
  ret g(2)
}}
"""
    if shape == "print":
        return f"""// The call is a staged io one, so every call site asks the tree
// whether the callee is the toolchain's.
pub fn say{i}(n: i32) -> i32 {{
  println("hello")
  ret n + 1
}}
"""
    if shape == "comp":
        calls = "\n".join(
            f"  total = total + comp {{ twice{i}({j}) + {j} }}"
            for j in range(COMP_CALLS)
        )
        return f"""// Compile-time calls, answered during checking and again while
// lowering: the density is what makes a per-call cost add up.
comp fn twice{i}(x: i32) -> i32 {{
  ret x * 2
}}

pub fn use{i}(k: i32) -> i32 {{
  mut total := k
{calls}
  ret total
}}
"""
    if shape == "compir":
        return f"""// One synthetic IR per module, carrying an indexed loop, a pooled
// string slice and a payload enum match: the paths the comp shape does
// not exercise.
enum E{i} {{
  Some(i32),
  None,
}}

comp fn pick{i}(comp n: i32) -> i32 {{
  ret comp {{
    match E{i}::Some(n) {{
      E{i}::Some(v) => v,
      E{i}::None => 0,
    }}
  }}
}}

comp fn run{i}(comp n: i32) -> i32 {{
  mut total := n
  comp for j in 0..<8 {{
    total += j
  }}
  mut s := comp {{ str_slice("abcdef", 1usize, 4usize) }}
  total += str_len(s) as i32
  ret total + pick{i}(n)
}}

pub fn use{i}(k: i32) -> i32 {{
  mut total := k
  total = total + comp {{ run{i}(3) }}
  ret total
}}
"""
    if shape == "inst":
        args = "\n".join(f"struct A{j} {{ v: i32 }}\n" for j in range(width))
        lets = "\n".join(
            f"  h{j}: Hold{i}<A{j}> := Hold{i} {{ item: A{j} {{ v: k }} }}\n"
            for j in range(width)
        )
        return f"""// One generic nominal and a distinct concrete argument per binding:
// every binding is an instantiation request, so a package that spells
// many instances of one generic asks the request's question once per
// instance count.
struct Hold{i}<T> {{
  item: T,
}}

impl<T> Hold{i}<T> {{
  fn drop(self: Hold{i}<T>) {{
  }}
}}

{args}
pub fn use{i}(k: i32) -> i32 {{
{lets}  ret k
}}
"""
    if shape == "arms":
        variants = ",\n".join(f"  v{j}(i32)" for j in range(width))
        arms = "\n".join(
            f"    E{i}::v{j}(x) => {{ ret x + {j} }}" for j in range(width)
        )
        return f"""// One variant per match arm and an arm per variant, all of them
// exhaustive: the coverage question reads a row for every arm.
enum E{i} {{
{variants},
}}

fn pick{i}(e: E{i}) -> i32 {{
  match e {{
{arms}
  }}
}}

fn make{i}(k: i32) -> E{i} {{
  ret E{i}::v0(k)
}}

pub fn run{i}(k: i32) -> i32 {{
  ret pick{i}(make{i}(k))
}}
"""
    if shape == "wide":
        names = "".join(f"  mut a{j} := {j}\n" for j in range(width))
        guards = "".join(
            f"  if a{j} > {j} {{\n    a{j} = a{j} - 1\n  }} else {{\n"
            f"    a{j} = a{j} + 1\n  }}\n"
            for j in range(width)
        )
        return f"""// One function holding every name at one depth, and a block per name
// that closes back onto them: a name set is walked once per use unless the
// walk settles it on the keys it holds.
pub fn wide{i}() -> i32 {{
{names}{guards}  ret a0
}}
"""
    if shape == "args":
        params = ", ".join(f"p{j}: i32" for j in range(width))
        return f"""// One function whose parameters share the one line that
// declares them. Every parameter past the limit is a finding, and
// every finding renders against a line as long as the list.
pub fn g{i}({params}) -> i32 {{
  ret p0
}}
"""
    if shape == "find":
        lets = "".join(f"  v{j} := 1\n" for j in range(width))
        return f"""// One finding per line, and no line longer than the last: the
// finding count grows with the function while the text a finding
// names stays short.
pub fn find{i}() -> i32 {{
{lets}  ret v0
}}
"""
    raise SystemExit(f"unknown shape: {shape}")


def main_source(
    shape: str, modules: int, main_calls: int, width: int | None = None
) -> str:
    """The entry module, which names every module the corpus has."""
    if shape == "args":
        # The call carries the whole parameter list, so main is as wide as
        # the module it names.
        argv = ", ".join("0" for _ in range(width if width else ARGS_WIDTH))
        call = "  total = total + m{i}::g{i}(" + argv + ")"
    else:
        call = {
            "plain": "  total = total + m{i}::describe{i}(m{i}::make{i}({k}))",
            "drop": "  total = total + m{i}::describe{i}(m{i}::make{i}({k}))",
            "generic": "  total = total + m{i}::use{i}({k})",
            "comp": "  total = total + m{i}::use{i}({k})",
            "compir": "  total = total + m{i}::use{i}({k})",
            "adapt": "  total = total + m{i}::run{i}({k})",
            "closure": "  total = total + m{i}::run{i}({k})",
            "print": "  total = total + m{i}::say{i}({k})",
            "inst": "  total = total + m{i}::use{i}({k})",
            "wide": "  total = total + m{i}::wide{i}()",
            "arms": "  total = total + m{i}::run{i}({k})",
            "find": "  total = total + m{i}::find{i}()",
        }[shape]
    calls = "\n".join(call.format(i=i % modules, k=i % 7) for i in range(main_calls))
    return f"""fn main() -> i32 {{
  mut total := 0
{calls}
  ret total
}}
"""


def manifest_source(shape: str, modules: int) -> str:
    includes = ", ".join(f'"m{i}"' for i in range(modules))
    dependencies = ""
    if shape == "print":
        dependencies = """
[dependencies]
"alcy/std/core" = {}
"alcy/std/sys" = {}
"alcy/std/alloc" = {}
"alcy/std/sort" = {}
"alcy/std/arch" = {}
"alcy/std/fmt" = {}
"alcy/std/text" = {}
"alcy/std/unicode" = {}
"alcy/std/io" = {}
"alcy/std/path" = {}
"""
    elif shape not in ("plain", "wide", "arms", "args", "find", "inst"):
        dependencies = """
[dependencies]
"alcy/std/core" = {}
"alcy/std/alloc" = {}
"alcy/std/sort" = {}
"""
    return f"""[package]
name = "perf"
version = "0.1.0"
license = ""

[modules]
include = ["main", {includes}]
{dependencies}
[[bin]]
name = "perf"
path = "main.al"
"""


def write_corpus(
    shape: str, modules: int, main_calls: int, out: Path, width: int | None = None
) -> Path:
    """Writes one corpus and returns its directory."""
    width = shape_width(shape, width)
    out.mkdir(parents=True, exist_ok=True)
    for i in range(modules):
        (out / f"m{i}.al").write_text(module_source(shape, i, width))
    (out / "main.al").write_text(main_source(shape, modules, main_calls, width))
    (out / "alcy.toml").write_text(manifest_source(shape, modules))
    return out


def binary_for(binary: str) -> Path:
    path = Path(binary) if os.path.isabs(binary) else REPO_ROOT / binary
    if not path.is_file():
        raise SystemExit(f"no compiler at {path}; build one or pass --binary")
    return path


MEASURED: set[tuple[Path, Path, str]] = set()


def validate(binary: Path, corpus: Path, command: str = DEFAULT_COMMAND) -> None:
    """Refuses to measure a corpus the compiler reports on.

    A corpus that does not check cleanly measures the diagnostic path: the
    renderer and its formatting take over the run, and the growth a
    measurement reads is the errors' rather than the compiler's. Only check
    reports that way: the other subcommands are measured as they run, because
    a formatter that rewrites files and a linter that reports findings both
    leave the parse path untouched.

    A build without --no-cache answers from the cache the corpus's out/
    directory already holds, and a cache hit costs a fifteenth of a full
    compile: the count reads as a collapse, not a change. The runner
    refuses the row; the cache-hit path is a process benchmark, which
    tools/bench_compiler.py measures.
    """
    if command.split()[0] != "check":
        if command.split()[0] == "build" and "--no-cache" not in command.split():
            raise SystemExit(
                f"{command!r} answers from the corpus's cache; pass --no-cache"
                " inside --subcommand to measure a full compile"
            )
        return
    key = (binary, corpus, command)
    if key in MEASURED:
        return
    done = subprocess.run(
        [str(binary), "check", "-j", "1", "--json", "."],
        cwd=corpus,
        capture_output=True,
        text=True,
        timeout=3600,
    )
    report = json.loads(done.stdout) if done.stdout.startswith("{") else {}
    said = report.get("diagnostics", [])
    if said or not report:
        first = said[0].get("message", done.stdout[:200]) if said else done.stdout[:200]
        raise SystemExit(
            f"{corpus} does not check cleanly ({len(said)} diagnostic(s));"
            f" first: {first}"
        )
    MEASURED.add(key)


def instructions(
    binary: Path, corpus: Path, jobs: int, command: str = DEFAULT_COMMAND
) -> int:
    """Executed instructions for one run, which repeats exactly."""
    validate(binary, corpus, command)
    argv = [str(binary), *command.split(), "-j", str(jobs), "."]
    return measure_instructions(argv, cwd=corpus, reps=1)


def check_json(binary: Path, corpus: Path, jobs: int) -> tuple[dict, dict]:
    """One check as the compiler's own JSON report and trace totals."""
    with tempfile.TemporaryDirectory(prefix="alcy-trace-") as scratch:
        trace = Path(scratch) / "trace.json"
        argv = [
            str(binary),
            "check",
            "-j",
            str(jobs),
            "--time-trace",
            str(trace),
            "--json",
            ".",
        ]
        done = subprocess.run(
            argv, cwd=corpus, capture_output=True, text=True, timeout=3600
        )
        if done.returncode != 0:
            raise SystemExit(f"{binary} refused {corpus}: {done.stdout[:400]}")
        return json.loads(done.stdout), phase_totals(trace)


def phase_totals(trace_path: Path) -> dict:
    try:
        document = json.loads(trace_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as e:
        raise SystemExit(f"cannot read {trace_path}: {e}") from e
    totals = dict.fromkeys(PHASES, 0.0)
    for event in document.get("traceEvents", []):
        name = event.get("name", "")
        if name in totals and "dur" in event:
            totals[name] += event["dur"] / 1000
    return totals


def human(count: float) -> str:
    for unit, scale in (("G", 1e9), ("M", 1e6), ("K", 1e3)):
        if abs(count) >= scale:
            return f"{count / scale:.1f}{unit}"
    return f"{count:.0f}"


def corpus_dir(text: str) -> Path:
    """A corpus directory, resolved from the repository root when relative."""
    path = Path(text)
    if not path.is_absolute():
        path = REPO_ROOT / path
    if not path.is_dir():
        raise SystemExit(f"no corpus at {path}")
    return path


def corpus_name(
    shape: str, modules: int, main_calls: int, width: int | None = None
) -> str:
    """A directory name that tells the two main sizes apart."""
    name = f"{shape}{modules}"
    if main_calls:
        name += f"-main{main_calls}"
    if width is not None and width != shape_width(shape, None):
        name += f"-w{width}"
    return name


def cmd_corpus(args: argparse.Namespace) -> int:
    out = Path(args.out) if args.out else Path(WORK_DIR) / args.name
    if not out.is_absolute():
        out = REPO_ROOT / out
    modules = args.modules
    main_calls = args.main_calls if args.main_calls else modules
    write_corpus(args.shape, modules, main_calls, out, args.width)
    print(f"{out}: {modules} modules, {main_calls} calls in main")
    return 0


def cmd_profile(args: argparse.Namespace) -> int:
    binary = binary_for(args.binary)
    if shutil.which("perf") is None:
        raise SystemExit("perf is not on PATH; profiles need it")
    tagged = []
    for corpus, runs in ((args.small, args.runs_small), (args.large, args.runs_large)):
        path = corpus_dir(corpus)
        modules = len(list(path.glob("m*.al")))
        run = instructions(binary, path, args.jobs)
        totals = profile_self_time(binary, path, args.jobs, runs)
        tagged.append((Path(corpus), modules, run, totals))
    (small_path, small_modules, small_run, small) = tagged[0]
    (large_path, large_modules, large_run, large) = tagged[1]
    print(
        f"{small_path.name} ({small_modules} modules, {human(small_run)}"
        f" instructions) vs {large_path.name} ({large_modules} modules,"
        f" {human(large_run)})"
    )
    print(f"per-module sampled cycles, largest growth first; binary={args.binary}")
    print(f"{'grow':>9} {'small':>9} {'large':>9}   symbol")
    rows = []
    for symbol, share in large.items():
        if share < args.floor:
            continue
        grew = share / 100 * large_run / large_modules
        before = small.get(symbol, 0.0) / 100 * small_run / small_modules
        rows.append((grew - before, before, grew, symbol))
    for grow, before, after, symbol in sorted(rows, reverse=True)[: args.limit]:
        print(f"{human(grow):>9} {human(before):>9} {human(after):>9}   {symbol[:64]}")
    return 0


def profile_self_time(binary: Path, corpus: Path, jobs: int, runs: int) -> dict:
    """Per-symbol self time as a share of a run, over `runs` runs of a corpus."""
    with tempfile.TemporaryDirectory() as scratch:
        recorded = Path(scratch) / "perf.data"
        inner = (
            f"for i in $(seq 1 {runs}); do {binary} check -j {jobs} ."
            f" >/dev/null 2>&1; done"
        )
        subprocess.run(
            [
                "perf",
                "record",
                "-F",
                "999",
                "-o",
                str(recorded),
                "bash",
                "-c",
                inner,
            ],
            cwd=corpus,
            capture_output=True,
            text=True,
            timeout=7200,
        )
        report = subprocess.run(
            [
                "perf",
                "report",
                "-i",
                str(recorded),
                "--stdio",
                "--no-children",
                "--percent-limit",
                "0",
            ],
            capture_output=True,
            text=True,
            timeout=3600,
        )
    entries = []
    for line in report.stdout.splitlines():
        found = PROFILE_LINE.match(line)
        if not found or found.group(2) == "k":
            continue
        entries.append((float(found.group(1)), found.group(3).strip()))
    # A perf built without the symbol-resolving frontend reports every
    # sample as a bare address, which leaves nothing to group by. The
    # addresses still name what ran, so they are resolved through the
    # binary's own debug info instead.
    bare = [e for e in entries if e[1].startswith("0x")]
    if entries and len(bare) == len(entries):
        resolved = resolve_addresses(binary, [e[1] for e in entries])
        entries = [(share, resolved[addr]) for share, addr in entries]
    totals = {}
    for share, symbol in entries:
        totals[symbol] = totals.get(symbol, 0.0) + share
    return totals


def symbolized_binary(binary: Path) -> Path:
    """The binary's debug info, which a stripped install keeps beside it."""
    unstripped = binary.parent / "exe.unstripped" / binary.name
    return unstripped if unstripped.is_file() else binary


def resolve_addresses(binary: Path, addresses: list[str]) -> dict[str, str]:
    """Map sampled addresses to the symbol and line they fall in."""
    unique = list(dict.fromkeys(addresses))
    resolved: dict[str, str] = {}
    run = subprocess.run(
        ["addr2line", "-C", "-f", "-e", str(symbolized_binary(binary))],
        input="\n".join(unique) + "\n",
        capture_output=True,
        text=True,
        timeout=3600,
    )
    lines = run.stdout.splitlines()
    for i, address in enumerate(unique):
        name = lines[2 * i].strip() if 2 * i < len(lines) else ""
        where = lines[2 * i + 1].strip() if 2 * i + 1 < len(lines) else ""
        if name and name != "??":
            resolved[address] = f"{name} {where}" if where != "??:0" else name
        else:
            resolved[address] = address
    return resolved


def peak_rss_kib(
    binary: Path, corpus: Path, jobs: int, command: str = DEFAULT_COMMAND
) -> int:
    """Peak resident set size for one run, in KiB."""
    validate(binary, corpus, command)
    argv = [
        "/usr/bin/time",
        "-v",
        str(binary),
        *command.split(),
        "-j",
        str(jobs),
        ".",
    ]
    done = subprocess.run(
        argv, cwd=corpus, capture_output=True, text=True, timeout=3600
    )
    for line in done.stderr.splitlines():
        if "Maximum resident set size" in line:
            return int(line.split(":")[1].strip())
    raise SystemExit(f"time reported no peak RSS for {corpus}")


def cmd_rss(args: argparse.Namespace) -> int:
    binary = binary_for(args.binary)
    rows = []
    for modules in args.sizes:
        corpus = write_corpus(
            args.shape,
            modules,
            args.main_calls if args.main_calls else modules,
            Path(WORK_DIR)
            / corpus_name(args.shape, modules, args.main_calls, args.width),
            args.width,
        )
        kib = min(
            peak_rss_kib(binary, corpus, args.jobs, args.subcommand)
            for _ in range(args.runs)
        )
        rows.append((modules, kib))
    calls = "fixed at " + str(args.main_calls) if args.main_calls else "one per module"
    run = "" if args.subcommand == DEFAULT_COMMAND else f"  run={args.subcommand}"
    print(
        f"shape={args.shape}  binary={args.binary}  jobs={args.jobs}{run}"
        f"  main calls={calls}"
    )
    print(f"{'modules':>9} {'peak RSS':>11} {'per module':>12} {'growth':>8}")
    growth = float("nan")
    for i, (modules, kib) in enumerate(rows):
        if i:
            before = rows[i - 1][1] / rows[i - 1][0]
            growth = kib / modules / before
        shown = f"{growth:.3f}" if i else "-"
        print(f"{modules:>9} {kib:>10}K {kib / modules:>11.1f}K {shown:>8}")
    if len(rows) >= 2:
        first, last = rows[0], rows[-1]
        per_module = [kib / modules for modules, kib in (first, last)]
        slope = (per_module[1] - per_module[0]) / (last[0] - first[0])
        intercept = per_module[0] - slope * first[0]
        print(f"per module = {intercept:.1f}K + {slope:.1f}K x modules")
        if slope <= 0:
            print("the peak is a fixed base; per-module cost does not grow")
        else:
            share = slope * last[0] / per_module[1] if per_module[1] else 0.0
            print(
                f"at {last[0]} modules {share:.1%} of the peak grows with the package"
            )
    return 0


def cmd_scale(args: argparse.Namespace) -> int:
    binary = binary_for(args.binary)
    rows = []
    for modules in args.sizes:
        corpus = write_corpus(
            args.shape,
            modules,
            args.main_calls if args.main_calls else modules,
            Path(WORK_DIR)
            / corpus_name(args.shape, modules, args.main_calls, args.width),
            args.width,
        )
        count = instructions(binary, corpus, args.jobs, args.subcommand)
        rows.append((modules, count))
    calls = "fixed at " + str(args.main_calls) if args.main_calls else "one per module"
    run = "" if args.subcommand == DEFAULT_COMMAND else f"  run={args.subcommand}"
    print(
        f"shape={args.shape}  binary={args.binary}  jobs={args.jobs}{run}"
        f"  main calls={calls}"
    )
    print(f"{'modules':>9} {'instructions':>13} {'per module':>11} {'growth':>8}")
    growth = float("nan")
    for i, (modules, count) in enumerate(rows):
        if i:
            before = rows[i - 1][1] / rows[i - 1][0]
            growth = count / modules / before
        shown = f"{growth:.3f}" if i else "-"
        print(
            f"{modules:>9} {human(count):>13} {human(count / modules):>11} {shown:>8}"
        )
    if len(rows) >= 2:
        first, last = rows[0], rows[-1]
        per_module = [count / modules for modules, count in (first, last)]
        slope = (per_module[1] - per_module[0]) / (last[0] - first[0])
        intercept = per_module[0] - slope * first[0]
        grown = slope * last[0]
        share = grown / per_module[1] if per_module[1] else 0.0
        print(f"per module = {human(intercept)} + {human(slope)} x modules")
        if slope <= 0:
            print("the run is a fixed base; per-module cost does not grow")
        else:
            print(f"at {last[0]} modules {share:.1%} of the run grows with the package")
        print(f"corpora under {REPO_ROOT / WORK_DIR}")
    return 0


def module_count(corpus: Path) -> int:
    """The modules a corpus declares, one source file each."""
    return len(list(corpus.glob("*.al")))


def cmd_series(args: argparse.Namespace) -> int:
    binary = binary_for(args.binary)
    corpora = [corpus_dir(name) for name in args.corpora]
    units = args.units if args.units else [module_count(corpus) for corpus in corpora]
    if len(units) != len(corpora):
        raise SystemExit(
            f"--units took {len(units)} number(s) for {len(corpora)} corpora"
        )
    rows = []
    for corpus, unit in zip(corpora, units, strict=True):
        if unit <= 0:
            raise SystemExit(f"{corpus} declares no {args.unit}; pass --units")
        count = instructions(binary, corpus, args.jobs, args.subcommand)
        kib = min(
            peak_rss_kib(binary, corpus, args.jobs, args.subcommand)
            for _ in range(args.runs)
        )
        rows.append((corpus.name, unit, count, kib))
    run = "" if args.subcommand == DEFAULT_COMMAND else f"  run={args.subcommand}"
    print(f"binary={args.binary}  jobs={args.jobs}{run}  unit={args.unit}")
    print(
        f"{args.unit:>9} {'instructions':>13} {'per unit':>11} {'growth':>8}"
        f" {'peak RSS':>11} {'per unit':>10} {'growth':>8}  corpus"
    )
    for i, (name, unit, count, kib) in enumerate(rows):
        grown, grew = "-", "-"
        if i:
            ratio = unit / rows[i - 1][1]
            grown = f"{count / rows[i - 1][2] / ratio:.3f}"
            grew = f"{kib / rows[i - 1][3] / ratio:.3f}"
        print(
            f"{unit:>9} {human(count):>13} {human(count / unit):>11} {grown:>8}"
            f" {kib:>10}K {kib / unit:>9.1f}K {grew:>8}  {name}"
        )
    print("growth is the cost ratio over the unit ratio: 1.000 is linear")
    return 0


def cmd_instructions(args: argparse.Namespace) -> int:
    """Instruction counts of several binaries on one corpus, interleaved.

    The order `ab` runs in, scored on the count the tool trusts instead of
    the wall clock: each binary's number is the least of the runs it got,
    and the deltas read against the first binary named.
    """
    corpus = corpus_dir(args.corpus)
    binaries = [binary_for(name) for name in args.binaries]
    best: dict[str, int] = {}
    for _ in range(args.reps):
        for binary in binaries:
            count = instructions(binary, corpus, args.jobs, args.subcommand)
            key = str(binary)
            if key not in best or count < best[key]:
                best[key] = count
    run = "" if args.subcommand == DEFAULT_COMMAND else f"  run={args.subcommand}"
    print(f"{corpus.name}, min of {args.reps}, interleaved, -j {args.jobs}{run}")
    print(f"{'binary':<24} {'instructions':>14} {'delta':>9}")
    base = best[str(binaries[0])]
    for binary in binaries:
        count = best[str(binary)]
        delta = "-" if count == base else f"{(count - base) / base:+.2%}"
        print(f"{binary.name:<24} {count:>14,} {delta:>9}")
    return 0


def cmd_ab(args: argparse.Namespace) -> int:
    corpus = corpus_dir(args.corpus)
    binaries = [binary_for(name) for name in args.binaries]
    jobs = [int(job) for job in args.jobs]
    best = {}
    for _ in range(args.reps):
        for binary in binaries:
            for job in jobs:
                report, phases = check_json(binary, corpus, job)
                stats = report.get("stats", {})
                wall = stats.get("wall_ns", 0) / 1e6
                key = (str(binary), job)
                if key not in best or wall < best[key][0]:
                    best[key] = (wall, phases, stats.get("peak_memory_bytes", 0))
    print(f"{corpus.name}, min of {args.reps}, interleaved")
    print(
        f"{'binary':<16} {'jobs':>4} {'total':>9} "
        + " ".join(f"{phase:>9}" for phase in PHASES)
        + f" {'peak':>8}"
    )
    for binary in binaries:
        for job in jobs:
            wall, phases, peak = best[(str(binary), job)]
            cells = " ".join(f"{phases[p]:>9.1f}" for p in PHASES)
            print(f"{binary.name:<16} {job:>4} {wall:>8.1f}m {cells} {human(peak):>8}")
    return 0


def cmd_callers(args: argparse.Namespace) -> int:
    """Who reaches a symbol, and what runs under it, from call chains."""
    binary = binary_for(args.binary)
    corpus = corpus_dir(args.corpus)
    validate(binary, corpus)
    if shutil.which("perf") is None:
        raise SystemExit("perf is not on PATH; call graphs need it")
    with tempfile.TemporaryDirectory() as scratch:
        recorded = Path(scratch) / "perf.data"
        inner = (
            f"for i in $(seq 1 {args.runs}); do {binary} check -j {args.jobs} ."
            f" >/dev/null 2>&1; done"
        )
        subprocess.run(
            [
                "perf",
                "record",
                "-F",
                "999",
                "-g",
                "--call-graph",
                "fp",
                "-o",
                str(recorded),
                "bash",
                "-c",
                inner,
            ],
            cwd=corpus,
            capture_output=True,
            text=True,
            timeout=3600,
        )
        report = subprocess.run(
            [
                "perf",
                "report",
                "--stdio",
                "-g",
                "folded",
                "--no-children",
                "-i",
                str(recorded),
            ],
            capture_output=True,
            text=True,
            timeout=3600,
        ).stdout
    callers: dict[str, float] = {}
    under: dict[str, float] = {}
    matched = 0.0
    for line in report.splitlines():
        found = FOLDED_LINE.match(line)
        if not found or ";" not in found.group(2):
            continue
        share = float(found.group(1))
        frames = [frame.split(" (inlined)")[0] for frame in found.group(2).split(";")]
        for i, frame in enumerate(frames):
            if args.symbol not in frame:
                continue
            matched += share
            if i > 0:
                under[frames[i - 1]] = under.get(frames[i - 1], 0.0) + share
            if i + 1 < len(frames):
                callers[frames[i + 1]] = callers.get(frames[i + 1], 0.0) + share
            break
    print(f"{corpus.name}: {matched:.2f}% of samples reach {args.symbol}")
    for title, table in (("callers", callers), ("inlined under it", under)):
        print(f"  {title}:")
        for symbol, share in sorted(table.items(), key=lambda kv: -kv[1])[: args.limit]:
            print(f"    {share:6.2f}%  {symbol[:88]}")
    return 0


def cmd_determinism(args: argparse.Namespace) -> int:
    corpus = corpus_dir(args.corpus)
    binary = binary_for(args.binary)
    settings = [(job, []) for job in args.jobs if job != "default"]
    settings += [("default", [])] if "default" in args.jobs else []
    hashes = {}
    with tempfile.TemporaryDirectory() as scratch:
        for job, _ in settings:
            for _ in range(args.reps):
                out = Path(scratch) / "ir.ll"
                argv = [str(binary), "build"]
                if job != "default":
                    argv += ["-j", str(job)]
                argv += ["--emit", "llvm-ir", "-o", str(out), str(corpus)]
                done = subprocess.run(
                    argv,
                    cwd=REPO_ROOT,
                    capture_output=True,
                    text=True,
                    timeout=3600,
                )
                if done.returncode != 0 or not out.exists():
                    raise SystemExit(
                        f"{binary.name} refused {corpus}: {done.stderr[:400]}"
                    )
                digest = hashlib.sha256(out.read_bytes()).hexdigest()[:16]
                hashes.setdefault(digest, []).append(str(job))
    jobs_text = ", ".join(str(job) for job, _ in settings)
    if len(hashes) == 1:
        digest = next(iter(hashes))
        print(
            f"{corpus}: one hash over jobs {jobs_text} x {args.reps} repeats  {digest}"
        )
        return 0
    print(f"{corpus}: {len(hashes)} different hashes")
    for digest, seen in hashes.items():
        print(f"  {digest}  {', '.join(seen)}")
    return 1


def callgrind_dump(binary: Path, corpus: Path, jobs: int, out: Path) -> Path:
    """Writes one callgrind dump of a check, and returns where it went.

    A dump names a function only where the binary still has its symbol table,
    and a release build strips it: everything collapses into the image and the
    cost of a run cannot be split at all. The linker leaves an unstripped copy
    next to the binary, which is the same code, so that is what is measured
    when it is there.
    """
    if shutil.which("valgrind") is None:
        raise SystemExit("valgrind is not on PATH; per-function costs need it")
    unstripped = binary.parent / "exe.unstripped" / binary.name
    if unstripped.is_file():
        binary = unstripped
    validate(binary, corpus)
    out.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            "valgrind",
            "--tool=callgrind",
            f"--callgrind-out-file={out}",
            str(binary),
            "check",
            "-j",
            str(jobs),
            ".",
        ],
        cwd=corpus,
        capture_output=True,
        text=True,
        timeout=3600,
    )
    if not out.exists():
        raise SystemExit(f"valgrind wrote no dump for {corpus}")
    return out


def callgrind_costs(
    dump: Path,
) -> tuple[dict[str, int], dict[tuple[str, str], int]]:
    """Self instructions per function, and how often each call edge was taken.

    A dump is a stream of functions and, under each, the cost of the lines it
    ran and the edges it took. The cost under a `calls=` line is the callee's
    inclusive cost, so it is skipped: what a function costs of itself is what
    its own position lines add up to, which is what removing work changes.

    One function can be written down more than once, with a numbered marker on
    its name, when it holds more than one position range; the marker is taken
    off so the copies add up to the function they are.
    """
    names: dict[str, str] = {}
    self_cost: dict[str, int] = {}
    edges: dict[tuple[str, str], int] = {}
    caller = ""
    callee = ""
    under_edge = False
    for line in dump.read_text(errors="replace").splitlines():
        if line.startswith("fn=") or line.startswith("cfn="):
            is_caller = line.startswith("fn=")
            body = line.split("=", 1)[1]
            found = COMPRESSED_NAME.match(body)
            name = found.group(1) if found else body
            if found and found.group(2):
                names[name] = found.group(2)
            if is_caller:
                caller = name
                callee = ""
            else:
                callee = name
            under_edge = False
            continue
        if line.startswith("calls="):
            if callee:
                count = int(line.split()[0].removeprefix("calls="))
                edges[(caller, callee)] = edges.get((caller, callee), 0) + count
            under_edge = True
            continue
        if not line or not COST_LINE.match(line):
            continue
        if under_edge:
            under_edge = False
            continue
        parts = line.split()
        if len(parts) < 2:
            continue
        self_cost[caller] = self_cost.get(caller, 0) + int(parts[1])
    resolved_names = {fid: INSTANCE_MARKER.sub("", name) for fid, name in names.items()}
    by_name: dict[str, int] = {}
    for fid, cost in self_cost.items():
        name = resolved_names.get(fid, fid)
        by_name[name] = by_name.get(name, 0) + cost
    resolved: dict[tuple[str, str], int] = {}
    for (from_id, to_id), count in edges.items():
        key = (
            resolved_names.get(from_id, from_id),
            resolved_names.get(to_id, to_id),
        )
        resolved[key] = resolved.get(key, 0) + count
    return by_name, resolved


def namespace_of(name: str) -> str:
    """The module a symbol is code of, from the name it was mangled from.

    A release binary is stripped, so a dump attributes most of its functions to
    the binary rather than to a source file, and the namespace is what is left
    to group by. What the standard library, LLVM and the C runtime contribute
    opens a namespace of its own, which keeps the scaffolding a run pays for
    apart from the work the compiler was asked to do.
    """
    found = NAMESPACE.match(name)
    if found:
        return found.group(1)
    if name.startswith(UNSCOPED_OWN):
        return "base"
    return "(unattributed)"


def dump_for(args: argparse.Namespace, corpus: Path) -> Path:
    """The dump a cost command reads, taking one first if it was not given."""
    if args.dump:
        dump = Path(args.dump)
        if not dump.exists():
            raise SystemExit(f"no callgrind dump at {dump}")
        return dump
    out = Path(args.out) if args.out else Path(WORK_DIR) / f"{corpus.name}.cg"
    if not out.is_absolute():
        out = REPO_ROOT / out
    return callgrind_dump(binary_for(args.binary), corpus, args.jobs, out)


def cmd_hotspots(args: argparse.Namespace) -> int:
    """Self instructions grouped by module, from the same dump as costs."""
    corpus = corpus_dir(args.corpus)
    dump = dump_for(args, corpus)
    self_cost, _ = callgrind_costs(dump)
    total = sum(self_cost.values())
    if not total:
        raise SystemExit(f"the dump at {dump} carries no self cost")
    print(f"{corpus.name}: {total:,} instructions, -j {args.jobs}  ({dump})")
    if args.by == "function":
        print(f"{'self':>12} {'share':>7}  function")
        rows = sorted(((cost, name) for name, cost in self_cost.items()), reverse=True)
        for cost, name in rows[: args.limit]:
            print(f"{cost:>12,} {cost / total:>6.2%}  {name[:110]}")
        return 0
    table: dict[str, int] = {}
    symbols: dict[str, int] = {}
    for name, cost in self_cost.items():
        key = namespace_of(name)
        table[key] = table.get(key, 0) + cost
        symbols[key] = symbols.get(key, 0) + 1
    print(f"{'self':>12} {'share':>7} {'symbols':>8}  module")
    for key, cost in sorted(table.items(), key=lambda kv: -kv[1])[: args.limit]:
        print(f"{cost:>12,} {cost / total:>6.2%} {symbols[key]:>8,}  {key}")
    return 0


def cmd_costs(args: argparse.Namespace) -> int:
    """Exact self instructions per function, from a callgrind run."""
    corpus = corpus_dir(args.corpus)
    if args.callees and args.callers:
        raise SystemExit("--callees and --callers read one pattern each")
    dump = dump_for(args, corpus)
    self_cost, edges = callgrind_costs(dump)
    total = sum(self_cost.values())
    if args.callees or args.callers:
        forward = bool(args.callees)
        pattern = args.callees or args.callers
        table: dict[str, int] = {}
        matched = 0
        for (from_name, to_name), count in edges.items():
            here, other = (from_name, to_name) if forward else (to_name, from_name)
            if pattern not in here:
                continue
            matched += count
            table[other] = table.get(other, 0) + count
        side = "callee" if forward else "caller"
        print(
            f"{corpus.name}: {matched:,} calls {side}s of {pattern!r}, -j {args.jobs}"
        )
        print(f"{'calls':>12}  {side}")
        for other, count in sorted(table.items(), key=lambda kv: -kv[1])[: args.limit]:
            print(f"{count:>12,}  {other[:110]}")
        return 0
    calls_in: dict[str, int] = {}
    for (_, to_name), count in edges.items():
        calls_in[to_name] = calls_in.get(to_name, 0) + count
    rows = sorted(((cost, name) for name, cost in self_cost.items()), reverse=True)
    print(f"{corpus.name}: {total:,} instructions, -j {args.jobs}  ({dump})")
    print(f"{'self':>12} {'share':>7} {'calls':>12}  function")
    for cost, name in rows[: args.limit]:
        share = cost / total if total else 0.0
        print(f"{cost:>12,} {share:>6.2%} {calls_in.get(name, 0):>12,}  {name[:100]}")
    return 0


def cmd_diff(args: argparse.Namespace) -> int:
    """What grew between two dumps of one shape taken at two sizes.

    A function that only the larger run pays for is the one a cost that
    scales with the input lives in, and the ranking is by the self cost
    each function added, so the first row is where the next read starts.
    """
    for path in (args.before, args.after):
        if not Path(path).is_file():
            raise SystemExit(f"no callgrind dump at {path}")
    before, _ = callgrind_costs(Path(args.before))
    after, _ = callgrind_costs(Path(args.after))
    total_before = sum(before.values())
    total_after = sum(after.values())
    if not total_before or not total_after:
        raise SystemExit(
            "a dump carries no self cost; take it against a binary that"
            " still has its symbol table"
        )
    names = set(before) | set(after)
    rows = []
    for name in names:
        now = after.get(name, 0)
        if now / total_after < args.floor:
            continue
        was = before.get(name, 0)
        rows.append((now - was, was, now, name))
    print(
        f"{total_before:,} -> {total_after:,} instructions"
        f" ({(total_after - total_before) / total_before:+.1%})"
    )
    print(f"{'delta':>12} {'before':>12} {'after':>12} {'ratio':>7}  function")
    for delta, was, now, name in sorted(rows, reverse=True)[: args.limit]:
        ratio = f"{now / was:.2f}x" if was else "new"
        print(f"{delta:>12,} {was:>12,} {now:>12,} {ratio:>7}  {name[:88]}")
    return 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    # The compiler travels with every subcommand, before or after it: the
    # default here is the fallback, and SUPPRESS in the shared parser keeps a
    # subcommand that was not given one from overwriting it.
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument(
        "--binary",
        default=argparse.SUPPRESS,
        help=f"compiler to measure (default: {DEFAULT_BINARY})",
    )
    parser.add_argument(
        "--binary",
        default=DEFAULT_BINARY,
        help=f"compiler to measure (default: {DEFAULT_BINARY})",
    )
    width = dict(
        type=int,
        default=None,
        help="what a shape's function holds: names, variants, parameters,"
        " or lets (default: the shape's own count; other shapes ignore it)",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    corpus = subparsers.add_parser("corpus", parents=[common], help="write one corpus")
    corpus.add_argument("--shape", default="plain", choices=SHAPES)
    corpus.add_argument("--width", **width)
    corpus.add_argument("--modules", type=int, default=300)
    corpus.add_argument(
        "--main-calls",
        type=int,
        default=0,
        help="calls in main (default: one per module, so main grows with it)",
    )
    corpus.add_argument(
        "--out", help=f"directory to write (default: {WORK_DIR}/<name>)"
    )
    corpus.add_argument(
        "--name", default="", help="directory name under the work directory"
    )
    corpus.set_defaults(func=cmd_corpus)

    scale = subparsers.add_parser(
        "scale", parents=[common], help="instructions per module at several sizes"
    )
    scale.add_argument("--shape", default="plain", choices=SHAPES)
    scale.add_argument("--width", **width)
    scale.add_argument("--sizes", type=int, nargs="+", default=[300, 600, 1200])
    scale.add_argument(
        "--main-calls",
        type=int,
        default=0,
        help="fix main's size, to separate per-item work from package scale",
    )
    subcommand_help = "subcommand to measure, as words: 'check', 'fmt --check', 'lint'"
    scale.add_argument("--jobs", type=int, default=1)
    scale.add_argument("--subcommand", default=DEFAULT_COMMAND, help=subcommand_help)
    scale.set_defaults(func=cmd_scale)

    series = subparsers.add_parser(
        "series",
        parents=[common],
        help="instructions and peak RSS across a series of existing corpora",
    )
    series.add_argument("corpora", nargs="+", help="corpus directories, smallest first")
    series.add_argument(
        "--units",
        type=int,
        nargs="+",
        help="what grows across the series, one number per corpus"
        " (default: the modules each declares)",
    )
    series.add_argument(
        "--unit", default="modules", help="what --units counts, for the heading"
    )
    series.add_argument("--jobs", type=int, default=1)
    series.add_argument("--runs", type=int, default=1, help="runs to take the least of")
    series.add_argument("--subcommand", default=DEFAULT_COMMAND, help=subcommand_help)
    series.set_defaults(func=cmd_series)

    rss = subparsers.add_parser(
        "rss", parents=[common], help="peak RSS per module at several sizes"
    )
    rss.add_argument("--shape", default="plain", choices=SHAPES)
    rss.add_argument("--width", **width)
    rss.add_argument("--sizes", type=int, nargs="+", default=[300, 600, 1200])
    rss.add_argument(
        "--main-calls",
        type=int,
        default=0,
        help="fix main's size, to separate per-item work from package scale",
    )
    rss.add_argument("--jobs", type=int, default=1)
    rss.add_argument("--subcommand", default=DEFAULT_COMMAND, help=subcommand_help)
    rss.add_argument("--runs", type=int, default=3, help="repeats, keeping the low")
    rss.set_defaults(func=cmd_rss)

    profile = subparsers.add_parser(
        "profile",
        parents=[common],
        help="sampled cycles per module at two sizes, from perf",
    )
    profile.add_argument("small")
    profile.add_argument("large")
    profile.add_argument("--runs-small", type=int, default=30)
    profile.add_argument("--runs-large", type=int, default=8)
    profile.add_argument("--jobs", type=int, default=1)
    profile.add_argument(
        "--floor", type=float, default=0.12, help="smallest share to report"
    )
    profile.add_argument("--limit", type=int, default=14, help="symbols to show")
    profile.set_defaults(func=cmd_profile)

    ab = subparsers.add_parser(
        "ab", parents=[common], help="interleaved wall-clock A/B of binaries"
    )
    ab.add_argument("corpus")
    ab.add_argument("binaries", nargs="+")
    ab.add_argument("--jobs", nargs="+", default=["1", "4"])
    ab.add_argument("--reps", type=int, default=5)
    ab.set_defaults(func=cmd_ab)

    instructions_cmd = subparsers.add_parser(
        "instructions",
        parents=[common],
        help="instruction-count A/B of binaries, interleaved, min of reps",
    )
    instructions_cmd.add_argument("corpus")
    instructions_cmd.add_argument("binaries", nargs="+")
    instructions_cmd.add_argument("--jobs", type=int, default=1)
    instructions_cmd.add_argument("--reps", type=int, default=3)
    instructions_cmd.add_argument(
        "--subcommand", default=DEFAULT_COMMAND, help=subcommand_help
    )
    instructions_cmd.set_defaults(func=cmd_instructions)
    callers = subparsers.add_parser(
        "callers",
        parents=[common],
        help="who reaches a symbol, and what runs under it",
    )
    callers.add_argument("corpus", help="corpus directory or name under out/perf")
    callers.add_argument("--symbol", required=True, help="substring to match")
    callers.add_argument("--jobs", type=int, default=1)
    callers.add_argument("--runs", type=int, default=3)
    callers.add_argument("--limit", type=int, default=8)
    callers.set_defaults(func=cmd_callers)

    costs = subparsers.add_parser(
        "costs",
        parents=[common],
        help="exact self instructions per function, from callgrind",
    )
    costs.add_argument("corpus", help="corpus directory or name under out/perf")
    costs.add_argument("--jobs", type=int, default=1)
    costs.add_argument("--limit", type=int, default=20, help="rows to show")
    costs.add_argument("--dump", help="read this callgrind dump instead of running one")
    costs.add_argument(
        "--out",
        default="",
        help=f"where the dump goes (default: {WORK_DIR}/<corpus>.cg)",
    )
    costs.add_argument(
        "--callees", default="", help="how often functions matching this call them"
    )
    costs.add_argument(
        "--callers", default="", help="who calls functions matching this, and how often"
    )
    costs.set_defaults(func=cmd_costs)

    hotspots = subparsers.add_parser(
        "hotspots",
        parents=[common],
        help="the same self instructions grouped by module, from callgrind",
    )
    hotspots.add_argument("corpus", help="corpus directory or name under out/perf")
    hotspots.add_argument("--jobs", type=int, default=1)
    hotspots.add_argument("--limit", type=int, default=16, help="rows to show")
    hotspots.add_argument(
        "--by",
        default="module",
        choices=["module", "function"],
        help="group by namespace, or keep the functions",
    )
    hotspots.add_argument(
        "--dump", help="read this callgrind dump instead of running one"
    )
    hotspots.add_argument(
        "--out",
        default="",
        help=f"where the dump goes (default: {WORK_DIR}/<corpus>.cg)",
    )
    hotspots.set_defaults(func=cmd_hotspots)

    diff = subparsers.add_parser(
        "diff",
        parents=[common],
        help="per-function self cost added between two callgrind dumps",
    )
    diff.add_argument("before", help="the smaller run's callgrind dump")
    diff.add_argument("after", help="the larger run's callgrind dump")
    diff.add_argument("--limit", type=int, default=20, help="rows to show")
    diff.add_argument(
        "--floor",
        type=float,
        default=0.0,
        help="skip functions under this share of the after run's cost",
    )
    diff.set_defaults(func=cmd_diff)
    determinism = subparsers.add_parser(
        "determinism",
        parents=[common],
        help="one emitted-IR hash across job counts and repeats",
    )
    determinism.add_argument("corpus")
    determinism.add_argument("--jobs", nargs="+", default=["1", "4", "8", "default"])
    determinism.add_argument("--reps", type=int, default=3)
    determinism.set_defaults(func=cmd_determinism)

    args = parser.parse_args()
    # --name only exists for corpus, and a missing one derives a directory name.
    if args.command == "corpus" and not args.name:
        args.name = corpus_name(args.shape, args.modules, args.main_calls, args.width)
    return args


def main() -> int:
    args = parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
