// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"

namespace codegen {

// The architecture a target triple names. Availability is keyed by this;
// the operating system stays a capability question because one emitter can
// be compiled on every host while only writing for one OS's object format.
// X86_64 is the arch's own name (the triple and EM_X86_64 both say it), so
// the proper nouns keep their spelling rather than taking a styled one.
enum class TargetArch : u8 {
  Unknown,
  // NOLINTNEXTLINE(readability-identifier-naming)
  X86_64,
  // NOLINTNEXTLINE(readability-identifier-naming)
  X86_32,
  Riscv64,
  Wasm32,
  Aarch64,
  Arm,
};

[[nodiscard]] TargetArch target_arch(const Target& target);

// The backend a command uses when it names none: a wasm target prefers
// the direct emitter, everything else LLVM, and None when the build
// carries no backend for that target.
[[nodiscard]] Backend default_backend(const Target& target);

// The same for the host machine.
[[nodiscard]] Backend default_backend();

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

// The backend a request uses when it names none. The preferred answer
// stands when it is usable, otherwise the first usable candidate in
// fallback order; when none is usable it still names the preference so a
// refusal describes a concrete backend.
[[nodiscard]] Backend select_backend(const Target& target,
                                     OutputKind kind,
                                     bool optimize);

// Whether selection had to step past the target's preferred backend to
// answer the request: the configuration a refusal reports chose a
// fallback rather than the default.
[[nodiscard]] bool selection_fell_back(const Target& target,
                                       OutputKind kind,
                                       bool optimize);

// Why a named backend could not answer: it is absent from this binary,
// it cannot write this target and output kind, or the name is unknown.
enum class UnsupportedReason : u8 { NotBuilt, Incapable, UnknownName };

// The advice a refusal shows. Candidates are the backends this binary
// can use for the request; the OS mismatch flag says the architecture is
// compiled in but its object format does not fit the target's OS, which
// is a different answer from having no emitter for that architecture.
struct CapabilityAdvice {
  std::vector<Backend> candidates;
  bool os_mismatch = false;
};

[[nodiscard]] CapabilityAdvice suggestions(UnsupportedReason reason,
                                           const Target& target,
                                           OutputKind kind,
                                           bool optimize = false);

}  // namespace codegen
