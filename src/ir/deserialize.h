// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "base/hash.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/summary.h"
#include "ir/symbol_table.h"
#include "ir/type.h"

namespace ir {

// Why a binary form could not be read. Anything finer would be a
// position in a file no one can open, so the kind is the whole message.
enum class IrLoadError : u8 {
  // The bytes end in the middle of a value.
  Truncated,
  BadMagic,
  // A major version this reader does not know. A newer minor is not an
  // error: unknown sections are skipped.
  UnsupportedVersion,
  // The flags do not describe a form this reader understands.
  BadFlags,
  // The section table names the same kind twice, overlaps, or leaves the
  // file.
  BadSection,
  // A count, index, or range that cannot address the table it names.
  OutOfRange,
  // A record whose payload does not fit its section.
  BadShape,
  // The trailing checksum does not match the bytes before it: the file
  // is not the one that was written.
  BadChecksum,
  // The rebuilt storage failed the verifier.
  Verification,
};

// One read-back package: verified storage, the strings its ids resolve
// in, and the side tables the writers carried. No view points into the
// input bytes, so a caller may drop them.
struct LoadedIr {
  struct AddrNameEntry {
    RegisterIdx reg;
    std::string name;
    bool is_param = false;
    bool is_capture = false;
  };

  // The verified storage has no default constructor, so the reader
  // gathers the side tables first and hands the storage in last.
  explicit LoadedIr(VerifiedStorage storage);
  LoadedIr(LoadedIr&&) = default;
  LoadedIr& operator=(LoadedIr&&) = default;
  LoadedIr(const LoadedIr&) = delete;
  LoadedIr& operator=(const LoadedIr&) = delete;

  VerifiedStorage storage;
  // The table the storage's ids resolve in. Held by pointer because the ids
  // are indices into it and the names it copied must stay where they are.
  std::unique_ptr<ir::SymbolTable> strings;
  std::vector<diag::Span> instr_spans;
  std::vector<std::string> file_names;
  std::vector<base::Digest128> file_hashes;
  std::vector<AddrNameEntry> addr_names;
  struct DebugVarEntry {
    RegisterIdx reg;
    TypeIdx type;
    std::string name;
    diag::Span decl;
    bool is_param = false;
    // The lexical scope the binding lives in, an index into
    // `debug_scopes`; `U32_MAX` names the function scope.
    u32 scope = U32_MAX;
  };
  // One lexical scope a debugger can name, as lowering recorded it.
  struct DebugScopeEntry {
    u32 function = U32_MAX;
    u32 parent = U32_MAX;
    diag::Span span;
    u32 line = 0;
    u32 column = 0;
  };
  // Parallel to the function table; empty when none was recorded.
  std::vector<diag::Span> func_spans;
  std::vector<DebugVarEntry> debug_vars;
  std::vector<DebugScopeEntry> debug_scopes;
  // Parallel to the struct type table; each inner run holds one
  // struct's field names in declaration order.
  std::vector<std::vector<std::string>> struct_field_names;
  usize prelude_functions = 0;
  PointerWidth width = PointerWidth::W64;
  std::string compiler_version;
  // The package's public surface, when the file carries a summary
  //. Names resolve in `strings`.
  std::vector<SummaryEntry> summary;
  // The fields the summary rows point into; held here because the rows
  // borrow them.
  std::vector<SummaryField> summary_fields;
  // The build identity the file recorded; empty when its writer knew
  // none, which is a file from before the section existed.
  base::Digest128 identity;
  // The per-type tables the writer measured, aligned with the storage's
  // type table: whether ending a value of the type runs code, and
  // whether one is never moved. A dependent's merge copies
  // the entries its carried types reached. Empty when the file carried
  // none.
  std::vector<u8> needs_drop;
  std::vector<u8> not_movable;
};

// Rebuilds verified IR from the bytes `serialize` wrote, or says why it
// could not. Only what the verifier accepts is handed out.
[[nodiscard]] base::Result<LoadedIr, IrLoadError> deserialize(
    std::span<const u8> bytes);

}  // namespace ir
