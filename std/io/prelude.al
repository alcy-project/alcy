// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// Toolchain standard library, `alcy/std` project, `io` package.
//
// This file is the package's facade: the re-exports below are the
// package's implicit surface. The modules beside this one hold the
// definitions and are reachable by path.
//
// The compiler recognises `print`, `println`, `eprint`, and `eprintln`
// by this package rather than by their names; all are expanded at
// compile time and none of the declared bodies executes. The `e` forms
// write stderr.

pub use package::print::print
pub use package::print::println
pub use package::print::eprint
pub use package::print::eprintln
pub use package::reader::BufReader
pub use package::scanner::ScanError
pub use package::scanner::Scanner
pub use package::file::read_file_bytes
pub use package::file::read_file_str
pub use package::file::sync_file
pub use package::file::sync_file_data
pub use package::file::write_file_bytes
pub use package::file::write_file_str
pub use package::file::FileKind
pub use package::file::FileMeta
pub use package::file::create_dir
pub use package::file::exists
pub use package::file::metadata
pub use package::file::remove_dir
pub use package::file::remove_file
pub use package::file::rename
pub use package::file::set_len
pub use package::args::arg_at
pub use package::args::arg_at_str
pub use package::args::args
pub use package::args::args_len
pub use package::args::args_str
