#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

import format
import gn_check
import header_license
from utils import timing
from utils.command import run_commands_in_parallel
from utils.paths import (
    excluded_source_dirs,
    out_dir,
    project_root_dir,
    project_source_dirs,
)
from utils.source import (
    compile_unit_extensions,
    header_extensions,
    source_extensions,
)

from build import build


def git_output(args: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args], cwd=project_root_dir, capture_output=True, text=True
    )


def git_paths(output: str) -> list[str]:
    """Git's slash-separated names in the form target_files spells them."""
    return sorted({p.replace("/", os.sep) for p in output.splitlines() if p})


def git_staged_files() -> list[str] | None:
    """Paths staged for the next commit, deletions aside."""
    staged = git_output(["diff", "--cached", "--name-only", "--diff-filter=ACMR", "--"])
    if staged.returncode != 0:
        print(f"git diff --cached failed: {staged.stderr.strip()}", file=sys.stderr)
        return None
    paths = git_paths(staged.stdout)
    # clang-tidy reads the file on disk, not the blob in the index. A
    # partially staged file is checked as it sits in the working tree, so
    # say so rather than letting the reader assume the staged bytes were
    # the ones linted.
    unstaged = git_output(["diff", "--name-only", "--diff-filter=ACMR", "--"])
    if unstaged.returncode == 0:
        dirty = set(paths) & set(git_paths(unstaged.stdout))
        if dirty:
            print(
                f"lint: {len(dirty)} staged file(s) have unstaged edits; "
                "checking the working-tree copy",
                file=sys.stderr,
            )
    return paths


def branch_changed_base() -> str:
    """The closest commit HEAD forked from, or HEAD when there is none.

    Candidates are every spelling of the integration branch; the one whose
    merge base is nearest HEAD is taken, because a stale branch and a
    branch that has already absorbed this one name different commits and
    only the nearest is "where my work starts". Falling back to HEAD keeps
    an already-merged branch from reporting main's own commits as changes.
    """
    best = "HEAD"
    best_count: int | None = None
    for candidate in ("origin/main", "main", "origin/master", "master"):
        found = git_output(["rev-parse", "--verify", "--quiet", candidate])
        if found.returncode != 0:
            continue
        merge_base = git_output(["merge-base", "HEAD", candidate])
        if merge_base.returncode != 0 or not merge_base.stdout.strip():
            continue
        base = merge_base.stdout.strip()
        count = git_output(["rev-list", "--count", f"{base}..HEAD"])
        if count.returncode != 0:
            continue
        since = int(count.stdout.strip() or "0")
        if best_count is None or since < best_count:
            best, best_count = base, since
    return best


def default_changed_base() -> str:
    """The last commit on this branch, or HEAD when there is none.

    A staged-file hook lints each commit before it lands, so linting the
    whole branch on every local edit checks work that was already checked
    and makes a long-lived branch slower the longer it grows. The last
    commit plus the working tree is the local answer; `--changed=main`
    asks for the whole branch when that is what is wanted.

    A branch with no commits of its own must not use HEAD^: that would
    diff against the integration branch's own previous commit and
    report work nobody on this worktree did.
    """
    base = branch_changed_base()
    if base == "HEAD":
        return "HEAD"
    count = git_output(["rev-list", "--count", f"{base}..HEAD"])
    if count.returncode != 0 or int(count.stdout.strip() or "0") == 0:
        return "HEAD"
    parent = git_output(["rev-parse", "--verify", "--quiet", "HEAD^"])
    return "HEAD^" if parent.returncode == 0 else "HEAD"


def git_changed_files(rev: str) -> list[str] | None:
    """Working-tree-relative paths this branch changed, deletions aside."""
    base = rev or default_changed_base()
    tracked = git_output(["diff", "--name-only", "--diff-filter=ACMR", base, "--"])
    if tracked.returncode != 0:
        print(
            f"git diff against '{base}' failed: {tracked.stderr.strip()}",
            file=sys.stderr,
        )
        return None
    untracked = git_output(["ls-files", "--others", "--exclude-standard"])
    if untracked.returncode != 0:
        print(untracked.stderr.strip(), file=sys.stderr)
        return None
    paths = (tracked.stdout + untracked.stdout).splitlines()
    return git_paths("\n".join(paths))


def target_files(target_dirs: list[Path]):
    files: list[str] = []
    comp_files: list[str] = []
    header_files: list[str] = []
    for d in target_dirs:
        assert d.is_dir()
        for f in d.rglob("*"):
            relative_path = str(f.relative_to(project_root_dir))
            # A directory the normal build never sees -- the fuzz
            # targets, which exist only under is_fuzz -- has no entry
            # in the compilation database, so its files cannot be
            # linted against the flags that build them. The gn check
            # already skips the same list.
            if relative_path.split(os.sep)[1] in excluded_source_dirs:
                continue
            if f.is_file():
                if f.suffix in source_extensions:
                    files.append(relative_path)
                if f.suffix in compile_unit_extensions:
                    comp_files.append(relative_path)
                if f.suffix in header_extensions:
                    header_files.append(relative_path)
    return files, comp_files, header_files


def check_ascii_only(files: list[str]) -> bool:
    """Ensure all target source files contain strictly ASCII characters."""
    passed = True
    for rel_path in files:
        filepath = project_root_dir / rel_path
        try:
            with open(filepath, encoding="ascii") as f:
                f.read()
        except UnicodeDecodeError:
            passed = False
            with open(filepath, encoding="utf-8", errors="replace") as f:
                for line_num, line in enumerate(f, start=1):
                    for col_num, char in enumerate(line, start=1):
                        if ord(char) > 127:
                            print(
                                f"Non-ASCII character error: "
                                f"{rel_path}:{line_num}:{col_num}: "
                                f"found '{char}' (U+{ord(char):04X}) in: {line.strip()}"
                            )
    return passed


# Headers whose translation unit is generated: the generator already
# occupies the sibling name, so no source .cc can exist. They stay
# outside the header check until the generator is renamed. A stale
# entry fails the run instead of silently passing.
GENERATED_HEADER_EXCLUSIONS = [
    "src/pipeline/embedded_std.h",
    "src/cli/version.h",
]


def exclusion_errors(build_path: Path) -> list[str]:
    siblings = set()
    compdb = build_path / "compile_commands.json"
    if compdb.is_file():
        siblings = {
            (build_path / Path(e["file"])).resolve().with_suffix(".h")
            for e in json.loads(compdb.read_text())
        }
    errors = []
    for excluded in GENERATED_HEADER_EXCLUSIONS:
        if not (project_root_dir / excluded).is_file():
            errors.append(f"Excluded header no longer exists: {excluded}")
        elif (project_root_dir / excluded).resolve() in siblings:
            errors.append(f"Excluded header gained a translation unit: {excluded}")
    return errors


def analysable_headers(build_path: Path, header_files: list[str]) -> list[str]:
    """The headers that have a sibling translation unit in the database.

    Without one, clang-tidy synthesises a command that has no include paths,
    so the file does not parse and the check reports nothing rather than
    failing. Same directory as well as same stem: a stem alone matches an
    unrelated module's file, and that module's flags are not this header's.
    """
    compdb = build_path / "compile_commands.json"
    if not compdb.is_file():
        return []
    siblings = {
        (build_path / Path(e["file"])).resolve().with_suffix(".h")
        for e in json.loads(compdb.read_text())
    }
    return [h for h in header_files if (project_root_dir / h).resolve() in siblings]


def create_commands(
    comp_files: list[str],
    header_files: list[str],
    build_path: Path,
    fix: bool,
    fix_errors: bool,
    verbose: bool,
    with_rules: bool,
) -> list[list[str]]:
    commands: list[list[str]] = []

    # clang-tidy
    base_clang_tidy_cmd = ["clang-tidy", "-p", str(build_path)]
    if not verbose:
        base_clang_tidy_cmd.append("--quiet")

    if fix_errors:
        base_clang_tidy_cmd.append("--fix-errors")
    elif fix:
        base_clang_tidy_cmd.append("--fix")

    for f in comp_files + header_files:
        commands.append(base_clang_tidy_cmd + [f])

    # The rules' own tests: the scan over the tree is part of the format
    # dry run, but whether the rules still pass their cases is its own
    # question, and one answer is enough for a sharded run.
    if with_rules:
        commands.append(["uv", "run", "ast-grep", "test"])

    return commands


def llvm_is_preinstalled(build_dir: Path) -> bool:
    """Whether GN configured an existing LLVM prefix instead of setup_llvm.

    A non-empty `llvm_install_dir` removes the setup target from the ninja
    graph, so running it is an error rather than a saved step. The GN
    arguments the build just wrote are the authority on which case this
    build directory is in.
    """
    arguments = build_dir / "args.gn"
    if not arguments.is_file():
        return False
    for line in arguments.read_text().splitlines():
        line = line.strip()
        if not line.startswith("llvm_install_dir") or "=" not in line:
            continue
        value = line.split("=", 1)[1].strip().strip("\"'")
        return bool(value)
    return False


def parse_shard(spec: str) -> tuple[int, int]:
    """The k of n share this run lints, from a "k/n" spelling."""
    try:
        k_str, n_str = spec.split("/")
        k, n = int(k_str), int(n_str)
    except ValueError:
        raise SystemExit(f"lint: --shard wants k/n, got {spec!r}") from None
    if not 1 <= k <= n:
        raise SystemExit(f"lint: --shard wants 1 <= k <= n, got {spec!r}")
    return k, n


def lint_files(
    build_subdir: str,
    fix: bool,
    fix_errors: bool,
    verbose: bool,
    changed: str | None = None,
    staged: bool = False,
    shard: tuple[int, int] | None = None,
    skip_whole_tree: bool = False,
):
    changed_set: set[str] | None = None
    selection = "staged" if staged else "changed"
    if staged:
        paths = git_staged_files()
        if paths is None:
            return -1
        changed_set = set(paths)
        if not any(Path(p).suffix in source_extensions for p in changed_set):
            print(f"lint: no {selection} C++ source files")
            return 0
    elif changed is not None:
        base = changed or default_changed_base()
        paths = git_changed_files(changed)
        if paths is None:
            return -1
        changed_set = set(paths)
        sources = [p for p in paths if Path(p).suffix in source_extensions]
        # Name the base and the size of the answer before the build starts:
        # a lint that takes minutes should say why, and a reader can see
        # at once which revision to name for a faster or wider check.
        print(f"lint: changed since {base} ({len(sources)} source files)")
        # A change to a manifest or a document has nothing this check
        # reads; running gn gen and a whole-tree format for it is the
        # cost the flag exists to avoid.
        if not sources:
            print(f"lint: no {selection} C++ source files")
            return 0

    ret = build(
        target="all",
        mode="debug",
        is_clang="true",
        use_lld="true",
        build_subdir=build_subdir,
        target_os="",
        target_cpu="",
        gen_only=True,
        no_gen=False,
        gn_args_extra="",
    )
    if ret != 0:
        return -1
    timing.mark("gn gen")

    failed = False
    build_dir = out_dir / build_subdir
    if not llvm_is_preinstalled(build_dir):
        ret = subprocess.run(["ninja", "-C", build_dir, "setup_llvm"]).returncode
        if ret != 0:
            return -2
    timing.mark("setup_llvm")

    target_dirs = []
    for d in project_source_dirs:
        if not d.is_dir():
            print(f"Directory not found: {d}")
            continue

        target_dirs.append(d)

    # The checks that read the whole tree -- the format dry run, the
    # license headers, gn check, the ASCII check, the rules' own cases --
    # answer once, so a sharded run asks them with the first shard and
    # the rest carry only the clang-tidy share.
    # A pre-commit run already asks format.py for the tree, and gn check
    # reads files outside the staged set. Keep --staged to the files that
    # are about to be committed. --no-whole-tree makes the same trade for
    # a local --changed run: the hook and CI still ask every question.
    whole_tree = not staged and not skip_whole_tree and (shard is None or shard[0] == 1)
    if whole_tree and format.format_files(dry_run=True) != 0:
        failed = True
    if whole_tree and not header_license.apply_to_files(dry_run=True):
        failed = True

    compdb = build_dir / "compile_commands.json"
    if not os.path.isfile(compdb):
        print(f"Compilation database not found at: {compdb}")

    if whole_tree:
        for src_dir in project_source_dirs:
            ret = gn_check.check_sources(build_dir, src_dir, excluded_source_dirs)
            if ret != 0:
                failed = True

    timing.mark("whole tree")
    files, comp_files, header_files = target_files(target_dirs)
    if changed_set is not None:
        files = [f for f in files if f in changed_set]
        comp_files = [f for f in comp_files if f in changed_set]
        header_files = [h for h in header_files if h in changed_set]
        # A changed source outside the linted directories leaves nothing
        # to check; that is a pass for this flag, not an empty run.
        if not files and not comp_files and not header_files:
            print(f"lint: no {selection} C++ source files")
            return 0

    if shard is not None:
        k, n = shard
        share = len(comp_files) + len(header_files)
        comp_files = [f for i, f in enumerate(comp_files) if i % n == k - 1]
        header_files = [h for i, h in enumerate(header_files) if i % n == k - 1]
        # A share can be empty only because the tree is smaller than the
        # shard count; the files exist and another shard lints them, so
        # an empty one is a pass rather than a run that lints nothing.
        if share > 0 and not comp_files and not header_files:
            print("lint: this shard has no C++ files")
            return 0
    timing.mark("collect files")
    enumerated = len(files) + len(comp_files) + len(header_files)
    # The tidy is the run's long stretch; its size is worth naming before
    # the silence starts.
    print(
        f"lint: {len(comp_files) + len(header_files)} file(s) to tidy, "
        f"{enumerated} in the check's scope"
    )

    if whole_tree:
        # Every source and header file under project_source_dirs stays
        # pure ASCII, so a byte a terminal cannot name never lands in a
        # diagnostic it would garble.
        all_source_files = sorted(set(files + comp_files + header_files))
        if not check_ascii_only(all_source_files):
            failed = True

        for error in exclusion_errors(build_dir):
            print(error)
            failed = True
    header_files = [
        h
        for h in analysable_headers(build_dir, header_files)
        if h not in GENERATED_HEADER_EXCLUSIONS
    ]

    commands = create_commands(
        comp_files, header_files, build_dir, fix, fix_errors, verbose, whole_tree
    )
    if not run_commands_in_parallel(commands, verbose=verbose):
        failed = True
    timing.mark("clang-tidy")

    if fix or fix_errors:
        format.format_files(dry_run=False)
        timing.mark("fix format")

    # A lint that lints nothing is not a pass: a source directory that no
    # longer exists leaves every check silently unapplied, which is exactly
    # what a tree reorganization looks like from here.
    if enumerated == 0:
        print("None of the files were linted")
        failed = True

    if failed:
        print("lint failed")
        return -1
    else:
        print("lint passed")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Run lint checks on source files.")
    parser.add_argument(
        "--build-subdir",
        default="lint_compdb",
        help="Subdirectory inside out/ (default: lint_compdb)",
    )
    parser.add_argument(
        "--fix", action="store_true", help="Automatically fix standard lint issues"
    )
    parser.add_argument(
        "--fix-errors", action="store_true", help="Automatically fix lint errors"
    )
    parser.add_argument(
        "-v", "--verbose", action="store_true", help="Enable verbose output"
    )
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument(
        "--changed",
        nargs="?",
        const="",
        default=None,
        metavar="REV",
        help="Lint only files changed since REV. With no REV: the last "
        "commit on this branch plus the working tree, or the working tree "
        "alone when the branch has no commits of its own; each commit is "
        "already linted by the staged hook. Use '--changed=main' for the "
        "whole branch, or '--changed=HEAD' for uncommitted edits only. "
        "CI runs the full tree",
    )
    selection.add_argument(
        "--staged",
        action="store_true",
        help="Lint only files staged for the next commit, as they sit in "
        "the working tree. For the pre-commit hook",
    )
    parser.add_argument(
        "--no-whole-tree",
        action="store_true",
        help="With --changed, skip the checks that read the whole tree "
        "(format, headers, gn check, ASCII, ast-grep's own cases). The "
        "staged hook and CI still ask them",
    )
    parser.add_argument(
        "--shard",
        default=None,
        metavar="K/N",
        help="Lint only the k-th of n shares of the tree, so parallel jobs "
        "split it; the whole-tree checks ride with 1/N",
    )

    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)
    if args.no_whole_tree and args.changed is None:
        parser.error("--no-whole-tree needs --changed")

    fix = args.fix or args.fix_errors
    fix_errors = args.fix_errors

    if args.verbose:
        if fix_errors:
            print(f"{os.path.basename(__file__)}: fix errors enabled")
        elif fix:
            print(f"{os.path.basename(__file__)}: fix enabled")

    return lint_files(
        args.build_subdir,
        fix,
        fix_errors,
        args.verbose,
        changed=args.changed,
        staged=args.staged,
        shard=parse_shard(args.shard) if args.shard is not None else None,
        skip_whole_tree=args.no_whole_tree,
    )


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\nInterrupted by user. Exiting immediately...", file=sys.stderr)
        os._exit(130)
