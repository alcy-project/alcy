// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <span>
#include <string_view>

#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "tcp/endpoint.h"
#include "tcp/error.h"
#include "tcp/tcp.h"

namespace tcp::detail {

// The handle-level operations the Listener and Connection wrappers
// are built on. Not part of the module's surface: a bare handle
// cannot say whether it listens or carries a stream, so callers go
// through the wrappers, which keep the two apart by type.
base::Result<Handle, Error> open_listener(const Endpoint& endpoint,
                                          u16* bound_port);
base::Result<Handle, Error> accept(Handle listener);
base::Result<Handle, Error> connect(const Endpoint& endpoint);
base::Result<usize, Error> read(Handle handle, std::span<char> bytes);
base::Result<void, Error> write(Handle handle, std::string_view bytes);
void close(Handle handle);

}  // namespace tcp::detail
