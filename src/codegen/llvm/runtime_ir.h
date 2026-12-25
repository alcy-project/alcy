// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "codegen/llvm/target.h"

namespace llvm {
class Module;
}  // namespace llvm

namespace codegen::llvm {

// Defines the program runtime in `module`: the panic handler,
// `sys::write`, `sys::read`, `alloc`, and `dealloc`, each under its
// runtime symbol,
// along with the internal helper they share. A declaration the program
// already made for one of them is filled in rather than duplicated, and
// a piece the program never declared is not defined at all.
//
// The runtime is defined here rather than compiled from a C source on
// every build, so no system compiler is spawned for it and it joins the
// same optimization pipeline as the program.
//
// Pointer-sized values follow `target.width`, which must be the width the
// program was lowered with, and the libc bindings follow the target's OS:
// a Windows target gets `_write`, `VirtualAlloc` and `VirtualFree`,
// whoever is building it. A freestanding runtime reaches the kernel through raw
// syscalls instead, so its pieces carry no libc call at all.
//
// With `backtrace`, the panic handler also walks the frame chain and names
// the program functions `define_backtrace_table` listed, before it
// aborts. The walk reads the x86-64 and AArch64 frame
// layout; on any other target the panic carries its message and site
// only. The walk is only as good as the frames: every generated
// function keeps a frame pointer, and inlined or tail-called ones have
// no frame to find.
void add_runtime_definitions(::llvm::Module& module,
                             const Target& target,
                             bool freestanding = false,
                             bool backtrace = false);

}  // namespace codegen::llvm
