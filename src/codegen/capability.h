// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"

namespace codegen {

// The architecture a target triple names. Availability is keyed by this;
// the operating system stays a capability question because one emitter can
// be compiled on every host while only writing for one OS's object format.
enum class TargetArch : u8 { Unknown, X86_64, Riscv64, Wasm32, Aarch64 };

[[nodiscard]] TargetArch target_arch(const Target& target);

// Whether this binary carries an emitter for the backend at all, and
// whether it carries one for this target's architecture.
[[nodiscard]] bool is_available(Backend backend);
[[nodiscard]] bool is_available(Backend backend, const Target& target);

// The rules a backend implements for a target and output kind, independent
// of whether this binary carries the implementation. Every emitter's
// `supports` answers from this one table.
[[nodiscard]] bool supports(Backend backend,
                            OutputKind kind,
                            const Target& target);

// Whether a backend carries its own middle end. The direct emitters rely
// on the pipeline's IR passes instead and answer true here.
[[nodiscard]] bool can_optimize(Backend backend);

// The backends this binary can use for a request, in fallback order.
[[nodiscard]] std::vector<Backend> capable_backends(const Target& target,
                                                    OutputKind kind,
                                                    bool optimize = false);

// The backend a request prefers before fallback: a native Linux debug
// build uses its direct emitter, every other request uses the target's
// default.
[[nodiscard]] Backend preferred_backend(const Target& target, bool optimize);

// The backend a request uses when it names none. The preferred answer
// stands when it is usable, otherwise the first usable candidate in
// fallback order; when none is usable it still names the preference so a
// refusal describes a concrete backend.
[[nodiscard]] Backend select_backend(const Target& target,
                                     OutputKind kind,
                                     bool optimize);

}  // namespace codegen
