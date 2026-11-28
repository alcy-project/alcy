// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// Runs a WASI preview1 module the way a command-line host does: stdout and
// stderr stay the process's own, `_start` is called, and its exit status
// becomes this process's status. The wasm e2e runner uses it so a case
// compares a module's output and code, not the host API around them.

import { readFileSync } from "node:fs";
import { WASI } from "node:wasi";

const path = process.argv[2];
const programArgs = process.argv.slice(3);
const wasi = new WASI({
  version: "preview1",
  args: [path, ...programArgs],
  env: {},
  returnOnExit: true,
});

const module = new WebAssembly.Module(readFileSync(path));
// bun's WASI builds the import object from the module and calls the method
// `getImports`; node's needs no argument and calls it `getImportObject`.
const imports =
  typeof wasi.getImportObject === "function"
    ? wasi.getImportObject()
    : wasi.getImports(module);
const instance = await WebAssembly.instantiate(module, imports);
// The status is set, not exited with: process.exit() can cut buffered
// stdout or stderr short, and a program's last line is the one a case
// compares.
process.exitCode = wasi.start(instance) ?? 0;
