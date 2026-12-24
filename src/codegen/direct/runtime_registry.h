// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <cstddef>
#include <string_view>

#include "codegen/rodata.h"
#include "debug/dcheck.h"

namespace codegen::direct {

// The mode a runtime body is built for: `freestanding` picks a backend's
// no-C-runtime allocator where it has one, and `backtrace` keeps the
// panic path's stack walk.
struct RuntimeOptions {
  bool freestanding = false;
  bool backtrace = false;
};

// One direct runtime's registry entry: the external name it answers and
// the builder that writes its body.
template <class Body>
struct RuntimeEntry {
  using Builder = Body (*)(RoData&, const RuntimeOptions&);
  std::string_view name;
  Builder build;
};

template <class Body, usize count>
[[nodiscard]] const RuntimeEntry<Body>* find_runtime_entry(
    const RuntimeEntry<Body> (&table)[count],
    const std::string_view name) {
  for (const RuntimeEntry<Body>& entry : table) {
    if (entry.name == name) {
      return &entry;
    }
  }
  return nullptr;
}

// Whether this runtime has a body for the named external function.
template <class Body, usize count>
[[nodiscard]] bool runtime_defines(const RuntimeEntry<Body> (&table)[count],
                                   const std::string_view name) {
  return find_runtime_entry(table, name) != nullptr;
}

// The body for one name in the table. The caller checks `defines`
// first; a name the table refuses is an emitter bug, not an input the
// reader can fix.
template <class Body, usize count>
[[nodiscard]] Body build_runtime_entry(const RuntimeEntry<Body> (&table)[count],
                                       const std::string_view name,
                                       RoData& rodata,
                                       const RuntimeOptions& options) {
  const RuntimeEntry<Body>* entry = find_runtime_entry(table, name);
  DCHECK_MSG(entry != nullptr,
             "the runtime was asked for a name it does not define");
  if (entry == nullptr) {
    return Body{};
  }
  return entry->build(rodata, options);
}

}  // namespace codegen::direct
