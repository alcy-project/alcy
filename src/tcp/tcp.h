// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "fpag/base/numeric.h"

namespace tcp {

// A socket descriptor. Invalid is negative on both platforms: POSIX
// uses -1, and Windows stores SOCKET in the same signed slot.
using Handle = i64;
constexpr Handle INVALID_HANDLE = -1;

// Starts and stops the platform's network library. The guard is
// process-wide because Winsock initialization is process-wide.
class Platform {
 public:
  Platform();
  ~Platform();
  Platform(const Platform&) = delete;
  Platform& operator=(const Platform&) = delete;

  bool ok() const { return ok_; }

 private:
  bool ok_ = true;
};

}  // namespace tcp
