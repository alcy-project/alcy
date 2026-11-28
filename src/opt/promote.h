// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "ir/storage.h"

namespace opt {

// Promotes non-escaping scalar allocas to SSA registers. Loads that read a
// promoted slot take the value reaching that point; joins receive block
// parameters. The rewrite is in place, so instruction indexes - and the
// facts keyed by them - keep their meaning.
void promote_allocas(ir::StorageState& state);

}  // namespace opt
