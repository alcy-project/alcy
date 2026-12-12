// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string>
#include <string_view>

#include "fpag/base/result.h"

namespace cli {

// Everything standard input holds, read to its end, or why it could
// not be read.
base::Result<std::string, std::string_view> read_stdin();

}  // namespace cli
