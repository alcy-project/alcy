// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `unicode` package.
//
// This file is the package's facade: the re-exports below are the
// package's implicit surface. The modules beside this one hold the
// definitions and are reachable by path.
//
// Text as Unicode over `core`'s byte view. Grapheme segmentation, case,
// and width arrive here as their callers do.

pub use package::utf8::valid
pub use package::xid::is_xid_start
pub use package::xid::is_xid_continue
pub use package::normalize::is_nfc
pub use package::normalize::is_nfd
pub use package::normalize::is_nfkc
pub use package::normalize::is_nfkd
pub use package::graphemes::Graphemes
pub use package::graphemes::graphemes
pub use package::graphemes::grapheme_count
