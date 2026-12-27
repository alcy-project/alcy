#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""The union of checks a contributor runs before pushing.

Every command here is one CI asks in its own job. The flags skip a
check whose tool a machine lacks, and a skipped check refuses or says
so rather than passing in silence. `./tools/check.py` is the entry point
the documentation names.
"""

import argparse
import os
import shutil
import subprocess
import sys

from utils import timing
from utils.paths import project_root_dir


def python_runner() -> list[str]:
    """The prefix that runs the other tools, or nothing if none works."""
    if shutil.which("uv") is not None:
        return ["uv", "run"]
    if shutil.which("python3") is not None:
        return ["python3"]
    sys.exit("error: uv or python3 is required to run this script")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Run every local check, in the order CI asks them."
    )
    parser.add_argument(
        "--nix",
        action="store_true",
        help="run all checks in a nix develop environment; the wasm checks "
        "need the .#wasm shell, which carries Emscripten",
    )
    parser.add_argument(
        "--no-wasm",
        action="store_true",
        help="skip the WebAssembly checks: the emscripten build, the "
        "direct-backend acceptance, and the playground smoke (they need "
        "Emscripten, wasmtime, and bun)",
    )
    parser.add_argument(
        "--no-release",
        action="store_true",
        help="skip the checks that run the release build: the tests, the "
        "e2e cases, and the exe programs",
    )
    parser.add_argument(
        "--no-sanitize",
        action="store_true",
        help="skip the sanitized build of the exe cases (needs clang, and "
        "roughly doubles their runtime)",
    )
    parser.add_argument(
        "--no-qemu-riscv64",
        action="store_true",
        help="skip the riscv64 program cases (needs clang and qemu-user)",
    )
    parser.add_argument(
        "--no-qemu-aarch64",
        action="store_true",
        help="skip the aarch64 program cases (needs clang and qemu-user)",
    )
    parser.add_argument(
        "--no-coverage",
        action="store_true",
        help="skip the coverage ratchet (needs llvm-cov, and rebuilds the "
        "tests and the compiler with instrumentation)",
    )
    parser.add_argument(
        "--static-only",
        action="store_true",
        help="run the checks that read the tree — spelling, TOML, "
        "ast-grep, Markdown, workflows, ruff, the ASCII purity of the "
        "sources, the spec and template tables, and the tree "
        "formatting — and stop before anything that builds or reads a "
        "build product. This is the set the pre-commit hook runs",
    )
    parser.add_argument(
        "--no-opt-diff",
        action="store_true",
        help="skip the optimizer soundness and build-time gate",
    )
    parser.add_argument(
        "--no-perf",
        action="store_true",
        help="skip the instruction-count perf gates",
    )
    parser.add_argument(
        "--no-grammar",
        action="store_true",
        help="skip the tree-sitter checks (needs the tree-sitter CLI)",
    )
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    # The absolute path survives the chdir below, which is what the nix
    # re-exec needs to find this script again from inside the shell.
    script = os.path.abspath(__file__)
    os.chdir(project_root_dir)
    py = python_runner()

    def run(*command: str, quiet: bool = False) -> None:
        """One check: the first failure is where the run stops.

        A quiet check holds the tool's output back and prints it only
        with the failure it belongs to: the rule tests and the linters
        have nothing per-run to say on a clean tree. Stderr a pass
        leaves behind still prints — it is a warning, not noise.
        """
        # The boundary names the check before its output, so a silent check
        # and a talkative one read as steps of one run rather than as
        # stray output.
        label = " ".join(command)
        print(f"==> {label}", flush=True)
        proc = subprocess.run(list(command), capture_output=quiet, text=True)
        timing.mark(label)
        if quiet and proc.stderr:
            sys.stderr.write(proc.stderr)
        if quiet and proc.returncode != 0 and proc.stdout:
            print(proc.stdout, end="")
        status = "ok" if proc.returncode == 0 else "FAILED"
        print(f"==> {status}: {label}", flush=True)
        if proc.returncode != 0:
            sys.exit(f"error: check failed: {label}")

    def tool(script: str, *flags: str) -> None:
        run(*py, f"./tools/{script}", *flags)

    def refuse(name: str, hint: str) -> None:
        sys.exit(f"error: {name} not found; {hint}")

    if args.nix and not os.environ.get("IN_NIX_SHELL"):
        # Enter the nix develop shell when asked, so the tool checks
        # below see the shell's tools rather than the host's: bun lives
        # in the default shell and emcc and wasmtime in the .#wasm one.
        # Asking for the shell and not having nix is refused rather than
        # run outside the shell it asked for.
        if shutil.which("nix") is None:
            sys.exit("error: nix not found; install nix first (or drop --nix)")
        os.execvp(
            "nix",
            ["nix", "develop", "-c", "uv", "run", "python", script, *sys.argv[1:]],
        )

    # The wasm checks are on by default, so a missing tool is worth saying
    # now rather than after every other check has run.
    if not args.no_wasm:
        if shutil.which("emcc") is None:
            refuse(
                "emcc",
                "install Emscripten, or run from the .#wasm nix shell, "
                "or pass --no-wasm",
            )
        if shutil.which("wasmtime") is None:
            refuse("wasmtime", "install wasmtime first (or pass --no-wasm)")

    if shutil.which("typos") is None:
        # The other optional tools here either refuse or say so; `typos`
        # was the one that skipped in silence, which is the one way a
        # skipped check can be mistaken for a check that passed.
        print(
            "note: typos not on PATH, so the spell check did not run",
            file=sys.stderr,
        )
    else:
        run("typos")

    # The checks below read the tree rather than build it. Each names
    # the tool it could not find: a check that does not run must not
    # read as one that passed.
    if shutil.which("taplo") is None:
        print(
            "note: taplo not on PATH, so the TOML check did not run",
            file=sys.stderr,
        )
    else:
        # The default log lists every file the glob collected; the
        # errors that matter are the level RUST_LOG keeps.
        run("env", "RUST_LOG=error", "taplo", "fmt", "--check")

    if py[0] == "uv":
        run(*py, "ast-grep", "test", quiet=True)
        run(*py, "ast-grep", "scan", "--error", "src", quiet=True)
        run(*py, "rumdl", "check", ".", quiet=True)
        run(*py, "ruff", "check", "tools", quiet=True)
        run(*py, "ruff", "format", "--check", "tools", quiet=True)
        run(*py, "jactionlint", quiet=True)
    else:
        print(
            "note: uv not found, so the rule, Markdown, "
            "Python and workflow checks did not run",
            file=sys.stderr,
        )

    # A byte outside ASCII never lands in a diagnostic the compiler
    # prints or a terminal the reader runs, so the sources the tree
    # carries are held to the one encoding.
    tool("check_ascii.py")

    # The specification is what a program is written against, and the
    # compiler is how this one happens to implement it. That boundary is
    # prose in `docs/spec/overview.md` and a check here, since a
    # reference that creeps in is the kind of thing nobody notices until
    # the thing it names moves.
    tool("check_spec.py")
    tool("check_templates.py")

    tool("format.py", "--dry-run")

    if args.static_only:
        # The build-free set is the whole gate a commit hook needs;
        # everything past this point builds or reads build products.
        print("check ok")
        return 0

    if args.nix:
        release_subdir = "build_release_nix"
        debug_subdir = "build_nix"
        wasm_subdir = "build_wasm_nix"
    else:
        release_subdir = "build_release"
        debug_subdir = "build"
        wasm_subdir = "build_wasm"

    tool("build.py", "--target=all", "--mode=debug", f"--build-subdir={debug_subdir}")
    tool("run.py", "--target=tests", "--mode=debug", f"--build-subdir={debug_subdir}")
    tool(
        "build.py", "--target=all", "--mode=release", f"--build-subdir={release_subdir}"
    )

    # Every target operating system is configured, not built: a toolchain
    # definition that cannot produce one of them fails here rather than
    # when a platform reaches it. Gn gen is all this asks for, so the
    # answer costs a minute and needs none of the binaries above.
    tool("cross.py", "--gen-only")

    tool("verify_static_linkage.py", f"--build-dir=out/{debug_subdir}")
    tool("verify_static_linkage.py", f"--build-dir=out/{release_subdir}")

    # The standard library carries its own tests beside the definitions
    # they cover, so the project is a program the compiler runs
    # rather than a corpus it reads.
    tool("check_stdlib_tests.py", f"--build-subdir={debug_subdir}")

    # The generated Unicode tables are tracked in-tree; --check proves
    # they still match the generator and the vendored UCD files.
    tool("gen_unicode_tables.py", "--check")

    # The Unicode support in std is held to the vendored UCD projects:
    # NormalizationTest and GraphemeBreakTest run against the real
    # files, not against spot cases.
    tool("check_unicode.py", f"--build-subdir={debug_subdir}")

    # The standard library must check clean under every configuration
    # the toolchain defaults to, on the host that runs this: a target
    # that only fails on another machine is how a broken arm ends up
    # shipped to the machines that have it.
    tool("check_std_targets.py", f"--build-subdir={debug_subdir}")

    tool("check_borrow_rules.py", f"--build-subdir={debug_subdir}")

    # Lint gate: std (project), samples, and e2e success cases must be
    # clean under --deny-warnings. A rule that fires is answered by
    # fixing the source or a reasoned #[allow] on the item that owns it.
    tool("check_stdlib_lint.py", f"--build-subdir={debug_subdir}")

    # The language server is a process an editor talks to over a pipe, so
    # its check drives the built binary through one session: the framing,
    # the diagnostics, and the formatter edit are one path, not three
    # units the project already covers separately.
    tool("check_lsp.py", f"--build-subdir={debug_subdir}")

    # The samples run through the harness the cases above use, so a
    # program kept as an example is also one that still compiles and
    # still prints what it says it prints. Here rather than with the
    # cases because these are read as much as run, and a sample that is
    # wrong is a documentation fault.
    tool(
        "check_cases.py",
        f"--build-subdir={debug_subdir}",
        "--cases-root=samples",
        "--steps=cli,program",
    )

    tool("check_cases.py", "--steps=cli", f"--build-subdir={debug_subdir}")

    # The native direct backend is a second lowering of the program
    # cases: the same sources and expectations, but linked from the
    # objects it emits itself rather than through LLVM. This is the
    # path a native debug build takes by default.
    tool(
        "check_cases.py",
        f"--build-subdir={debug_subdir}",
        "--steps=program",
        "--backend=direct",
    )

    # The compile-time evaluator, over the acceptance corpus: every
    # case that compiles is evaluated function by function, and a
    # construct the lowering emits that the interpreter refuses
    # without declaring it
    # fails here. Both the IR writer and the census read the release
    # binaries: the unoptimized IR they exchange is the same, and an
    # instrumented census spent minutes under ASan doing the same walk a
    # release binary finishes in seconds.
    tool("check_comp.py", f"--build-subdir={release_subdir}")

    # The formatter's own check, over every source rather than a sample:
    # the tree is what it would write, formatting formatted output
    # changes nothing, and the compiler's verdict about a file survives
    # its formatting.
    tool("check_fmt.py", f"--build-subdir={debug_subdir}")

    if not args.no_grammar:
        # The tree-sitter grammar is a second reading of the language,
        # so it is checked against the first: its own corpus here, and
        # every .al file in the repository against the binary the checks
        # above just built. It needs no toolchain beyond the CLI, which
        # is why the grammar half is not behind the build.
        if shutil.which("tree-sitter") is None:
            refuse("tree-sitter", "pass --no-grammar to skip")
        tool("check_treesitter.py", "--grammar")
        tool(
            "check_treesitter.py",
            "--differential",
            f"--build-subdir={release_subdir}",
        )

    if not args.no_sanitize:
        # The same cases again through --emit=llvm-ir, so the code Alcy
        # generates is compiled by an external toolchain that can
        # instrument it. Slow, and refused rather than skipped where
        # clang is absent: naming the flag is the difference between a
        # check somebody can work with and one they have to read the
        # source of to get past.
        if shutil.which("clang") is None:
            refuse("clang", "pass --no-sanitize to skip")
        tool(
            "check_cases.py",
            f"--build-subdir={debug_subdir}",
            "--steps=program",
            "--mode=sanitized",
        )

    for arch, skip_flag in (
        ("riscv64", args.no_qemu_riscv64),
        ("aarch64", args.no_qemu_aarch64),
    ):
        if skip_flag:
            continue
        # Each freestanding direct backend is another lowering of the
        # same exe cases: freestanding objects linked by clang and run
        # under qemu-user.
        if shutil.which("clang") is None:
            refuse("clang", f"pass --no-qemu-{arch} to skip")
        if shutil.which(f"qemu-{arch}") is None:
            refuse(
                f"qemu-{arch}",
                f"install qemu-user or pass --no-qemu-{arch}",
            )
        tool(
            "check_cases.py",
            f"--build-subdir={debug_subdir}",
            "--steps=program",
            f"--mode=qemu-{arch}",
        )

    if not args.no_wasm:
        tool(
            "run.py",
            "--target=tests",
            "--mode=debug",
            f"--build-subdir={wasm_subdir}",
            "--target-os=emscripten",
        )

        # The direct wasm backend's acceptance: the host compiler emits
        # the module and wasmtime runs it under WASI. That is the half of the
        # wasm story the emscripten build above cannot ask, and CI runs
        # it in every matrix entry, so the local check asks it too.
        tool(
            "check_cases.py",
            f"--build-subdir={debug_subdir}",
            "--cases-root=e2e/wasm",
            "--steps=cli,program",
            "--mode=wasm",
        )

        # The direct backend is a second lowering of the exe programs too:
        # the same sources against the same expectations, with an
        # interpreter where the other arm links an executable. A construct
        # the two lowerings disagree about shows up here and nowhere else.
        tool(
            "check_cases.py",
            f"--build-subdir={debug_subdir}",
            "--steps=program",
            "--mode=wasm",
        )

        # The playground carries no LLVM and no tests, so it is its own
        # configure; the smoke is what says the artifact a site loads
        # runs.
        playground_subdir = f"{wasm_subdir}_playground"
        tool(
            "build.py",
            "--target=playground",
            "--mode=debug",
            f"--build-subdir={playground_subdir}",
            "--target-os=emscripten",
            '--gn-arg=alcy_backends=["direct"] alcy_direct_targets=["wasm32"]',
        )
        tool("check_playground.py", f"--build-subdir={playground_subdir}")

    if not args.no_release:
        # A bug only the release build has -- a DCHECK whose side effect
        # the release build drops, an optimization the debug build never
        # runs -- is invisible to every check below that reads the debug
        # build, so the release binary answers the same three questions
        # here: the unit tests, the e2e cases, and the exe programs.
        tool(
            "run.py",
            "--target=tests",
            "--mode=release",
            f"--build-subdir={release_subdir}",
        )
        tool("check_cases.py", "--steps=cli", f"--build-subdir={release_subdir}")
        tool("check_cases.py", "--steps=program", f"--build-subdir={release_subdir}")

    # An optimization that changes a program's answer is a soundness
    # bug, and an optimization that makes generation much slower is a
    # regression even when the answer is right. The first gate builds
    # every case twice; the other two build the base revision in their
    # own worktree and compare instruction counts against HEAD. On a
    # clean main checkout there is no base to compare against, and
    # the perf gates skip themselves.
    if not args.no_opt_diff:
        tool("check_opt_diff.py", f"--build-subdir={debug_subdir}")
    if not args.no_perf:
        tool("check_perf.py")
        tool("check_codegen_perf.py")

    # The guide's generator has its own tests and its own no-LLVM build.
    # A change to the compiler's source can break the site's tests without
    # breaking any of the compiler's, so the site workflow asks this too;
    # asking it here means the answer arrives before the change is pushed.
    tool("site.py", "test")

    # Lint reuses the debug build's compile database: a dedicated GN
    # tree would install its own copy of LLVM for the same bytes.
    tool("lint.py", f"--build-subdir={debug_subdir}")

    if not args.no_coverage:
        # The coverage ratchet rebuilds instrumented binaries, so it
        # runs after the format and lint checks and reuses its own output
        # directory. Skip with --no-coverage when llvm-cov is absent.
        if shutil.which("llvm-cov") is None:
            refuse("llvm-cov", "pass --no-coverage to skip")
        tool("check_coverage.py")

    # The benchmark harness's own smoke: every case present, every
    # sample counted, a figure above zero. It judges shape and not
    # timing, so it runs anywhere, and CI asks it as its own job.
    tool("bench_compiler.py", "smoke", f"--build-subdir={debug_subdir}")

    print("check ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
