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
from collections.abc import Callable, Generator
from dataclasses import dataclass

from utils import timing
from utils.paths import project_root_dir


def python_runner() -> list[str]:
    """The prefix that runs the other tools, or nothing if none works."""
    if shutil.which("uv") is not None:
        return ["uv", "run"]
    if shutil.which("python3") is not None:
        return ["python3"]
    sys.exit("error: uv or python3 is required to run this script")


@dataclass(frozen=True)
class Step:
    """One check: a short name for the failure summary, and the call itself."""

    label: str
    check: Callable[[], bool]


def report_failures(failed: list[str]) -> None:
    """Name the checks that failed, one per line, over the run's tail."""
    print("error: the following checks failed:", file=sys.stderr)
    for label in failed:
        print(f"  - {label}", file=sys.stderr)


def run_steps(steps) -> list[str]:
    """Run a phase of checks and collect the labels that failed.

    In the default mode a failure exits inside the check and this function
    never returns; under --no-fail-fast every check runs and the failures
    come back as labels.
    """
    failed: list[str] = []
    for step in steps:
        if not step.check():
            failed.append(step.label)
    return failed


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
        "--no-fail-fast",
        action="store_true",
        help="run every check anyway: static, builds, and the checks after "
        "them all run even when one fails; only a build failure stops the "
        "checks that depend on it. The failures are named at the end. The "
        "default stops at the first failure",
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

    def run(*command: str, quiet: bool = False) -> bool:
        """One check: the first failure is where the run stops.

        A quiet check holds the tool's output back and prints it only
        with the failure it belongs to: the rule tests and the linters
        have nothing per-run to say on a clean tree. Stderr a pass
        leaves behind still prints — it is a warning, not noise. Returns
        True on success; under --no-fail-fast a failure is collected
        instead of stopped.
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
        ok = proc.returncode == 0
        print(f"==> {'ok' if ok else 'FAILED'}: {label}", flush=True)
        if not ok:
            if not args.no_fail_fast:
                sys.exit(f"error: check failed: {label}")
        return ok

    def tool(script: str, *flags: str, quiet: bool = False) -> bool:
        """A tools/ check, with the runner's prefix; quiet when the tool
        has nothing per-run to say on a clean tree."""
        return run(*py, f"./tools/{script}", *flags, quiet=quiet)

    def uv_tool(*command: str) -> bool:
        """A uv-run tool whose output is noise on a clean tree."""
        return run(*py, *command, quiet=True)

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

    # --- The static phase: the checks that read the tree ------------------

    def static_phase() -> Generator[Step]:
        """Everything that reads the tree. Ordered exactly as CI asks:
        refusals and notes fire as the phase is drawn, not up front."""
        if shutil.which("typos") is not None:
            yield Step("typos", lambda: run("typos"))
        else:
            # The other optional tools here either refuse or say so;
            # `typos` was the one that skipped in silence, which is the
            # one way a skipped check can be mistaken for a check that
            # passed.
            print(
                "note: typos not on PATH, so the spell check did not run",
                file=sys.stderr,
            )
        if shutil.which("taplo") is not None:
            # The default log lists every file the glob collected; the
            # errors that matter are the level RUST_LOG keeps.
            yield Step(
                "taplo",
                lambda: run("env", "RUST_LOG=error", "taplo", "fmt", "--check"),
            )
        else:
            print(
                "note: taplo not on PATH, so the TOML check did not run",
                file=sys.stderr,
            )
        if py[0] == "uv":
            yield Step("ast-grep test", lambda: uv_tool("ast-grep", "test"))
            yield Step(
                "ast-grep scan",
                lambda: uv_tool("ast-grep", "scan", "--error", "src"),
            )
            yield Step("rumdl", lambda: uv_tool("rumdl", "check", "."))
            yield Step("ruff check", lambda: uv_tool("ruff", "check", "tools"))
            yield Step(
                "ruff format",
                lambda: uv_tool("ruff", "format", "--check", "tools"),
            )
            yield Step("jactionlint", lambda: uv_tool("jactionlint"))
        else:
            print(
                "note: uv not found, so the rule, Markdown, "
                "Python and workflow checks did not run",
                file=sys.stderr,
            )
        # A byte outside ASCII never lands in a diagnostic the compiler
        # prints or a terminal the reader runs, so the sources the tree
        # carries are held to the one encoding.
        yield Step("ascii", lambda: tool("check_ascii.py"))
        # The spec is what a program is written against, and the compiler
        # is how this one happens to implement it: a reference that creeps
        # in is the kind of thing nobody notices until the thing it names
        # moves.
        yield Step("spec", lambda: tool("check_spec.py"))
        yield Step("templates", lambda: tool("check_templates.py"))
        yield Step("format", lambda: tool("format.py", "--dry-run"))

    static_failed = run_steps(static_phase())

    if args.static_only:
        # The build-free set is the whole gate a commit hook needs;
        # everything past this point builds or reads build products.
        if static_failed:
            report_failures(static_failed)
            return 1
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

    # --- The build phase: the three builds and the config check ----------

    def build_phase():
        """The builds every other artifact-reading check rests on, then
        the cross config, which no binaries at all."""
        return [
            Step(
                "debug build",
                lambda: tool(
                    "build.py",
                    "--target=all",
                    "--mode=debug",
                    f"--build-subdir={debug_subdir}",
                ),
            ),
            Step(
                "debug tests",
                lambda: tool(
                    "run.py",
                    "--target=tests",
                    "--mode=debug",
                    f"--build-subdir={debug_subdir}",
                ),
            ),
            Step(
                "release build",
                lambda: tool(
                    "build.py",
                    "--target=all",
                    "--mode=release",
                    f"--build-subdir={release_subdir}",
                ),
            ),
        ]

    # Every target operating system is configured, not built: a toolchain
    # definition that cannot produce one of them fails here rather than
    # when a platform reaches it. Gn gen is all this asks for, so the
    # answer costs a minute and needs none of the binaries above.
    cross_config = Step("cross config", lambda: tool("cross.py", "--gen-only"))

    build_failed = []
    for step in build_phase():
        if not step.check():
            build_failed.append(step.label)
    config_failed = []
    if not cross_config.check():
        config_failed.append(cross_config.label)

    # The build-dependent checks below would fail on nothing that built,
    # so a build failure stops the run here rather than reporting noise;
    # the config check lives above this line because it needs nothing.
    if args.no_fail_fast and build_failed:
        print(
            f"error: build failed: {', '.join(build_failed)}",
            file=sys.stderr,
        )
        return 1

    # --- The independent phase: everything else --------------------------

    def independent_phase():
        steps = [
            Step(
                "verify static linkage (debug)",
                lambda: tool(
                    "verify_static_linkage.py", f"--build-dir=out/{debug_subdir}"
                ),
            ),
            Step(
                "verify static linkage (release)",
                lambda: tool(
                    "verify_static_linkage.py",
                    f"--build-dir=out/{release_subdir}",
                ),
            ),
            # The standard library carries its own tests beside the
            # definitions they cover, so the project is a program the
            # compiler runs rather than a corpus it reads.
            Step(
                "stdlib tests",
                lambda: tool("check_stdlib_tests.py", f"--build-subdir={debug_subdir}"),
            ),
            # The generated Unicode tables are tracked in-tree; --check
            # proves they still match the generator and the vendored UCD
            # files.
            Step(
                "unicode tables",
                lambda: tool("gen_unicode_tables.py", "--check"),
            ),
            # The Unicode support in std is held to the vendored UCD
            # projects: NormalizationTest and GraphemeBreakTest run
            # against the real files, not against spot cases.
            Step(
                "unicode support",
                lambda: tool("check_unicode.py", f"--build-subdir={debug_subdir}"),
            ),
            # The standard library must check clean under every
            # configuration the toolchain defaults to, on the host that
            # runs this: a target that only fails on another machine is
            # how a broken arm ends up shipped to the machines that have it.
            Step(
                "std targets",
                lambda: tool("check_std_targets.py", f"--build-subdir={debug_subdir}"),
            ),
            Step(
                "borrow rules",
                lambda: tool("check_borrow_rules.py", f"--build-subdir={debug_subdir}"),
            ),
            # Lint gate: std (project), samples, and e2e success cases
            # must be clean under --deny-warnings. A rule that fires is
            # answered by fixing the source or a reasoned #[allow] on
            # the item that owns it.
            Step(
                "stdlib lint",
                lambda: tool("check_stdlib_lint.py", f"--build-subdir={debug_subdir}"),
            ),
            # The language server is a process an editor talks to over a
            # pipe, so its check drives the built binary through one
            # session: the framing, the diagnostics, and the formatter
            # edit are one path, not three units the project already
            # covers separately.
            Step(
                "language server",
                lambda: tool("check_lsp.py", f"--build-subdir={debug_subdir}"),
            ),
            # The samples run through the harness the cases above use, so
            # a program kept as an example is also one that still
            # compiles and still prints what it says it prints. Here
            # rather than with the cases because these are read as much
            # as run, and a sample that is wrong is a documentation
            # fault.
            Step(
                "samples",
                lambda: tool(
                    "check_cases.py",
                    f"--build-subdir={debug_subdir}",
                    "--cases-root=samples",
                    "--steps=cli,program",
                ),
            ),
            Step(
                "cli cases",
                lambda: tool(
                    "check_cases.py",
                    "--steps=cli",
                    f"--build-subdir={debug_subdir}",
                ),
            ),
            # The native direct backend is a second lowering of the
            # program cases: the same sources and expectations, but
            # linked from the objects it emits itself rather than
            # through LLVM. This is the path a native debug build takes
            # by default.
            Step(
                "direct backend cases",
                lambda: tool(
                    "check_cases.py",
                    f"--build-subdir={debug_subdir}",
                    "--steps=program",
                    "--backend=direct",
                ),
            ),
            # The compile-time evaluator, over the acceptance corpus:
            # every case that compiles is evaluated function by
            # function, and a construct the lowering emits that the
            # interpreter refuses without declaring it fails here. Both
            # the IR writer and the census read the release binaries:
            # the unoptimized IR they exchange is the same, and an
            # instrumented census spent minutes under ASan doing the
            # same walk a release binary finishes in seconds.
            Step(
                "compile-time evaluator",
                lambda: tool("check_comp.py", f"--build-subdir={release_subdir}"),
            ),
            # The formatter's own check, over every source rather than a
            # sample: the tree is what it would write, formatting
            # formatted output changes nothing, and the compiler's
            # verdict about a file survives its formatting.
            Step(
                "formatter check",
                lambda: tool("check_fmt.py", f"--build-subdir={debug_subdir}"),
            ),
        ]
        if not args.no_grammar:
            # The tree-sitter grammar is a second reading of the
            # language, so it is checked against the first: its own
            # corpus here, and every .al file in the repository against
            # the binary the checks above just built. It needs no
            # toolchain beyond the CLI, which is why the grammar half
            # is not behind the build.
            def grammar():
                if shutil.which("tree-sitter") is None:
                    refuse("tree-sitter", "pass --no-grammar to skip")
                return tool("check_treesitter.py", "--grammar")

            steps.append(Step("grammar corpus", grammar))
            steps.append(
                Step(
                    "grammar differential",
                    lambda: tool(
                        "check_treesitter.py",
                        "--differential",
                        f"--build-subdir={release_subdir}",
                    ),
                )
            )
        if not args.no_sanitize:
            # The same cases again through --emit=llvm-ir, so the code
            # Alcy generates is compiled by an external toolchain that
            # can instrument it. Slow, and refused rather than skipped
            # where clang is absent: naming the flag is the difference
            # between a check somebody can work with and one they have
            # to read the source of to get past.
            def sanitized():
                if shutil.which("clang") is None:
                    refuse("clang", "pass --no-sanitize to skip")
                return tool(
                    "check_cases.py",
                    f"--build-subdir={debug_subdir}",
                    "--steps=program",
                    "--mode=sanitized",
                )

            steps.append(Step("sanitized cases", sanitized))
        for arch, skip_flag in (
            ("riscv64", args.no_qemu_riscv64),
            ("aarch64", args.no_qemu_aarch64),
        ):
            if skip_flag:
                continue

            # Each freestanding direct backend is another lowering of
            # the same exe cases: freestanding objects linked by clang
            # and run under qemu-user.
            def qemu_cases(arch=arch):
                if shutil.which("clang") is None:
                    refuse("clang", f"pass --no-qemu-{arch} to skip")
                if shutil.which(f"qemu-{arch}") is None:
                    refuse(
                        f"qemu-{arch}",
                        f"install qemu-user or pass --no-qemu-{arch}",
                    )
                return tool(
                    "check_cases.py",
                    f"--build-subdir={debug_subdir}",
                    "--steps=program",
                    f"--mode=qemu-{arch}",
                )

            steps.append(Step(f"qemu-{arch} cases", qemu_cases))
        if not args.no_wasm:
            steps.append(
                Step(
                    "wasm tests",
                    lambda: tool(
                        "run.py",
                        "--target=tests",
                        "--mode=debug",
                        f"--build-subdir={wasm_subdir}",
                        "--target-os=emscripten",
                    ),
                )
            )
            # The direct wasm backend's acceptance: the host compiler
            # emits the module and wasmtime runs it under WASI. That is
            # the half of the wasm story the emscripten build above
            # cannot ask, and CI runs it in every matrix entry, so the
            # local check asks it too.
            steps.append(
                Step(
                    "wasm direct cases",
                    lambda: tool(
                        "check_cases.py",
                        f"--build-subdir={debug_subdir}",
                        "--cases-root=e2e/wasm",
                        "--steps=cli,program",
                        "--mode=wasm",
                    ),
                )
            )
            # The direct backend is a second lowering of the exe
            # programs too: the same sources against the same
            # expectations, with an interpreter where the other arm
            # links an executable. A construct the two lowerings
            # disagree about shows up here and nowhere else.
            steps.append(
                Step(
                    "wasm program cases",
                    lambda: tool(
                        "check_cases.py",
                        f"--build-subdir={debug_subdir}",
                        "--steps=program",
                        "--mode=wasm",
                    ),
                )
            )
            # The playground carries no LLVM and no tests, so it is
            # its own configure; the smoke is what says the artifact a
            # site loads runs.
            playground_subdir = f"{wasm_subdir}_playground"
            steps.append(
                Step(
                    "playground build",
                    lambda: tool(
                        "build.py",
                        "--target=playground",
                        "--mode=debug",
                        f"--build-subdir={playground_subdir}",
                        "--target-os=emscripten",
                        '--gn-arg=alcy_backends=["direct"] '
                        'alcy_direct_targets=["wasm32"]',
                    ),
                )
            )
            steps.append(
                Step(
                    "playground smoke",
                    lambda: tool(
                        "check_playground.py",
                        f"--build-subdir={playground_subdir}",
                    ),
                )
            )
        if not args.no_release:
            # A bug only the release build has -- a DCHECK whose side
            # effect the release build drops, an optimization the debug
            # build never runs -- is invisible to every check below
            # that reads the debug build, so the release binary answers
            # the same three questions here: the unit tests, the e2e
            # cases, and the exe programs.
            steps.append(
                Step(
                    "release tests",
                    lambda: tool(
                        "run.py",
                        "--target=tests",
                        "--mode=release",
                        f"--build-subdir={release_subdir}",
                    ),
                )
            )
            steps.append(
                Step(
                    "release cli cases",
                    lambda: tool(
                        "check_cases.py",
                        "--steps=cli",
                        f"--build-subdir={release_subdir}",
                    ),
                )
            )
            steps.append(
                Step(
                    "release program cases",
                    lambda: tool(
                        "check_cases.py",
                        "--steps=program",
                        f"--build-subdir={release_subdir}",
                    ),
                )
            )
        # An optimization that changes a program's answer is a
        # soundness bug, and an optimization that makes generation
        # much slower is a regression even when the answer is right.
        # The first gate builds every case twice; the other two build
        # the base revision in their own worktree and compare
        # instruction counts against HEAD. On a clean main checkout
        # there is no base to compare against, and the perf gates
        # skip themselves.
        if not args.no_opt_diff:
            steps.append(
                Step(
                    "optimizer soundness",
                    lambda: tool("check_opt_diff.py", f"--build-subdir={debug_subdir}"),
                )
            )
        if not args.no_perf:
            steps.append(Step("perf gates", lambda: tool("check_perf.py")))
            steps.append(Step("codegen perf", lambda: tool("check_codegen_perf.py")))
        # The guide's generator has its own tests and its own no-LLVM
        # build. A change to the compiler's source can break the site's
        # tests without breaking any of the compiler's, so the site
        # workflow asks this too; asking it here means the answer arrives
        # before the change is pushed.
        steps.append(Step("site tests", lambda: tool("site.py", "test")))
        # Lint reuses the debug build's compile database: a dedicated
        # GN tree would install its own copy of LLVM for the same bytes.
        steps.append(
            Step(
                "lint",
                lambda: tool("lint.py", f"--build-subdir={debug_subdir}"),
            )
        )
        if not args.no_coverage:
            # The coverage ratchet rebuilds instrumented binaries, so
            # it runs after the format and lint checks and reuses its
            # own output directory. Skip with --no-coverage when
            # llvm-cov is absent.
            def coverage():
                if shutil.which("llvm-cov") is None:
                    refuse("llvm-cov", "pass --no-coverage to skip")
                return tool("check_coverage.py")

            steps.append(Step("coverage ratchet", coverage))
        # The benchmark harness's own smoke: every case present, every
        # sample counted, a figure above zero. It judges shape and not
        # timing, so it runs anywhere, and CI asks it as its own job.
        steps.append(
            Step(
                "bench smoke",
                lambda: tool(
                    "bench_compiler.py",
                    "smoke",
                    f"--build-subdir={debug_subdir}",
                ),
            )
        )
        return steps

    failed_rest = run_steps(independent_phase())

    all_failed = static_failed + config_failed + failed_rest
    if all_failed:
        report_failures(all_failed)
        return 1
    print("check ok")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\nInterrupted by user. Exiting immediately...", file=sys.stderr)
        os._exit(130)
