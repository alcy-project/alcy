#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Smoke test for `alcy lsp`.

The language server is a process an editor talks to over a pipe, so the
only honest check runs the built binary through a session: the framing,
the initialize handshake, the diagnostics a didOpen publishes, the edit
a formatting request returns, the outline a documentSymbol request
returns, the folds a foldingRange request returns, the definition and
references a navigation request returns, the completion items and the
signature help a call answers with, and the memory layout an hover
carries. The script drives one session, parses the framed responses,
and asserts what each request answered.

The session opens an unformatted but valid struct, a broken buffer, a
multi-line buffer with a comment run, and a buffer with a call, so one
run covers the empty-diagnostics case, the reported case, the
formatter's edit, the outline, both kinds of fold, navigation,
completion and signature help, and the struct layout both the
alcy/layout request and hover return.
"""

import argparse
import json
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from utils import fresh, log, timing
from utils.env import run_environment
from utils.paths import project_root_dir

BUILD_SUBDIR = "build"
VERBOSE = False

MAIN_URI = "file:///main.al"
BROKEN_URI = "file:///broken.al"
FOLD_URI = "file:///fold.al"
NAV_URI = "file:///nav.al"
TYPE_URI = "file:///type.al"
SPEC_URI = "file:///spec.al"
MANIFEST_URI = "file:///alcy.toml"

# A manifest the compiler's own parsers reject: the didOpen must publish
# what alcy check would print for the same bytes, and the completion and
# hover must answer from the manifest's key surface, not the source's.
MANIFEST_DIRTY = '[package]\nname = "hello"\nlicens = ""\n'

# Lint-clean but not canonical: the diagnostics answer is empty while
# the formatter still has a rewrite to return, so one buffer drives both
# assertions.
UNFORMATTED = "struct  Point{x:i32}"
BROKEN = "fn main( -> i32 {\n}\n"
# A comment run and two brace pairs on different lines, so one
# foldingRange answer exercises both kinds of fold. The loop is the
# document whose while-true finding carries the smoke's refactor.
FOLD = (
    "// one\n// two\nfn main() -> i32 {\n  while true {\n    ret 0\n  }\n  ret 1\n}\n"
)
# A named function called once, so definition and references both point
# at the declaration and the call.
NAV = "fn id(x: i32) -> i32 {\n  ret x\n}\nfn main() -> i32 {\n  ret id(1)\n}\n"
# A value of struct type, so a type definition request has a value whose
# checked type names a declaration.
TYPE = (
    "struct Point {\n  x: i32,\n}\n\n"
    "enum Shape {\n  Dot,\n  Line(i32),\n}\n\n"
    "fn take(p: Point) -> i32 {\n  ret p.x\n}\n"
)
# A spec and its one implementation, so an implementation request can
# find the method that supplies the spec's body.
SPEC = (
    "struct Tag {\n  n: i32,\n}\n"
    "spec Shown {\n  fn show(self: &Self) -> i32;\n}\n"
    "impl Shown for Tag {\n  fn show(self: &Self) -> i32 {\n    ret self.n\n  }\n}\n"
    "fn call_it(t: &Tag) -> i32 {\n  ret t.show()\n}\n"
)


def frame(message: dict) -> bytes:
    payload = json.dumps(message, separators=(",", ":")).encode("utf-8")
    header = f"Content-Length: {len(payload)}\r\n\r\n".encode("ascii")
    return header + payload


def unframe(data: bytes) -> list[dict]:
    messages = []
    while data:
        split = data.find(b"\r\n\r\n")
        if split < 0:
            break
        length = 0
        for line in data[:split].decode("ascii").split("\r\n"):
            name, _, value = line.partition(":")
            if name.strip().lower() == "content-length":
                length = int(value.strip())
        start = split + 4
        messages.append(json.loads(data[start : start + length].decode("utf-8")))
        data = data[start + length :]
    return messages


def main() -> int:
    parser = argparse.ArgumentParser(description="Run the alcy lsp smoke test.")
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    fresh.add_no_build(parser)
    log.add_verbose(parser)
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)
    global BUILD_SUBDIR, VERBOSE
    BUILD_SUBDIR = args.build_subdir
    VERBOSE = args.verbose

    if not args.no_build:
        fresh.ensure_fresh(args.build_subdir, "alcy")
    alcy = fresh.binary_path(args.build_subdir, "alcy")

    session = [
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "processId": None,
                "rootUri": None,
                "capabilities": {"general": {"positionEncoding": ["utf-8"]}},
            },
        },
        {"jsonrpc": "2.0", "method": "initialized", "params": {}},
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": MAIN_URI,
                    "languageId": "alcy",
                    "version": 1,
                    "text": UNFORMATTED,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": BROKEN_URI,
                    "languageId": "alcy",
                    "version": 1,
                    "text": BROKEN,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": FOLD_URI,
                    "languageId": "alcy",
                    "version": 1,
                    "text": FOLD,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": NAV_URI,
                    "languageId": "alcy",
                    "version": 1,
                    "text": NAV,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": TYPE_URI,
                    "languageId": "alcy",
                    "version": 1,
                    "text": TYPE,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": SPEC_URI,
                    "languageId": "alcy",
                    "version": 1,
                    "text": SPEC,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 2,
            "method": "textDocument/formatting",
            "params": {
                "textDocument": {"uri": MAIN_URI},
                "options": {"tabSize": 2, "insertSpaces": True},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 3,
            "method": "alcy/layout",
            "params": {
                "textDocument": {"uri": MAIN_URI},
                "position": {"line": 0, "character": 9},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 4,
            "method": "textDocument/hover",
            "params": {
                "textDocument": {"uri": MAIN_URI},
                "position": {"line": 0, "character": 9},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 5,
            "method": "textDocument/documentSymbol",
            "params": {"textDocument": {"uri": MAIN_URI}},
        },
        {
            "jsonrpc": "2.0",
            "id": 6,
            "method": "textDocument/foldingRange",
            "params": {"textDocument": {"uri": FOLD_URI}},
        },
        {
            "jsonrpc": "2.0",
            "id": 7,
            "method": "textDocument/definition",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 8,
            "method": "textDocument/references",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 0, "character": 4},
                "context": {"includeDeclaration": False},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 9,
            "method": "textDocument/signatureHelp",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 9},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 10,
            "method": "textDocument/completion",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 11,
            "method": "textDocument/inlayHint",
            "params": {"textDocument": {"uri": MAIN_URI}},
        },
        {
            "jsonrpc": "2.0",
            "id": 12,
            "method": "textDocument/codeAction",
            "params": {
                "textDocument": {"uri": FOLD_URI},
                "range": {
                    "start": {"line": 3, "character": 2},
                    "end": {"line": 3, "character": 14},
                },
                "context": {"diagnostics": []},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 13,
            "method": "textDocument/semanticTokens/full",
            "params": {"textDocument": {"uri": MAIN_URI}},
        },
        {
            "jsonrpc": "2.0",
            "id": 14,
            "method": "textDocument/documentHighlight",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 15,
            "method": "textDocument/diagnostic",
            "params": {"textDocument": {"uri": BROKEN_URI}},
        },
        {
            "jsonrpc": "2.0",
            "id": 16,
            "method": "textDocument/selectionRange",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "positions": [{"line": 4, "character": 7}],
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 17,
            "method": "textDocument/prepareRename",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 18,
            "method": "textDocument/rename",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
                "newName": "ident",
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 19,
            "method": "textDocument/typeDefinition",
            "params": {
                "textDocument": {"uri": TYPE_URI},
                "position": {"line": 9, "character": 11},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 20,
            "method": "textDocument/implementation",
            "params": {
                "textDocument": {"uri": SPEC_URI},
                "position": {"line": 4, "character": 6},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 21,
            "method": "workspace/symbol",
            "params": {"query": "Point"},
        },
        {
            "jsonrpc": "2.0",
            "id": 22,
            "method": "textDocument/prepareCallHierarchy",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 23,
            "method": "callHierarchy/incomingCalls",
            "params": {
                "item": {
                    "name": "id",
                    "kind": 12,
                    "uri": NAV_URI,
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 2, "character": 1},
                    },
                    "selectionRange": {
                        "start": {"line": 0, "character": 3},
                        "end": {"line": 0, "character": 5},
                    },
                    "data": {
                        "nameOffset": 3,
                        "nameLength": 2,
                        "rangeOffset": 0,
                        "rangeLength": 32,
                    },
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 24,
            "method": "textDocument/codeLens",
            "params": {"textDocument": {"uri": NAV_URI}},
        },
        {
            "jsonrpc": "2.0",
            "id": 25,
            "method": "textDocument/inlayHint",
            "params": {"textDocument": {"uri": NAV_URI}},
        },
        {"jsonrpc": "2.0", "id": 26, "method": "workspace/diagnostic", "params": {}},
        {
            "jsonrpc": "2.0",
            "id": 27,
            "method": "textDocument/semanticTokens/range",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "range": {
                    "start": {"line": 4, "character": 0},
                    "end": {"line": 4, "character": 12},
                },
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 28,
            "method": "textDocument/prepareTypeHierarchy",
            "params": {
                "textDocument": {"uri": SPEC_URI},
                "position": {"line": 0, "character": 8},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 29,
            "method": "typeHierarchy/supertypes",
            "params": {
                "item": {
                    "name": "Tag",
                    "kind": 23,
                    "uri": SPEC_URI,
                    "range": {
                        "start": {"line": 0, "character": 0},
                        "end": {"line": 2, "character": 1},
                    },
                    "selectionRange": {
                        "start": {"line": 0, "character": 7},
                        "end": {"line": 0, "character": 10},
                    },
                    "data": {"nameOffset": 7, "nameLength": 3},
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 31,
            "method": "textDocument/semanticTokens/full/delta",
            "params": {
                "textDocument": {"uri": MAIN_URI},
                "previousResultId": "0",
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 33,
            "method": "textDocument/linkedEditingRange",
            "params": {
                "textDocument": {"uri": NAV_URI},
                "position": {"line": 4, "character": 7},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 35,
            "method": "textDocument/diagnostic",
            "params": {
                "textDocument": {"uri": BROKEN_URI},
                "previousResultId": "0",
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 37,
            "method": "textDocument/rangeFormatting",
            "params": {
                "textDocument": {"uri": MAIN_URI},
                "range": {
                    "start": {"line": 0, "character": 0},
                    "end": {"line": 0, "character": 8},
                },
                "options": {"tabSize": 2, "insertSpaces": True},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 39,
            "method": "alcy/layout",
            "params": {
                "textDocument": {"uri": TYPE_URI},
                "position": {"line": 4, "character": 6},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 38,
            "method": "workspace/willRenameFiles",
            "params": {"files": []},
        },
        {
            "jsonrpc": "2.0",
            "method": "workspace/didRenameFiles",
            "params": {"files": []},
        },
        {
            "jsonrpc": "2.0",
            "method": "textDocument/didOpen",
            "params": {
                "textDocument": {
                    "uri": MANIFEST_URI,
                    "languageId": "toml",
                    "version": 1,
                    "text": MANIFEST_DIRTY,
                }
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 41,
            "method": "textDocument/completion",
            "params": {
                "textDocument": {"uri": MANIFEST_URI},
                "position": {"line": 2, "character": 0},
            },
        },
        {
            "jsonrpc": "2.0",
            "id": 43,
            "method": "textDocument/hover",
            "params": {
                "textDocument": {"uri": MANIFEST_URI},
                "position": {"line": 1, "character": 3},
            },
        },
        {"jsonrpc": "2.0", "id": 36, "method": "shutdown", "params": None},
        {"jsonrpc": "2.0", "method": "exit"},
    ]

    proc = subprocess.run(
        [str(alcy), "lsp"],
        input=b"".join(frame(message) for message in session),
        capture_output=True,
        env=run_environment(),
        timeout=300,
    )
    if proc.returncode != 0:
        print(f"alcy lsp exited {proc.returncode}")
        print(proc.stderr.decode("utf-8", "replace"))
        return 1

    responses = unframe(proc.stdout)
    by_id = {message["id"]: message for message in responses if "id" in message}
    published = [
        message["params"]
        for message in responses
        if message.get("method") == "textDocument/publishDiagnostics"
    ]

    def fail(reason: str) -> int:
        print(f"lsp smoke: {reason}")
        print(json.dumps(responses, indent=2))
        return 1

    initialize = by_id.get(1, {}).get("result", {})
    capabilities = initialize.get("capabilities", {})
    if capabilities.get("documentFormattingProvider") is not True:
        return fail("initialize did not advertise documentFormattingProvider")
    if capabilities.get("positionEncoding") != "utf-8":
        return fail("initialize did not negotiate the client's position encoding")
    if capabilities.get("documentRangeFormattingProvider") is not True:
        return fail("initialize did not advertise rangeFormattingProvider")
    if capabilities.get("documentSymbolProvider") is not True:
        return fail("initialize did not advertise documentSymbolProvider")
    if capabilities.get("foldingRangeProvider") is not True:
        return fail("initialize did not advertise foldingRangeProvider")
    if capabilities.get("definitionProvider") is not True:
        return fail("initialize did not advertise definitionProvider")
    if capabilities.get("referencesProvider") is not True:
        return fail("initialize did not advertise referencesProvider")
    if not isinstance(capabilities.get("completionProvider"), dict):
        return fail("initialize did not advertise completionProvider")
    if not isinstance(capabilities.get("signatureHelpProvider"), dict):
        return fail("initialize did not advertise signatureHelpProvider")
    if capabilities.get("inlayHintProvider") is not True:
        return fail("initialize did not advertise inlayHintProvider")
    actions = capabilities.get("codeActionProvider")
    if actions is not True and not isinstance(actions, dict):
        return fail("initialize did not advertise codeActionProvider")
    if isinstance(actions, dict) and not set(
        actions.get("codeActionKinds", ["quickfix"])
    ).issuperset({"quickfix", "refactor", "source"}):
        return fail("codeActionProvider did not list the action kinds")
    if not isinstance(capabilities.get("semanticTokensProvider"), dict):
        return fail("initialize did not advertise semanticTokensProvider")
    if capabilities.get("semanticTokensProvider", {}).get("range") is not True:
        return fail("initialize did not advertise semantic token ranges")
    if (
        capabilities.get("semanticTokensProvider", {}).get("full", {}).get("delta")
        is not True
    ):
        return fail("initialize did not advertise semantic token deltas")
    if capabilities.get("documentHighlightProvider") is not True:
        return fail("initialize did not advertise documentHighlightProvider")
    if capabilities.get("linkedEditingRangeProvider") is not True:
        return fail("initialize did not advertise linkedEditingRangeProvider")
    if capabilities.get("selectionRangeProvider") is not True:
        return fail("initialize did not advertise selectionRangeProvider")
    if capabilities.get("typeDefinitionProvider") is not True:
        return fail("initialize did not advertise typeDefinitionProvider")
    if capabilities.get("implementationProvider") is not True:
        return fail("initialize did not advertise implementationProvider")
    if capabilities.get("workspaceSymbolProvider") is not True:
        return fail("initialize did not advertise workspaceSymbolProvider")
    if capabilities.get("callHierarchyProvider") is not True:
        return fail("initialize did not advertise callHierarchyProvider")
    if not isinstance(capabilities.get("codeLensProvider"), dict):
        return fail("initialize did not advertise codeLensProvider")
    if capabilities.get("typeHierarchyProvider") is not True:
        return fail("initialize did not advertise typeHierarchyProvider")
    rename = capabilities.get("renameProvider")
    if not isinstance(rename, dict) or rename.get("prepareProvider") is not True:
        return fail("initialize did not advertise renameProvider")
    if not isinstance(capabilities.get("diagnosticProvider"), dict):
        return fail("initialize did not advertise diagnosticProvider")
    if (
        capabilities.get("diagnosticProvider", {}).get("workspaceDiagnostics")
        is not True
    ):
        return fail("initialize did not advertise workspaceDiagnostics")
    if initialize.get("serverInfo", {}).get("name") != "alcy-lsp":
        return fail("initialize did not report the server name")

    main_diagnostics = next(
        (entry["diagnostics"] for entry in published if entry["uri"] == MAIN_URI),
        None,
    )
    if main_diagnostics != []:
        return fail(f"a valid buffer reported {main_diagnostics!r}")

    broken_diagnostics = next(
        (entry["diagnostics"] for entry in published if entry["uri"] == BROKEN_URI),
        None,
    )
    if not broken_diagnostics:
        return fail("a broken buffer reported no diagnostics")

    manifest_diagnostics = next(
        (entry["diagnostics"] for entry in published if entry["uri"] == MANIFEST_URI),
        None,
    )
    if manifest_diagnostics is None:
        return fail("a manifest document published no diagnostics")
    messages = [finding.get("message", "") for finding in manifest_diagnostics]
    if not any("unknown key" in message for message in messages):
        return fail(f"an unknown manifest key went unreported: {messages!r}")

    manifest_completion = by_id.get(41, {}).get("result", {})
    items = manifest_completion.get("items", [])
    labels = [item.get("label") for item in items]
    if "license" not in labels or "targets" not in labels:
        return fail(f"manifest completion missed the package keys: {labels!r}")
    if "include" in labels:
        return fail(f"manifest completion leaked another table's keys: {labels!r}")

    manifest_hover = by_id.get(43, {}).get("result", {})
    hover_value = (
        manifest_hover.get("contents", {}).get("value", "")
        if isinstance(manifest_hover, dict)
        else ""
    )
    if "identity" not in hover_value:
        return fail(f"manifest hover did not document the key: {manifest_hover!r}")

    edits = by_id.get(2, {}).get("result")
    if not edits:
        return fail("formatting returned no edit for an unformatted buffer")
    if edits[0]["newText"] == UNFORMATTED:
        return fail("the formatting edit did not change the buffer")

    layout = by_id.get(3, {}).get("result")
    if not isinstance(layout, dict) or layout.get("kind") != "struct":
        return fail(f"alcy/layout did not name a struct: {layout!r}")
    shape = layout.get("layout", {})
    if shape.get("name") != "Point":
        return fail(f"alcy/layout did not name the struct: {layout!r}")
    if shape.get("size") != 4 or shape.get("align") != 4:
        return fail(f"alcy/layout gave the wrong shape: {layout!r}")
    if shape.get("fields") != [
        {"name": "x", "type": "i32", "offset": 0, "size": 4, "align": 4}
    ]:
        return fail(f"alcy/layout gave the wrong fields: {layout!r}")

    enum_layout = by_id.get(39, {}).get("result")
    if not isinstance(enum_layout, dict) or enum_layout.get("kind") != "enum":
        return fail(f"alcy/layout did not name an enum: {enum_layout!r}")
    enum_shape = enum_layout.get("layout", {})
    if enum_shape.get("name") != "Shape" or enum_shape.get("size") != 8:
        return fail(f"alcy/layout gave the wrong enum shape: {enum_layout!r}")
    if enum_shape.get("discriminant_size") != 4:
        return fail(f"alcy/layout gave the wrong discriminant: {enum_layout!r}")
    variants = enum_shape.get("variants", [])
    if [variant["name"] for variant in variants] != ["Dot", "Line"]:
        return fail(f"alcy/layout gave the wrong variants: {enum_layout!r}")

    hover = by_id.get(4, {}).get("result")
    contents = hover.get("contents", {}) if isinstance(hover, dict) else {}
    if contents.get("kind") != "markdown" or "size **4**" not in contents.get(
        "value", ""
    ):
        return fail(f"hover did not carry the layout: {hover!r}")

    symbols = by_id.get(5, {}).get("result")
    point_symbol = None
    if isinstance(symbols, list):
        point_symbol = next((s for s in symbols if s.get("name") == "Point"), None)
    if point_symbol is None or point_symbol.get("kind") != 23:
        return fail(f"documentSymbol missed the struct: {symbols!r}")
    if not any(
        child.get("name") == "x" for child in (point_symbol.get("children") or [])
    ):
        return fail(f"documentSymbol missed the field: {point_symbol!r}")

    folds = by_id.get(6, {}).get("result")

    def has_fold(start: int, end: int) -> bool:
        return any(
            fold.get("startLine") == start and fold.get("endLine") == end
            for fold in (folds or [])
        )

    if not has_fold(2, 7):
        return fail(f"foldingRange missed the function body: {folds!r}")
    comment_fold = next(
        (
            fold
            for fold in (folds or [])
            if fold.get("startLine") == 0 and fold.get("endLine") == 1
        ),
        None,
    )
    if comment_fold is None or comment_fold.get("kind") != "comment":
        return fail(f"foldingRange missed the comment run: {folds!r}")

    definition = by_id.get(7, {}).get("result")
    if not isinstance(definition, dict):
        return fail(f"definition answered nothing: {definition!r}")
    if definition.get("range", {}).get("start") != {"line": 0, "character": 3}:
        return fail(f"definition pointed elsewhere: {definition!r}")

    references = by_id.get(8, {}).get("result")
    if not isinstance(references, list) or len(references) != 1:
        return fail(f"references did not find the call: {references!r}")
    if references[0].get("range", {}).get("start") != {"line": 4, "character": 6}:
        return fail(f"references pointed elsewhere: {references!r}")

    signature = by_id.get(9, {}).get("result")
    if not isinstance(signature, dict):
        return fail(f"signatureHelp answered nothing: {signature!r}")
    signature_label = (signature.get("signatures") or [{}])[0].get("label")
    if signature_label != "fn id(x: i32) -> i32":
        return fail(f"signatureHelp gave the wrong label: {signature_label!r}")

    completion = by_id.get(10, {}).get("result")
    items = completion.get("items") if isinstance(completion, dict) else None
    labels = {item.get("label") for item in (items or [])}
    if "id" not in labels:
        return fail(f"completion missed the function: {completion!r}")

    hints = by_id.get(11, {}).get("result")
    hint_labels = [hint.get("label") for hint in (hints or [])]
    if not any(
        isinstance(label, str) and label.startswith("size ") for label in hint_labels
    ):
        return fail(f"inlayHint missed the layout: {hints!r}")

    actions = by_id.get(12, {}).get("result")
    if not isinstance(actions, list) or not actions:
        return fail(f"codeAction offered nothing: {actions!r}")
    if actions[0].get("kind") != "refactor":
        return fail(f"codeAction was not a refactor: {actions!r}")
    if not isinstance(actions[0].get("edit"), dict):
        return fail(f"codeAction carried no edit: {actions!r}")

    tokens = by_id.get(13, {}).get("result")
    token_data = tokens.get("data") if isinstance(tokens, dict) else None
    if not isinstance(token_data, list) or not token_data:
        return fail(f"semanticTokens returned no data: {tokens!r}")
    if len(token_data) % 5 != 0:
        return fail(f"semanticTokens data is not five per token: {tokens!r}")

    highlights = by_id.get(14, {}).get("result")
    if not isinstance(highlights, list) or len(highlights) < 2:
        return fail(f"documentHighlight missed the occurrences: {highlights!r}")

    pull = by_id.get(15, {}).get("result")
    if not isinstance(pull, dict) or pull.get("kind") != "full":
        return fail(f"diagnostic was not a full report: {pull!r}")
    if not pull.get("items"):
        return fail(f"diagnostic reported a broken buffer clean: {pull!r}")

    selections = by_id.get(16, {}).get("result")
    if not isinstance(selections, list) or len(selections) != 1:
        return fail(f"selectionRange answered the wrong count: {selections!r}")
    depth = 0
    node = selections[0]
    while isinstance(node, dict) and "range" in node:
        depth += 1
        node = node.get("parent")
    if depth < 3:
        return fail(f"selectionRange did not grow past the word: {selections!r}")

    prepare = by_id.get(17, {}).get("result")
    if not isinstance(prepare, dict) or prepare.get("placeholder") != "id":
        return fail(f"prepareRename did not name id: {prepare!r}")

    renamed = by_id.get(18, {}).get("result")
    rename_edits = (
        renamed.get("changes", {}).get(NAV_URI) if isinstance(renamed, dict) else None
    )
    if not isinstance(rename_edits, list) or len(rename_edits) < 2:
        return fail(f"rename did not edit both occurrences: {renamed!r}")

    typed = by_id.get(19, {}).get("result")
    typed_start = (
        typed.get("range", {}).get("start") if isinstance(typed, dict) else None
    )
    if not isinstance(typed_start, dict) or typed_start.get("line") != 0:
        return fail(f"typeDefinition did not name Point: {typed!r}")

    implementations = by_id.get(20, {}).get("result")
    impl_start = (
        (implementations or [{}])[0].get("range", {}).get("start")
        if isinstance(implementations, list)
        else None
    )
    if not isinstance(impl_start, dict) or impl_start.get("line") != 7:
        return fail(f"implementation missed the impl method: {implementations!r}")

    workspace = by_id.get(21, {}).get("result")
    if not isinstance(workspace, list) or not any(
        isinstance(symbol, dict) and symbol.get("name") == "Point"
        for symbol in workspace
    ):
        return fail(f"workspace/symbol missed Point: {workspace!r}")

    hierarchy = by_id.get(22, {}).get("result")
    if (
        not isinstance(hierarchy, list)
        or not hierarchy
        or hierarchy[0].get("name") != "id"
    ):
        return fail(f"prepareCallHierarchy missed id: {hierarchy!r}")

    incoming = by_id.get(23, {}).get("result")
    if not isinstance(incoming, list) or len(incoming) != 1:
        return fail(f"incomingCalls missed the caller: {incoming!r}")
    if incoming[0].get("from", {}).get("name") != "main":
        return fail(f"incomingCalls named the wrong caller: {incoming!r}")

    lenses = by_id.get(24, {}).get("result")
    if not isinstance(lenses, list) or not any(
        isinstance(lens, dict) and lens.get("command", {}).get("title") == "1 reference"
        for lens in lenses
    ):
        return fail(f"codeLens missed the reference count: {lenses!r}")

    parameter_hints = by_id.get(25, {}).get("result")
    if not any(
        isinstance(hint, dict) and hint.get("label") == "x:"
        for hint in (parameter_hints or [])
    ):
        return fail(f"inlayHint missed the parameter name: {parameter_hints!r}")

    workspace_pull = by_id.get(26, {}).get("result")
    workspace_items = (
        workspace_pull.get("items") if isinstance(workspace_pull, dict) else None
    )
    if not isinstance(workspace_items, list) or not any(
        isinstance(item, dict) and item.get("uri") == BROKEN_URI and item.get("items")
        for item in workspace_items
    ):
        return fail(
            f"workspace/diagnostic missed the broken buffer: {workspace_pull!r}"
        )

    ranged = by_id.get(27, {}).get("result")
    ranged_data = ranged.get("data") if isinstance(ranged, dict) else None
    if not isinstance(ranged_data, list) or not ranged_data:
        return fail(f"semanticTokens/range returned no data: {ranged!r}")

    type_items = by_id.get(28, {}).get("result")
    if (
        not isinstance(type_items, list)
        or not type_items
        or type_items[0].get("name") != "Tag"
    ):
        return fail(f"prepareTypeHierarchy missed Tag: {type_items!r}")

    supers = by_id.get(29, {}).get("result")
    if not isinstance(supers, list) or not any(
        isinstance(entry, dict) and entry.get("name") == "Shown" for entry in supers
    ):
        return fail(f"typeHierarchy missed the spec: {supers!r}")

    delta = by_id.get(31, {}).get("result")
    if (
        not isinstance(delta, dict)
        or "resultId" not in delta
        or not isinstance(delta.get("edits"), list)
    ):
        return fail(f"semanticTokens delta answered nothing: {delta!r}")

    linked = by_id.get(33, {}).get("result")
    linked_ranges = linked.get("ranges") if isinstance(linked, dict) else None
    if not isinstance(linked_ranges, list) or len(linked_ranges) != 2:
        return fail(f"linkedEditingRange missed the occurrences: {linked!r}")

    unchanged = by_id.get(35, {}).get("result")
    if not isinstance(unchanged, dict) or unchanged.get("kind") != "unchanged":
        return fail(f"diagnostic did not skip an unchanged buffer: {unchanged!r}")

    range_edits = by_id.get(37, {}).get("result", [])
    if len(range_edits) != 1:
        return fail(f"rangeFormatting returned {len(range_edits)} edits")
    if range_edits[0]["range"]["start"]["line"] != 0:
        return fail("rangeFormatting edited a line outside the request")

    capabilities = by_id.get(1, {}).get("result", {}).get("capabilities", {})
    file_operations = capabilities.get("workspace", {}).get("fileOperations", {})
    if not file_operations.get("willRename", {}).get("filters"):
        return fail("initialize did not advertise willRename file operations")

    if by_id.get(38, {}).get("result", "missing") is not None:
        return fail("willRenameFiles with no files was not answered with null")

    if by_id.get(36, {}).get("result", "missing") is not None:
        return fail("shutdown did not answer with null")

    if VERBOSE:
        print("lsp: smoke passed")
    return 0


PACKAGE_MANIFEST = """[package]
name = "app"
version = "0.1.0"
license = ""

[modules]
include = ["main", "helper", "extra"]

[[bin]]
path = "main.al"
"""
PACKAGE_MAIN = """use package::helper::Helper;
use package::extra::extra_fn;

pub fn use_it(value: Helper) -> i32 {
  ret value.x
}

fn main() -> i32 {
  ret extra_fn()
}
"""
PACKAGE_EXTRA = """pub fn extra_fn() -> i32 {
  ret 0
}
"""

PACKAGE_HELPER = """pub struct Helper {
  pub x: i32,
}
"""


def package_session(alcy: Path) -> int:
    with tempfile.TemporaryDirectory(prefix="alcy_lsp_smoke_") as scratch:
        root = Path(scratch)
        (root / "alcy.toml").write_text(PACKAGE_MANIFEST)
        (root / "main.al").write_text(PACKAGE_MAIN)
        (root / "helper.al").write_text(PACKAGE_HELPER)
        (root / "extra.al").write_text(PACKAGE_EXTRA)
        main_uri = (root / "main.al").as_uri()
        helper_uri = (root / "helper.al").as_uri()
        extra_uri = (root / "extra.al").as_uri()

        def position_at(text: str, offset: int) -> dict:
            before = text[:offset]
            return {
                "line": before.count("\n"),
                "character": offset - (before.rfind("\n") + 1),
            }

        fn_start = PACKAGE_EXTRA.index("pub fn extra_fn")
        fn_end = fn_start + len(PACKAGE_EXTRA[fn_start:].split("\n")[0])
        name_start = PACKAGE_EXTRA.index("extra_fn")
        call_item = {
            "name": "extra_fn",
            "kind": 12,
            "uri": extra_uri,
            "range": {
                "start": position_at(PACKAGE_EXTRA, fn_start),
                "end": position_at(PACKAGE_EXTRA, fn_end),
            },
            "selectionRange": {
                "start": position_at(PACKAGE_EXTRA, name_start),
                "end": position_at(PACKAGE_EXTRA, name_start + len("extra_fn")),
            },
            "data": {
                "nameOffset": name_start,
                "nameLength": len("extra_fn"),
                "rangeOffset": fn_start,
                "rangeLength": fn_end - fn_start,
            },
        }
        session = [
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {
                    "processId": None,
                    "rootUri": root.as_uri(),
                    "workspaceFolders": None,
                    "capabilities": {"general": {"positionEncoding": ["utf-8"]}},
                },
            },
            {"jsonrpc": "2.0", "method": "initialized", "params": {}},
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": main_uri,
                        "languageId": "alcy",
                        "version": 1,
                        "text": PACKAGE_MAIN,
                    }
                },
            },
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didOpen",
                "params": {
                    "textDocument": {
                        "uri": helper_uri,
                        "languageId": "alcy",
                        "version": 1,
                        "text": PACKAGE_HELPER,
                    }
                },
            },
            {
                "jsonrpc": "2.0",
                "id": 2,
                "method": "textDocument/diagnostic",
                "params": {"textDocument": {"uri": main_uri}},
            },
            {
                "jsonrpc": "2.0",
                "id": 4,
                "method": "callHierarchy/incomingCalls",
                "params": {"item": call_item},
            },
            {
                "jsonrpc": "2.0",
                "method": "textDocument/didChange",
                "params": {
                    "textDocument": {"uri": helper_uri, "version": 2},
                    "contentChanges": [
                        {"text": "pub struct Renamed {\n  pub x: i32,\n}\n"}
                    ],
                },
            },
            {
                "jsonrpc": "2.0",
                "id": 5,
                "method": "textDocument/diagnostic",
                "params": {"textDocument": {"uri": main_uri}},
            },
            {"jsonrpc": "2.0", "id": 6, "method": "shutdown", "params": None},
            {"jsonrpc": "2.0", "method": "exit"},
        ]
        proc = subprocess.run(
            [str(alcy), "lsp"],
            input=b"".join(frame(message) for message in session),
            capture_output=True,
            env=run_environment(),
            timeout=300,
        )
        if proc.returncode != 0:
            print(f"alcy lsp package session exited {proc.returncode}")
            print(proc.stderr.decode("utf-8", "replace"))
            return 1
        responses = unframe(proc.stdout)
        by_id = {message["id"]: message for message in responses if "id" in message}

        def fail(reason: str) -> int:
            print(f"lsp package smoke: {reason}")
            print(json.dumps(responses, indent=2))
            return 1

        diagnostic = by_id.get(2, {}).get("result", {})
        items = diagnostic.get("items", [])
        if any("Unresolved import" in item.get("message", "") for item in items):
            return fail(f"a sibling import was reported unresolved: {items!r}")

        incoming = by_id.get(4, {}).get("result")
        if not incoming:
            return fail(f"incoming calls were empty for an unopened file: {incoming!r}")

        changed = by_id.get(5, {}).get("result", {})
        changed_items = changed.get("items", [])
        if not any(
            "Unresolved import" in item.get("message", "") for item in changed_items
        ):
            return fail(f"a sibling edit did not reach the import: {changed_items!r}")

        republished = [
            entry["params"]["diagnostics"]
            for entry in responses
            if entry.get("method") == "textDocument/publishDiagnostics"
            and entry.get("params", {}).get("uri") == main_uri
        ]
        if not republished or not any(
            any("Unresolved import" in item.get("message", "") for item in items)
            for items in republished
        ):
            return fail("the sibling edit was not published for the importer")

    if VERBOSE:
        print("lsp: package session passed")
    return 0


def recv_response(sock: socket.socket, wanted_id: int) -> dict:
    header = b""
    while b"\r\n\r\n" not in header:
        part = sock.recv(1)
        if not part:
            raise RuntimeError("tcp session closed before a response")
        header += part
    length = int(header.split(b":")[1].strip())
    payload = b""
    while len(payload) < length:
        part = sock.recv(length - len(payload))
        if not part:
            raise RuntimeError("tcp session closed inside a response")
        payload += part
    message = json.loads(payload)
    if message.get("id") != wanted_id:
        return recv_response(sock, wanted_id)
    return message


def tcp_session(alcy: Path) -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    proc = subprocess.Popen(
        [str(alcy), "lsp", "--transport=tcp", f"--port={port}"],
        cwd=project_root_dir,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=run_environment(),
    )
    try:
        sock = None
        for _ in range(50):
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=1)
                break
            except OSError:
                time.sleep(0.1)
        if sock is None:
            print("lsp tcp session: server did not listen")
            print(proc.stderr.read().decode("utf-8", "replace"))
            return 1
        with sock:
            sock.sendall(
                frame(
                    {
                        "jsonrpc": "2.0",
                        "id": 1,
                        "method": "initialize",
                        "params": {"rootUri": None, "capabilities": {}},
                    }
                )
            )
            started = recv_response(sock, 1)
            if "capabilities" not in started.get("result", {}):
                print(f"lsp tcp session: initialize answered {started!r}")
                return 1
            sock.sendall(
                frame(
                    {
                        "jsonrpc": "2.0",
                        "method": "initialized",
                        "params": {},
                    }
                )
            )
            sock.sendall(
                frame(
                    {
                        "jsonrpc": "2.0",
                        "id": 2,
                        "method": "shutdown",
                        "params": {},
                    }
                )
            )
            recv_response(sock, 2)
            sock.sendall(
                frame(
                    {
                        "jsonrpc": "2.0",
                        "method": "exit",
                        "params": {},
                    }
                )
            )
    finally:
        code = proc.wait(timeout=10)
    if code != 0:
        print(f"lsp tcp session exited {code}")
        print(proc.stderr.read().decode("utf-8", "replace"))
        return 1
    if VERBOSE:
        print("lsp: tcp session passed")
    return 0


if __name__ == "__main__":

    def run() -> int:
        codes = [main()]
        timing.mark("smoke")
        alcy = fresh.binary_path(BUILD_SUBDIR, "alcy")
        codes.append(package_session(alcy))
        timing.mark("package")
        codes.append(tcp_session(alcy))
        timing.mark("tcp")
        passed = sum(1 for code in codes if code == 0)
        print(f"lsp: {passed}/{len(codes)} passed")
        return 0 if passed == len(codes) else 1

    sys.exit(run())
