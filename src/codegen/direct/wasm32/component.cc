// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/wasm32/component.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace codegen::direct::wasm32 {
namespace {

// The `wasi:cli`/`wasi:io` release the component imports name. A host
// that serves it serves the whole 0.2 series' surface this runtime
// touches, `exit-with-code` included.
constexpr std::string_view K_VERSION = "0.2.12";

void u32_leb(std::vector<u8>& out, u32 value) {
  while (true) {
    const u8 byte = static_cast<u8>(value & 0x7f);
    value >>= 7;
    if (value == 0) {
      out.push_back(byte);
      return;
    }
    out.push_back(static_cast<u8>(byte | 0x80));
  }
}

// A component-level name: the plain-name spelling every import, export,
// and alias here uses.
void name(std::vector<u8>& out, std::string_view text) {
  out.push_back(0x00);
  u32_leb(out, static_cast<u32>(text.size()));
  out.insert(out.end(), text.begin(), text.end());
}

// A core-level name: a bare length-prefixed string.
void core_name(std::vector<u8>& out, std::string_view text) {
  u32_leb(out, static_cast<u32>(text.size()));
  out.insert(out.end(), text.begin(), text.end());
}

void section(std::vector<u8>& out, u8 id, std::vector<u8> payload) {
  out.push_back(id);
  u32_leb(out, static_cast<u32>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
}

void instance_import(std::vector<u8>& out,
                     std::string_view interface,
                     u32 type_index) {
  name(out, interface);
  out.push_back(0x05);  // the instance sort
  u32_leb(out, type_index);
}

// `(alias export <instance> <name>)` of the type sort. An alias's name
// is the bare spelling: no attributes prefix rides on it.
void alias_export_type(std::vector<u8>& out,
                       u32 instance,
                       std::string_view member) {
  out.push_back(0x03);  // the type sort
  out.push_back(0x00);  // the export kind
  u32_leb(out, instance);
  core_name(out, member);
}

// `(alias export <instance> <name>)` of the func sort.
void alias_export_func(std::vector<u8>& out,
                       u32 instance,
                       std::string_view member) {
  out.push_back(0x01);  // the func sort
  out.push_back(0x00);  // the export kind
  u32_leb(out, instance);
  core_name(out, member);
}

// `(alias core export <instance> <name>)` of a core sort. The sort is
// two bytes: the core marker, then the core sort itself.
void alias_core_export(std::vector<u8>& out,
                       u32 instance,
                       u8 core_sort,
                       std::string_view member) {
  out.push_back(0x00);  // the core marker
  out.push_back(core_sort);
  out.push_back(0x01);  // the core export kind
  u32_leb(out, instance);
  core_name(out, member);
}

void append_module(std::vector<u8>& out, const u8* data, usize size) {
  section(out, 0x01, std::vector<u8>(data, data + size));
}

// One exported interface member, as a core instance's or component
// instance's inline export: the name, then the sort and its index.
void inline_export(std::vector<u8>& out,
                   std::string_view member,
                   u8 sort,
                   u32 index) {
  core_name(out, member);
  out.push_back(sort);
  u32_leb(out, index);
}

// The wasi interfaces' declared instance types, in the encodings the
// reference toolchain writes for this exact member set. Each names the
// outer type indices the declaration order below establishes.
constexpr u8 K_ERROR_INSTANCE_TYPE[] = {
    0x01, 0x42, 0x01, 0x04, 0x00, 0x05, 0x65,
    0x72, 0x72, 0x6f, 0x72, 0x03, 0x01,
};
constexpr u8 K_STREAMS_INSTANCE_TYPE[] = {
    0x01, 0x42, 0x10, 0x04, 0x00, 0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74,
    0x2d, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x03, 0x01, 0x02, 0x03, 0x02,
    0x01, 0x01, 0x04, 0x00, 0x05, 0x65, 0x72, 0x72, 0x6f, 0x72, 0x03, 0x00,
    0x01, 0x01, 0x69, 0x02, 0x01, 0x71, 0x02, 0x15, 0x6c, 0x61, 0x73, 0x74,
    0x2d, 0x6f, 0x70, 0x65, 0x72, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x2d, 0x66,
    0x61, 0x69, 0x6c, 0x65, 0x64, 0x01, 0x03, 0x00, 0x06, 0x63, 0x6c, 0x6f,
    0x73, 0x65, 0x64, 0x00, 0x00, 0x04, 0x00, 0x0c, 0x73, 0x74, 0x72, 0x65,
    0x61, 0x6d, 0x2d, 0x65, 0x72, 0x72, 0x6f, 0x72, 0x03, 0x00, 0x04, 0x04,
    0x00, 0x0c, 0x69, 0x6e, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72, 0x65,
    0x61, 0x6d, 0x03, 0x01, 0x01, 0x68, 0x06, 0x01, 0x70, 0x7d, 0x01, 0x6a,
    0x01, 0x08, 0x01, 0x05, 0x01, 0x40, 0x02, 0x04, 0x73, 0x65, 0x6c, 0x66,
    0x07, 0x03, 0x6c, 0x65, 0x6e, 0x77, 0x00, 0x09, 0x04, 0x00, 0x22, 0x5b,
    0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64, 0x5d, 0x69, 0x6e, 0x70, 0x75, 0x74,
    0x2d, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x2e, 0x62, 0x6c, 0x6f, 0x63,
    0x6b, 0x69, 0x6e, 0x67, 0x2d, 0x72, 0x65, 0x61, 0x64, 0x01, 0x0a, 0x01,
    0x68, 0x00, 0x01, 0x6a, 0x00, 0x01, 0x05, 0x01, 0x40, 0x02, 0x04, 0x73,
    0x65, 0x6c, 0x66, 0x0b, 0x08, 0x63, 0x6f, 0x6e, 0x74, 0x65, 0x6e, 0x74,
    0x73, 0x08, 0x00, 0x0c, 0x04, 0x00, 0x2e, 0x5b, 0x6d, 0x65, 0x74, 0x68,
    0x6f, 0x64, 0x5d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74,
    0x72, 0x65, 0x61, 0x6d, 0x2e, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x69, 0x6e,
    0x67, 0x2d, 0x77, 0x72, 0x69, 0x74, 0x65, 0x2d, 0x61, 0x6e, 0x64, 0x2d,
    0x66, 0x6c, 0x75, 0x73, 0x68, 0x01, 0x0d,
};
constexpr u8 K_STDIN_INSTANCE_TYPE[] = {
    0x01, 0x42, 0x05, 0x02, 0x03, 0x02, 0x01, 0x03, 0x04, 0x00, 0x0c, 0x69,
    0x6e, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x03,
    0x00, 0x00, 0x01, 0x69, 0x01, 0x01, 0x40, 0x00, 0x00, 0x02, 0x04, 0x00,
    0x09, 0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64, 0x69, 0x6e, 0x01, 0x03,
};
constexpr u8 K_STDOUT_INSTANCE_TYPE[] = {
    0x01, 0x42, 0x05, 0x02, 0x03, 0x02, 0x01, 0x05, 0x04, 0x00,
    0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74,
    0x72, 0x65, 0x61, 0x6d, 0x03, 0x00, 0x00, 0x01, 0x69, 0x01,
    0x01, 0x40, 0x00, 0x00, 0x02, 0x04, 0x00, 0x0a, 0x67, 0x65,
    0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x01, 0x03,
};
constexpr u8 K_STDERR_INSTANCE_TYPE[] = {
    0x01, 0x42, 0x05, 0x02, 0x03, 0x02, 0x01, 0x07, 0x04, 0x00,
    0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74,
    0x72, 0x65, 0x61, 0x6d, 0x03, 0x00, 0x00, 0x01, 0x69, 0x01,
    0x01, 0x40, 0x00, 0x00, 0x02, 0x04, 0x00, 0x0a, 0x67, 0x65,
    0x74, 0x2d, 0x73, 0x74, 0x64, 0x65, 0x72, 0x72, 0x01, 0x03,
};
constexpr u8 K_EXIT_INSTANCE_TYPE[] = {
    0x01, 0x42, 0x02, 0x01, 0x40, 0x01, 0x0b, 0x73, 0x74, 0x61,
    0x74, 0x75, 0x73, 0x2d, 0x63, 0x6f, 0x64, 0x65, 0x7d, 0x01,
    0x00, 0x04, 0x00, 0x0e, 0x65, 0x78, 0x69, 0x74, 0x2d, 0x77,
    0x69, 0x74, 0x68, 0x2d, 0x63, 0x6f, 0x64, 0x65, 0x01, 0x00,
};

// The dispatch table the module's stream imports point at while the
// component is being built: the real lowered functions need the module's
// memory, which only exists once it is instantiated, so the imports name
// these dispatchers and the fixup module below re-points the table at
// them afterwards.
constexpr u8 K_SHIM_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x02, 0x60,
    0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x00, 0x60, 0x03, 0x7f, 0x7e, 0x7f, 0x00,
    0x03, 0x03, 0x02, 0x00, 0x01, 0x04, 0x05, 0x01, 0x70, 0x01, 0x02, 0x02,
    0x07, 0x1b, 0x03, 0x08, 0x24, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x73,
    0x01, 0x00, 0x05, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x00, 0x04, 0x72,
    0x65, 0x61, 0x64, 0x00, 0x01, 0x0a, 0x1f, 0x02, 0x0f, 0x00, 0x20, 0x00,
    0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b,
    0x0d, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x41, 0x01, 0x11, 0x01,
    0x00, 0x0b, 0x00, 0x10, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x04, 0x09, 0x02,
    0x00, 0x02, 0x77, 0x74, 0x01, 0x02, 0x72, 0x74,
};

// Writes the lowered stream functions into the shim's table: an element
// segment over the imported table does the whole job at instantiation.
constexpr u8 K_FIXUP_MODULE[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x02,
    0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x00, 0x60, 0x03, 0x7f, 0x7e,
    0x7f, 0x00, 0x02, 0x31, 0x03, 0x06, 0x61, 0x63, 0x74, 0x75, 0x61,
    0x6c, 0x05, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x00, 0x06, 0x61,
    0x63, 0x74, 0x75, 0x61, 0x6c, 0x04, 0x72, 0x65, 0x61, 0x64, 0x00,
    0x01, 0x04, 0x73, 0x68, 0x69, 0x6d, 0x08, 0x24, 0x69, 0x6d, 0x70,
    0x6f, 0x72, 0x74, 0x73, 0x01, 0x70, 0x01, 0x02, 0x02, 0x09, 0x08,
    0x01, 0x00, 0x41, 0x00, 0x0b, 0x02, 0x00, 0x01,
};

// One imported interface, declared and imported. The instance it lands
// in is the component instance index the running count names.
void declare_interface(std::vector<u8>& out,
                       std::string_view interface,
                       const u8* type,
                       usize type_size,
                       u32 type_index) {
  section(out, 0x07, std::vector<u8>(type, type + type_size));
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);  // one import
    instance_import(payload, interface, type_index);
    section(out, 0x0a, std::move(payload));
  }
}

// `(with "<import>" (instance <index>))` of a core instantiation. The
// argument appends to the instantiation's payload, never to the
// component stream.
void with_instance(std::vector<u8>& payload,
                   std::string_view import_name,
                   u32 instance) {
  core_name(payload, import_name);
  payload.push_back(0x12);  // the core instance sort
  u32_leb(payload, instance);
}

}  // namespace

std::vector<u8> wrap_component(std::vector<u8> core) {
  const std::string io_error =
      std::string("wasi:io/error@") + std::string(K_VERSION);
  const std::string io_streams =
      std::string("wasi:io/streams@") + std::string(K_VERSION);
  const std::string cli_stdin =
      std::string("wasi:cli/stdin@") + std::string(K_VERSION);
  const std::string cli_stdout =
      std::string("wasi:cli/stdout@") + std::string(K_VERSION);
  const std::string cli_stderr =
      std::string("wasi:cli/stderr@") + std::string(K_VERSION);
  const std::string cli_exit =
      std::string("wasi:cli/exit@") + std::string(K_VERSION);
  const std::string cli_run =
      std::string("wasi:cli/run@") + std::string(K_VERSION);

  std::vector<u8> out;
  out.insert(out.end(), {0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00});

  // The error interface's type, its import, and the resource type its
  // name exposes to the rest of the component (type 1).
  declare_interface(out, io_error, K_ERROR_INSTANCE_TYPE,
                    sizeof(K_ERROR_INSTANCE_TYPE), 0);
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_type(payload, 0, "error");
    section(out, 0x06, std::move(payload));
  }

  // The stream interface: both resources and the two methods the runtime
  // calls. Its input-stream handle becomes type 3, the index the stdin
  // interface's type names.
  declare_interface(out, io_streams, K_STREAMS_INSTANCE_TYPE,
                    sizeof(K_STREAMS_INSTANCE_TYPE), 2);
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_type(payload, 1, "input-stream");
    section(out, 0x06, std::move(payload));
  }

  // The three descriptor interfaces, one import each. Each writer's
  // instance type names the output-stream handle the alias after the
  // previous import introduced, so the aliases interleave with the
  // declarations the reference toolchain writes.
  declare_interface(out, cli_stdin, K_STDIN_INSTANCE_TYPE,
                    sizeof(K_STDIN_INSTANCE_TYPE), 4);
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_type(payload, 1, "output-stream");
    section(out, 0x06, std::move(payload));
  }
  declare_interface(out, cli_stdout, K_STDOUT_INSTANCE_TYPE,
                    sizeof(K_STDOUT_INSTANCE_TYPE), 6);
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_type(payload, 1, "output-stream");
    section(out, 0x06, std::move(payload));
  }
  declare_interface(out, cli_stderr, K_STDERR_INSTANCE_TYPE,
                    sizeof(K_STDERR_INSTANCE_TYPE), 8);
  declare_interface(out, cli_exit, K_EXIT_INSTANCE_TYPE,
                    sizeof(K_EXIT_INSTANCE_TYPE), 9);

  // The functions the lowerings read: the four memory-free imports and
  // the two stream methods.
  {
    std::vector<u8> payload;
    u32_leb(payload, 6);
    alias_export_func(payload, 3, "get-stdout");      // func 0
    alias_export_func(payload, 4, "get-stderr");      // func 1
    alias_export_func(payload, 2, "get-stdin");       // func 2
    alias_export_func(payload, 5, "exit-with-code");  // func 3
    alias_export_func(payload, 1,
                      "[method]output-stream.blocking-write-and-flush");  // 4
    alias_export_func(payload, 1,
                      "[method]input-stream.blocking-read");  // func 5
    section(out, 0x06, std::move(payload));
  }

  // The modules: the dispatch table, the fixup that points it at the
  // real stream functions once they exist, and the program module.
  append_module(out, K_SHIM_MODULE, sizeof(K_SHIM_MODULE));
  append_module(out, K_FIXUP_MODULE, sizeof(K_FIXUP_MODULE));
  append_module(out, core.data(), core.size());

  // The dispatch table module runs with no arguments (core instance 0).
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x00);  // the instantiate form
    u32_leb(payload, 0);      // the shim module
    u32_leb(payload, 0);      // no arguments
    section(out, 0x02, std::move(payload));
  }

  // The error resource's drop (core func 0), and the shim's two
  // dispatchers beside it (core funcs 1 and 2).
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x03);  // canon resource.drop
    u32_leb(payload, 1);      // the error type the alias above introduced
    section(out, 0x08, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 2);
    alias_core_export(payload, 0, 0x00, "write");  // core func 1
    alias_core_export(payload, 0, 0x00, "read");   // core func 2
    section(out, 0x06, std::move(payload));
  }

  // The error instance answers the module's drop import (core
  // instance 1).
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);  // the exports form
    u32_leb(payload, 1);
    inline_export(payload, "[resource-drop]error", 0x00, 0);
    section(out, 0x02, std::move(payload));
  }

  // The stream interface's core instance answers with the dispatchers
  // (core instance 2); the real functions land in the table later.
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);  // the exports form
    u32_leb(payload, 2);
    inline_export(payload, "[method]output-stream.blocking-write-and-flush",
                  0x00, 1);
    inline_export(payload, "[method]input-stream.blocking-read", 0x00, 2);
    section(out, 0x02, std::move(payload));
  }

  // The four memory-free imports lower without the module's memory, and
  // each answers one core instance (1 through 4, with the memory-free
  // lowerings at core funcs 3 through 6).
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_func(payload, 3, "get-stdout");  // component func 0
    section(out, 0x06, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    payload.push_back(0x00);
    u32_leb(payload, 0);  // the component func above
    u32_leb(payload, 0);  // no options
    section(out, 0x08, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    u32_leb(payload, 1);
    inline_export(payload, "get-stdout", 0x00, 3);
    section(out, 0x02, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_func(payload, 4, "get-stderr");  // component func 1
    section(out, 0x06, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    payload.push_back(0x00);
    u32_leb(payload, 1);
    u32_leb(payload, 0);
    section(out, 0x08, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    u32_leb(payload, 1);
    inline_export(payload, "get-stderr", 0x00, 4);
    section(out, 0x02, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_func(payload, 2, "get-stdin");  // component func 2
    section(out, 0x06, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    payload.push_back(0x00);
    u32_leb(payload, 2);
    u32_leb(payload, 0);
    section(out, 0x08, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    u32_leb(payload, 1);
    inline_export(payload, "get-stdin", 0x00, 5);
    section(out, 0x02, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    alias_export_func(payload, 5, "exit-with-code");  // component func 3
    section(out, 0x06, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    payload.push_back(0x00);
    u32_leb(payload, 3);
    u32_leb(payload, 0);
    section(out, 0x08, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);
    u32_leb(payload, 1);
    inline_export(payload, "exit-with-code", 0x00, 6);
    section(out, 0x02, std::move(payload));
  }

  // The program module, with every import it declared (core instance 7).
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x00);  // the instantiate form
    u32_leb(payload, 2);      // the main module
    u32_leb(payload, 7);      // seven with-arguments
    with_instance(payload, io_error, 1);
    with_instance(payload, io_streams, 2);
    with_instance(payload, cli_stdin, 5);
    with_instance(payload, cli_stdout, 3);
    with_instance(payload, cli_stderr, 4);
    with_instance(payload, cli_exit, 6);
    with_instance(payload, "wasi:cli/shim", 0);
    section(out, 0x02, std::move(payload));
  }

  // The module's memory, its realloc, and its entry.
  {
    std::vector<u8> payload;
    u32_leb(payload, 3);
    alias_core_export(payload, 7, 0x02, "memory");        // core memory 0
    alias_core_export(payload, 7, 0x00, "cabi_realloc");  // core func 7
    alias_core_export(payload, 7, 0x00, "_start");        // core func 10
    section(out, 0x06, std::move(payload));
  }

  // The stream methods' real lowerings, now that the memory exists:
  // write (core func 8) and read (core func 9), the read's returned list
  // allocated through the module's realloc.
  {
    std::vector<u8> payload;
    u32_leb(payload, 2);
    payload.push_back(0x01);
    payload.push_back(0x00);
    u32_leb(payload, 4);      // the component func the alias above named
    u32_leb(payload, 1);      // one option
    payload.push_back(0x03);  // the memory option
    u32_leb(payload, 0);      // core memory 0
    payload.push_back(0x01);
    payload.push_back(0x00);
    u32_leb(payload, 5);
    u32_leb(payload, 2);
    payload.push_back(0x03);
    u32_leb(payload, 0);
    payload.push_back(0x04);  // the realloc option
    u32_leb(payload, 7);
    section(out, 0x08, std::move(payload));
  }

  // The actual stream functions, and the fixup that points the shim's
  // table at them.
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x01);  // the exports form
    u32_leb(payload, 2);
    inline_export(payload, "write", 0x00, 9);
    inline_export(payload, "read", 0x00, 10);
    section(out, 0x02, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x00);  // the instantiate form
    u32_leb(payload, 1);      // the fixup module
    u32_leb(payload, 2);      // two with-arguments
    with_instance(payload, "actual", 8);
    with_instance(payload, "shim", 0);
    section(out, 0x02, std::move(payload));
  }

  // The run export: the entry lifted as `() -> result`, wrapped in the
  // `wasi:cli/run` interface the host starts.
  {
    std::vector<u8> payload;
    u32_leb(payload, 2);
    payload.push_back(0x6a);  // the bare result: no ok, no error
    payload.push_back(0x00);
    payload.push_back(0x00);
    payload.push_back(0x40);  // functype
    u32_leb(payload, 0);      // no params
    payload.push_back(0x00);  // a single result
    u32_leb(payload, 10);     // the bare result this section declared
    section(out, 0x07, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x00);  // canon lift
    payload.push_back(0x00);  // the func sort
    u32_leb(payload, 8);      // the aliased entry
    u32_leb(payload, 0);      // no options
    u32_leb(payload, 11);     // the functype this section declared
    section(out, 0x08, std::move(payload));
  }
  // The run interface instance: a one-function component that imports
  // the lifted `run` and re-exports it under the interface's name, since
  // an interface export carries the interface's own type.
  {
    std::vector<u8> nested = {
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x08, 0x02,
        0x6a, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x0a, 0x14, 0x01, 0x00,
        0x0f, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x2d, 0x66, 0x75, 0x6e,
        0x63, 0x2d, 0x72, 0x75, 0x6e, 0x01, 0x01, 0x07, 0x08, 0x02, 0x6a,
        0x00, 0x00, 0x40, 0x00, 0x00, 0x02, 0x0b, 0x0b, 0x01, 0x00, 0x03,
        0x72, 0x75, 0x6e, 0x01, 0x00, 0x01, 0x01, 0x03,
    };
    section(out, 0x04, std::move(nested));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    payload.push_back(0x00);  // the instantiate form
    u32_leb(payload, 0);      // the nested component
    u32_leb(payload, 1);      // one with-argument
    core_name(payload, "import-func-run");
    payload.push_back(0x01);  // the func sort
    u32_leb(payload, 10);     // the lifted run
    section(out, 0x05, std::move(payload));
  }
  {
    std::vector<u8> payload;
    u32_leb(payload, 1);
    name(payload, cli_run);
    payload.push_back(0x05);  // the instance sort
    u32_leb(payload, 6);      // the instance this section declared
    payload.push_back(0x00);  // no outer type named for the export
    section(out, 0x0b, std::move(payload));
  }
  return out;
}

}  // namespace codegen::direct::wasm32
