// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/wasm32/emit.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/diag_code.h"
#include "codegen/direct/wasm32/component.h"
#include "codegen/direct/wasm32/module.h"
#include "codegen/direct/wasm32/opcodes.h"
#include "codegen/direct/wasm32/writer.h"
#include "codegen/reachability.h"
#include "codegen/target.h"
#include "config/build_config.h"
#include "debug/dcheck.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/messages.h"
#include "ir/block.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "overlay/overlay.h"
#include "pkg/profile.h"
#include "symbol/mangle.h"

namespace codegen::direct::wasm32 {
namespace {

using op::OP_BLOCK;
using op::OP_BLOCK_VOID;
using op::OP_BR;
using op::OP_BR_IF;
using op::OP_BR_TABLE;
using op::OP_CALL;
using op::OP_CALL_INDIRECT;
using op::OP_ELSE;
using op::OP_END;
using op::OP_F32_CONST;
using op::OP_F64_CONST;
using op::OP_GLOBAL_GET;
using op::OP_GLOBAL_SET;
using op::OP_I32_ADD;
using op::OP_I32_AND;
using op::OP_I32_CONST;
using op::OP_I32_EQ;
using op::OP_I32_EQZ;
using op::OP_I32_GE_U;
using op::OP_I32_GT_U;
using op::OP_I32_LE_S;
using op::OP_I32_SHL;
using op::OP_I32_SHR_U;
using op::OP_I32_SUB;
using op::OP_I64_CONST;
using op::OP_I64_EQ;
using op::OP_I64_EXTEND_I32_S;
using op::OP_IF;
using op::OP_LOCAL_GET;
using op::OP_LOCAL_SET;
using op::OP_LOOP;
using op::OP_MEMORY_GROW;
using op::OP_MEMORY_SIZE;
using op::OP_RETURN;
using op::OP_SELECT;
using op::OP_UNREACHABLE;

// A definition whose aggregate result has to live somewhere the frame
// owns: a call's sret destination, a load's copy target, an aggregate
// built in place.
bool needs_slot(const ir::Instruction& instr) {
  using O = ir::Opcode;
  return instr.op == O::Call || instr.op == O::Load ||
         instr.op == O::InsertValue;
}

// What the allocator's failure path reports before it exits: the
// memory could not grow to satisfy the request.
constexpr std::string_view ALLOC_FAILURE = "allocation failed";
// The checked arithmetic's aborts; the message matches the LLVM
// runtime's.
constexpr std::string_view OVERFLOW_FAILURE = "integer overflow";
constexpr std::string_view SHIFT_FAILURE = "shift out of range";
// The shadow stack crossing its reserve would land on the heap, so the
// frame guard reports the reserve's name instead of corrupting.
constexpr std::string_view STACK_FAILURE = "stack overflow";

// The wasm signature of the imports the runtime provides itself, spelled
// once so the import declarations and the extern aliasing cannot drift.
FuncType fd_io_type() {
  return FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32},
                  {ValType::I32}};
}
FuncType proc_exit_type() {
  return FuncType{{ValType::I32}, {}};
}
FuncType panic_type() {
  return FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {}};
}
FuncType io_type() {
  return FuncType{{ValType::I32, ValType::I32, ValType::I32}, {ValType::I64}};
}
FuncType alloc_type() {
  return FuncType{{ValType::I32, ValType::I32}, {ValType::I32}};
}
FuncType three_word_void_type() {
  return FuncType{{ValType::I32, ValType::I32, ValType::I32}, {}};
}

// The externs the runtime answers itself never become WASI imports: a
// runtime symbol is one of them, and on wasip1 so are the preview1
// calls the runtime's own bodies reach. Anything else an extern "C"
// declaration names is one on wasip1.
bool is_runtime_export(std::string_view name) {
  return symbol::runtime_symbol_item(name).has_value() || name == "fd_write" ||
         name == "fd_read" || name == "proc_exit";
}

// Whether a type crosses the wasip1 extern boundary as one wasm word.
// Only scalars and raw pointers do; aggregates, slices, str, closures,
// and references do not.
bool extern_word(ir::TypeTag tag) {
  switch (tag) {
    case ir::TypeTag::I1:
    case ir::TypeTag::I8:
    case ir::TypeTag::I16:
    case ir::TypeTag::I32:
    case ir::TypeTag::I64:
    case ir::TypeTag::U8:
    case ir::TypeTag::U16:
    case ir::TypeTag::U32:
    case ir::TypeTag::U64:
    case ir::TypeTag::Isize:
    case ir::TypeTag::Usize:
    case ir::TypeTag::F32:
    case ir::TypeTag::F64:
    case ir::TypeTag::Char:
    case ir::TypeTag::Rune:
    case ir::TypeTag::Ptr:
    case ir::TypeTag::RawPtr:
    case ir::TypeTag::RawMutPtr: return true;
    default: return false;
  }
}

// The `main` a binary runs, matching what the analyzer admits and the
// LLVM backend's wrapper expects.
bool is_entry_candidate(const ir::Storage& storage,
                        ir::SymbolTable& strings,
                        const ir::Function& function) {
  if (function.meta.kind != ir::SymbolKind::Free) {
    return false;
  }
  if (strings.get(function.meta.name) != "main") {
    return false;
  }
  if (!function.meta.param_types.empty()) {
    return false;
  }
  const ir::TypeTag ret = storage.types()[function.meta.return_type].tag;
  return ret == ir::TypeTag::Void || ret == ir::TypeTag::I32 ||
         ret == ir::TypeTag::Never || ret == ir::TypeTag::Enum;
}

}  // namespace

Emitter::Emitter(codegen::EmitRequest request)
    : storage_(std::move(request.storage).unwrap()),
      spans_(request.instr_spans),
      strings_(request.strings),
      overlay_(request.overlay),
      bag_(request.bag),
      target_(request.target),
      emit_entry_(request.emit_entry),
      debug_names_(request.options.debug_info != pkg::DebugInfoLevel::Off) {
  p2_ = target_.triple.find("wasip2") != std::string_view::npos;
  if (p2_) {
    DROP_ERROR = 0;
    GET_STDOUT = 1;
    GET_STDERR = 2;
    GET_STDIN = 3;
    EXIT = 4;
    SHIM_WRITE = 5;
    SHIM_READ = 6;
    SHIM_PREOPENS = 7;
    SHIM_OPEN_AT = 8;
    SHIM_READ_VIA_STREAM = 9;
    SHIM_WRITE_VIA_STREAM = 10;
    SHIM_BLOCKING_WRITE = 11;
    SHIM_BLOCKING_READ = 12;
    SHIM_SYNC = 13;
    SHIM_SYNC_DATA = 14;
    SHIM_DROP_DESCRIPTOR = 15;
    SHIM_DROP_INPUT_STREAM = 16;
    SHIM_DROP_OUTPUT_STREAM = 17;
    SHIM_CREATE_DIRECTORY_AT = 18;
    SHIM_SET_SIZE = 19;
    SHIM_STAT_AT = 20;
    SHIM_RENAME_AT = 21;
    SHIM_UNLINK_FILE_AT = 22;
    SHIM_REMOVE_DIRECTORY_AT = 23;
    WRITE_ALL = 24;
    PANIC = 25;
    SYS_WRITE = 26;
    ALLOC = 27;
    DEALLOC = 28;
    CHECK_OVERFLOW = 29;
    CHECK_SHIFT = 30;
    SYS_READ = 31;
    CABI_REALLOC = 32;
    RUNTIME_FUNCTIONS = 33;
  } else {
    // The three imports the runtime needs come first; the extern "C"
    // declarations the program carries follow them, so they keep their
    // relative order and the runtime shifts past them. declare_runtime
    // fixes the indices once it knows how many the program adds.
    FD_WRITE = 0;
    FD_READ = 1;
    PROC_EXIT = 2;
  }
}

base::Result<std::vector<u8>, codegen::EmitError> emit_module(
    codegen::EmitRequest request) {
  Emitter emitter(std::move(request));
  return emitter.run();
}

Emitter::EmitResult Emitter::unsupported(diag::Span span,
                                         std::string_view what) {
  if (!failed_) {
    (void)bag_->emit<i18n::Key::CodegenWasmUnsupported>(
        codegen::DiagCode::Unsupported, span, what);
    failed_ = true;
  }
  return base::make_err(codegen::EmitError::Unsupported);
}

diag::Span Emitter::span_of(ir::InstructionIdx index) const {
  return index.idx < spans_.size() ? spans_[index.idx] : diag::Span{};
}

base::Result<std::vector<u8>, codegen::EmitError> Emitter::run() {
  // The memory section is finalized once every data segment is placed;
  // adding data needs a memory declared, so it starts as one page.
  builder_.set_memory(1);
  // Address zero is the runtime's null, so nothing the program owns is
  // placed there; the strings start past a small gap.
  constexpr u8 ZERO_GAP[16] = {};
  (void)builder_.add_data(ZERO_GAP, 16);
  data_end_ = sizeof(ZERO_GAP);
  declare_runtime();
  if (choose_roots().is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  {
    std::vector<u32> entries;
    for (const ir::FunctionIdx index : storage_.functions().idx_range()) {
      if (function_index_[index.idx] != NO_LOCAL) {
        entries.push_back(function_index_[index.idx]);
      }
    }
    if (!entries.empty()) {
      // Slot i holds function i, so a function value is its own index.
      builder_.set_table(RUNTIME_FUNCTIONS + static_cast<u32>(entries.size()));
      builder_.add_element(RUNTIME_FUNCTIONS, entries);
    }
  }
  // The runtime's newline is data too, and the scratch slot the layout
  // publishes sits after every string; both must be placed before any
  // body bakes an address in. The panic chrome is data for the same
  // reason, and the frame guard names the stack reserve from inside
  // every function body.
  (void)newline_offset();
  panic_text_ = data_for("panic");
  at_text_ = data_for(" at ");
  colon_text_ = data_for(": ");
  overflow_text_ = data_for(OVERFLOW_FAILURE);
  shift_text_ = data_for(SHIFT_FAILURE);
  stack_text_ = data_for(STACK_FAILURE);
  if (emit_program().is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  if (emit_start().is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  // The allocator's failure message is data like the strings, so it
  // must be placed before the layout that publishes the heap.
  alloc_failure_ = data_for(ALLOC_FAILURE);
  add_memory_and_globals();
  emit_runtime_bodies();
  builder_.export_memory("memory");
  if (p2_) {
    // The canonical ABI's allocator: the host reaches it when a lowered
    // import returns a list, so the component names it beside the
    // memory.
    builder_.export_function("cabi_realloc", CABI_REALLOC);
  }
  if (start_index_ != NO_LOCAL) {
    builder_.export_function("_start", start_index_);
  }
  if (debug_names_) {
    // Every defined function carries the name its source spelled: the
    // module path a generic instantiation came from, then the name.
    for (const ir::FunctionIdx index : storage_.functions().idx_range()) {
      const u32 wasm = function_index_[index.idx];
      if (wasm == NO_LOCAL) {
        continue;
      }
      const ir::FunctionMeta& meta = storage_.functions()[index].meta;
      std::string name;
      const std::string_view path = strings_->get(meta.path);
      if (!path.empty()) {
        name += path;
        name += "::";
      }
      name += strings_->get(meta.name);
      builder_.name_function(wasm, name);
    }
  }
  std::vector<u8> module = builder_.finish();
  if (p2_) {
    // A wasip2 artifact is the component the host starts: the module is
    // its inner half, and the wrapper carries the wasi imports the
    // runtime meets and the `run` export the host calls.
    return base::make_ok(wrap_component(std::move(module)));
  }
  return base::make_ok(std::move(module));
}

// The slot the runtime reserves for `name`, and the signature the slot
// carries, when `name` is one the runtime answers itself. The runtime
// answers its own symbols on every target, keyed by the item the
// symbol spells; the preview1 imports exist on wasip1 only.
std::optional<std::pair<FuncType, u32>> Emitter::runtime_slot(
    std::string_view name) const {
  const std::optional<std::string> item = symbol::runtime_symbol_item(name);
  if (item.has_value()) {
    if (*item == "panic") {
      return std::pair{panic_type(), PANIC};
    }
    if (*item == "sys::write") {
      return std::pair{io_type(), SYS_WRITE};
    }
    if (*item == "sys::read") {
      return std::pair{io_type(), SYS_READ};
    }
    if (*item == "alloc") {
      return std::pair{alloc_type(), ALLOC};
    }
    if (*item == "dealloc") {
      return std::pair{three_word_void_type(), DEALLOC};
    }
    return std::nullopt;
  }
  if (p2_) {
    // The filesystem surface's slots, spelled the way the standard
    // library's declarations spell them. A signature that does not
    // match the slot's leaves the declaration unbound, and the call
    // site reports it.
    if (name == "preopens") {
      return std::pair{FuncType{{ValType::I32}, {}}, SHIM_PREOPENS};
    }
    if (name == "open_at") {
      return std::pair{
          FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32,
                    ValType::I32, ValType::I32, ValType::I32},
                   {}},
          SHIM_OPEN_AT};
    }
    if (name == "read_via_stream") {
      return std::pair{FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}},
                       SHIM_READ_VIA_STREAM};
    }
    if (name == "write_via_stream") {
      return std::pair{FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}},
                       SHIM_WRITE_VIA_STREAM};
    }
    if (name == "blocking_write") {
      return std::pair{
          FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32},
                   {}},
          SHIM_BLOCKING_WRITE};
    }
    if (name == "blocking_read") {
      return std::pair{FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}},
                       SHIM_BLOCKING_READ};
    }
    if (name == "file_sync") {
      return std::pair{FuncType{{ValType::I32, ValType::I32}, {}}, SHIM_SYNC};
    }
    if (name == "file_sync_data") {
      return std::pair{FuncType{{ValType::I32, ValType::I32}, {}},
                       SHIM_SYNC_DATA};
    }
    if (name == "drop_descriptor") {
      return std::pair{FuncType{{ValType::I32}, {}}, SHIM_DROP_DESCRIPTOR};
    }
    if (name == "drop_input_stream") {
      return std::pair{FuncType{{ValType::I32}, {}}, SHIM_DROP_INPUT_STREAM};
    }
    if (name == "drop_output_stream") {
      return std::pair{FuncType{{ValType::I32}, {}}, SHIM_DROP_OUTPUT_STREAM};
    }
    if (name == "create_directory_at") {
      return std::pair{
          FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32},
                   {}},
          SHIM_CREATE_DIRECTORY_AT};
    }
    if (name == "set_size") {
      return std::pair{FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}},
                       SHIM_SET_SIZE};
    }
    if (name == "stat_file_at") {
      return std::pair{FuncType{{ValType::I32, ValType::I32, ValType::I32,
                                 ValType::I32, ValType::I32},
                                {}},
                       SHIM_STAT_AT};
    }
    if (name == "rename_at") {
      return std::pair{
          FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32,
                    ValType::I32, ValType::I32, ValType::I32},
                   {}},
          SHIM_RENAME_AT};
    }
    if (name == "unlink_file_at") {
      return std::pair{
          FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32},
                   {}},
          SHIM_UNLINK_FILE_AT};
    }
    if (name == "remove_directory_at") {
      return std::pair{
          FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32},
                   {}},
          SHIM_REMOVE_DIRECTORY_AT};
    }
    return std::nullopt;
  }
  if (name == "fd_write") {
    return std::pair{fd_io_type(), FD_WRITE};
  }
  if (name == "fd_read") {
    return std::pair{fd_io_type(), FD_READ};
  }
  if (name == "proc_exit") {
    return std::pair{proc_exit_type(), PROC_EXIT};
  }
  return std::nullopt;
}

// Records the runtime's slot for each extern "C" declaration whose
// signature is the slot's; everything else keeps its current value. An
// extern that names a runtime symbol with a different signature is not
// bound; binding it would write a call whose operands do not match the
// import's type. Runs once the slots are known.
void Emitter::alias_runtime_imports() {
  const auto& externs = storage_.external_functions();
  for (u32 index = 0; index < externs.size(); ++index) {
    const std::string_view name = strings_->get(externs[index].meta.name);
    const std::optional<std::pair<FuncType, u32>> slot = runtime_slot(name);
    if (!slot.has_value()) {
      continue;
    }
    const std::optional<FuncType> type = wasm_extern_type(externs[index]);
    if (type.has_value() && *type == slot->first) {
      extern_imports_[index] = slot->second;
    }
  }
}

// Assigns NO_LOCAL to every extern, then imports the ones the runtime
// does not answer from wasi_snapshot_preview1, in declaration order, and
// records where each landed. A declaration whose signature does not fit
// the preview1 shape (scalars and raw pointers only) is left for the
// call site to report. Only meaningful in the preview1 direction.
u32 Emitter::import_unbound_externs() {
  const auto& externs = storage_.external_functions();
  extern_imports_.assign(externs.size(), NO_LOCAL);
  u32 count = 0;
  for (u32 index = 0; index < externs.size(); ++index) {
    if (extern_imports_[index] != NO_LOCAL) {
      continue;
    }
    const std::string_view name = strings_->get(externs[index].meta.name);
    if (is_runtime_export(name)) {
      continue;
    }
    const std::optional<FuncType> type = wasm_extern_type(externs[index]);
    if (!type.has_value()) {
      continue;
    }
    extern_imports_[index] = 3 + count;
    const u32 type_index = builder_.add_type(*type);
    builder_.add_import("wasi_snapshot_preview1", name, type_index);
    ++count;
  }
  return count;
}

std::optional<FuncType> Emitter::wasm_extern_type(
    const ir::ExternalFunction& external) const {
  FuncType type;
  for (const ir::TypeIdx param : external.meta.param_types) {
    // A zero-sized parameter carries no word into the callee.
    const std::optional<ValueShape> shape = shape_of(param);
    if (shape.has_value() && shape->words == 0) {
      continue;
    }
    const ir::TypeTag tag = storage_.types()[param].tag;
    if (!extern_word(tag) || !shape.has_value() || shape->words != 1) {
      return std::nullopt;
    }
    type.params.push_back(shape->type);
  }
  const ir::TypeIdx ret = external.meta.return_type;
  const std::optional<ValueShape> result = shape_of(ret);
  if (!result.has_value()) {
    return std::nullopt;
  }
  if (result->words == 1 && extern_word(storage_.types()[ret].tag)) {
    type.results.push_back(result->type);
  } else if (result->words != 0) {
    return std::nullopt;
  }
  return type;
}

// The type section and the function index space's runtime half. The
// emitter's index constants are this function's to keep.
void Emitter::declare_runtime() {
  if (p2_) {
    const u32 drop = builder_.add_type(FuncType{{ValType::I32}, {}});
    const u32 get = builder_.add_type(FuncType{{}, {ValType::I32}});
    const u32 exit_type = builder_.add_type(FuncType{{ValType::I32}, {}});
    const u32 write_imp = builder_.add_type(
        FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {}});
    const u32 read_imp = builder_.add_type(
        FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}});
    DROP_ERROR = builder_.add_import("wasi:io/error@0.2.12",
                                     "[resource-drop]error", drop);
    GET_STDOUT =
        builder_.add_import("wasi:cli/stdout@0.2.12", "get-stdout", get);
    GET_STDERR =
        builder_.add_import("wasi:cli/stderr@0.2.12", "get-stderr", get);
    GET_STDIN = builder_.add_import("wasi:cli/stdin@0.2.12", "get-stdin", get);
    EXIT = builder_.add_import("wasi:cli/exit@0.2.12", "exit-with-code",
                               exit_type);
    SHIM_WRITE = builder_.add_import("wasi:cli/shim", "write", write_imp);
    SHIM_READ = builder_.add_import("wasi:cli/shim", "read", read_imp);
    // The filesystem surface's slots, in their index order: each one
    // answers through the shim's table like the stream writes.
    const u32 retptr = builder_.add_type(FuncType{{ValType::I32}, {}});
    const u32 open_at = builder_.add_type(
        FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32,
                  ValType::I32, ValType::I32, ValType::I32},
                 {}});
    const u32 stream_imp = builder_.add_type(
        FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}});
    const u32 sync_imp =
        builder_.add_type(FuncType{{ValType::I32, ValType::I32}, {}});
    SHIM_PREOPENS = builder_.add_import("wasi:cli/shim", "preopens", retptr);
    SHIM_OPEN_AT = builder_.add_import("wasi:cli/shim", "open-at", open_at);
    SHIM_READ_VIA_STREAM =
        builder_.add_import("wasi:cli/shim", "rvs", stream_imp);
    SHIM_WRITE_VIA_STREAM =
        builder_.add_import("wasi:cli/shim", "wvs", stream_imp);
    SHIM_BLOCKING_WRITE =
        builder_.add_import("wasi:cli/shim", "bwrite", write_imp);
    SHIM_BLOCKING_READ =
        builder_.add_import("wasi:cli/shim", "bread", stream_imp);
    SHIM_SYNC = builder_.add_import("wasi:cli/shim", "sync", sync_imp);
    SHIM_SYNC_DATA =
        builder_.add_import("wasi:cli/shim", "sync-data", sync_imp);
    SHIM_DROP_DESCRIPTOR =
        builder_.add_import("wasi:cli/shim", "dropd", retptr);
    SHIM_DROP_INPUT_STREAM =
        builder_.add_import("wasi:cli/shim", "drops", retptr);
    SHIM_DROP_OUTPUT_STREAM =
        builder_.add_import("wasi:cli/shim", "dropo", retptr);
    // The directory-level calls the whole-file surface grew: creation,
    // truncation, the stat pair, the rename, and the two removals.
    // Every one answers through the scratch pointer like the syncs do;
    // stat's record lands there in the canonical ABI's own layout.
    const u32 path_call = builder_.add_type(
        FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {}});
    const u32 set_size = builder_.add_type(
        FuncType{{ValType::I32, ValType::I64, ValType::I32}, {}});
    const u32 stat_at = builder_.add_type(FuncType{
        {ValType::I32, ValType::I32, ValType::I32, ValType::I32, ValType::I32},
        {}});
    const u32 rename_at = builder_.add_type(
        FuncType{{ValType::I32, ValType::I32, ValType::I32, ValType::I32,
                  ValType::I32, ValType::I32, ValType::I32},
                 {}});
    SHIM_CREATE_DIRECTORY_AT =
        builder_.add_import("wasi:cli/shim", "mkdir-at", path_call);
    SHIM_SET_SIZE = builder_.add_import("wasi:cli/shim", "set-size", set_size);
    SHIM_STAT_AT = builder_.add_import("wasi:cli/shim", "stat-at", stat_at);
    SHIM_RENAME_AT =
        builder_.add_import("wasi:cli/shim", "rename-at", rename_at);
    SHIM_UNLINK_FILE_AT =
        builder_.add_import("wasi:cli/shim", "unlink-at", path_call);
    SHIM_REMOVE_DIRECTORY_AT =
        builder_.add_import("wasi:cli/shim", "rmdir-at", path_call);
    // The extern "C" declarations that name the runtime's slots bind to
    // them; nothing else is imported on this target.
    extern_imports_.assign(storage_.external_functions().size(), NO_LOCAL);
    alias_runtime_imports();
  } else {
    const u32 fd_write = builder_.add_type(fd_io_type());
    const u32 fd_read = builder_.add_type(fd_io_type());
    const u32 proc_exit = builder_.add_type(proc_exit_type());
    FD_WRITE =
        builder_.add_import("wasi_snapshot_preview1", "fd_write", fd_write);
    FD_READ = builder_.add_import("wasi_snapshot_preview1", "fd_read", fd_read);
    PROC_EXIT =
        builder_.add_import("wasi_snapshot_preview1", "proc_exit", proc_exit);
    // The extern "C" declarations the program carries import from
    // wasi_snapshot_preview1 too; they follow the runtime's own imports
    // and the defined functions shift past them. The runtime's slots are
    // recorded once they are known.
    const u32 count = import_unbound_externs();
    const u32 base = 3 + count;
    WRITE_ALL = base + 0;
    PANIC = base + 1;
    SYS_WRITE = base + 2;
    ALLOC = base + 3;
    DEALLOC = base + 4;
    CHECK_OVERFLOW = base + 5;
    CHECK_SHIFT = base + 6;
    SYS_READ = base + 7;
    RUNTIME_FUNCTIONS = base + 8;
    alias_runtime_imports();
  }
  const u32 panic = builder_.add_type(panic_type());
  const u32 write_all = builder_.add_type(three_word_void_type());
  const u32 check = builder_.add_type(three_word_void_type());
  const u32 alloc = builder_.add_type(alloc_type());
  // The faithful descriptor calls answer the bytes or the negated errno
  // in an i64.
  const u32 sys_io = builder_.add_type(io_type());

  const u32 write_all_index = builder_.add_function(write_all);
  DCHECK_EQ(write_all_index, WRITE_ALL);
  const u32 panic_index = builder_.add_function(panic);
  DCHECK_EQ(panic_index, PANIC);
  const u32 sys_write_index = builder_.add_function(sys_io);
  DCHECK_EQ(sys_write_index, SYS_WRITE);
  const u32 alloc_index = builder_.add_function(alloc);
  DCHECK_EQ(alloc_index, ALLOC);
  const u32 dealloc_index = builder_.add_function(write_all);
  DCHECK_EQ(dealloc_index, DEALLOC);
  const u32 check_overflow_index = builder_.add_function(check);
  DCHECK_EQ(check_overflow_index, CHECK_OVERFLOW);
  const u32 check_shift_index = builder_.add_function(check);
  DCHECK_EQ(check_shift_index, CHECK_SHIFT);
  const u32 sys_read_index = builder_.add_function(sys_io);
  DCHECK_EQ(sys_read_index, SYS_READ);
  if (p2_) {
    const u32 cabi = builder_.add_type(fd_io_type());
    CABI_REALLOC = builder_.add_function(cabi);
  }
}

Emitter::EmitResult Emitter::choose_roots() {
  function_index_.assign(storage_.functions().size(), NO_LOCAL);
  std::vector<ir::FunctionIdx> roots;
  if (emit_entry_) {
    for (const ir::FunctionIdx index : storage_.functions().idx_range()) {
      if (is_entry_candidate(storage_, *strings_,
                             storage_.functions()[index])) {
        entry_ = index;
        break;
      }
    }
    if (!entry_.is_valid()) {
      return unsupported(diag::Span{}, "main");
    }
    roots.push_back(entry_);
  } else {
    // A library has no entry to prune from, so every free function is part
    // of its surface. The exported subset narrows when visibility reaches
    // the IR. A parametric function is no part of it: the specialization
    // clones it per instantiation.
    std::vector<bool> parametric(storage_.functions().size(), false);
    for (const ir::FunctionIdx index : storage_.parametric_functions()) {
      parametric[index.idx] = true;
    }
    for (const ir::FunctionIdx index : storage_.functions().idx_range()) {
      if (storage_.functions()[index].meta.kind == ir::SymbolKind::Free &&
          !parametric[index.idx]) {
        roots.push_back(index);
      }
    }
  }
  reachable_ = reachable_functions(storage_, roots);
  // Every reachable function takes its index before any body is written:
  // a call may name a function that comes later in the module, and the
  // emitter writes call operands as fixed indices.
  u32 next = RUNTIME_FUNCTIONS;
  for (const ir::FunctionIdx index : storage_.functions().idx_range()) {
    if (reachable_[index.idx]) {
      function_index_[index.idx] = next++;
    }
  }
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_program() {
  for (const ir::FunctionIdx index : storage_.functions().idx_range()) {
    if (!reachable_[index.idx]) {
      continue;
    }
    if (emit_function(index).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
  return base::make_ok();
}

std::optional<ValueShape> Emitter::shape_of(ir::TypeIdx type) const {
  using T = ir::TypeTag;
  const ir::TypeNode& node = storage_.types()[type];
  switch (node.tag) {
    case T::Void:
    case T::Never:
    case T::Error: return ValueShape{ValType::I32, 0};
    case T::I1:
    case T::I8:
    case T::I16:
    case T::I32:
    case T::U8:
    case T::U16:
    case T::U32:
    case T::Char:
    case T::Rune:
    case T::Ptr:
    case T::RawPtr:
    case T::RawMutPtr:
    case T::Function: return ValueShape{ValType::I32, 1};
    case T::I64:
    case T::U64: return ValueShape{ValType::I64, 1};
    case T::Isize:
    case T::Usize:
      return target_.width == ir::PointerWidth::W64
                 ? ValueShape{ValType::I64, 1}
                 : ValueShape{ValType::I32, 1};
    case T::F32: return ValueShape{ValType::F32, 1};
    case T::F64: return ValueShape{ValType::F64, 1};
    case T::Str:
    case T::Slice: return ValueShape{ValType::I32, 2};
    case T::Func: {
      const ir::FuncType& func = storage_.func_types()[node.as_func()];
      return func.convention == ir::CallingConvention::C
                 ? ValueShape{ValType::I32, 1}
                 : ValueShape{ValType::I32, 2};
    }
    case T::Ref:
    case T::MutRef: {
      const ir::TypeIdx pointee = storage_.ref_types()[node.as_ref()].pointee;
      if (storage_.types()[pointee].tag == T::Slice) {
        return ValueShape{ValType::I32, 2};
      }
      return ValueShape{ValType::I32, 1};
    }
    // An aggregate value rides as the address of its words in memory:
    // the frame slot a result owns, or the pointer a parameter borrowed.
    case T::Struct:
    case T::Tuple:
    case T::Enum:
    case T::Array: return ValueShape{ValType::I32, 1};
    default: return std::nullopt;
  }
}

bool Emitter::argument_is_zero_sized(
    const std::vector<ir::TypeIdx>& param_types,
    u32 position) const {
  if (position >= param_types.size()) {
    return false;
  }
  const std::optional<ValueShape> shape = shape_of(param_types[position]);
  return shape.has_value() && shape->words == 0;
}

std::optional<ValueShape> Emitter::shape_of_definition(
    const ir::Instruction& instr) const {
  // An address is a word whatever the destination names: an `Alloca`
  // names the element it reserves, a `GetElementPtr` the field or
  // element it points at, and an `EnumFieldAddr` a variant payload,
  // while all three hand out an address.
  if (instr.op == ir::Opcode::Alloca || instr.op == ir::Opcode::GetElementPtr ||
      instr.op == ir::Opcode::EnumFieldAddr) {
    return ValueShape{ValType::I32, 1};
  }
  // A move aliases its operand, and an ownership marker's operand is
  // the place's address: the local follows what the operand holds, not
  // the type the destination names.
  if (instr.op == ir::Opcode::Move && !instr.operands.empty()) {
    const ir::Operand& operand = storage_.operands()[instr.operands.head()];
    if (operand.is<ir::RegisterIdx>()) {
      const ValueShape source = reg_shape_[operand.as_register().idx];
      if (source.words != 0) {
        return source;
      }
    }
  }
  if (!instr.dst.is_valid()) {
    return ValueShape{ValType::I32, 0};
  }
  return shape_of(storage_.registers()[instr.dst].type);
}

u32 Emitter::allocate_local(ValType type) {
  const u32 index = param_words_ + static_cast<u32>(locals_.size());
  locals_.push_back(type);
  return index;
}

u32 Emitter::allocate_words(ValueShape shape) {
  u32 base = NO_LOCAL;
  for (u32 word = 0; word < shape.words; ++word) {
    const u32 local = allocate_local(shape.type);
    if (word == 0) {
      base = local;
    }
  }
  return base;
}

void Emitter::begin_body(u32 param_words) {
  param_words_ = param_words;
  body_ = BinaryWriter{};
  locals_.clear();
}

void Emitter::finish_body(u32 function) {
  FuncBody body;
  body.locals = std::move(locals_);
  body.code = std::move(body_);
  builder_.set_body(function, std::move(body));
}

Emitter::EmitResult Emitter::emit_function(ir::FunctionIdx index) {
  const ir::Function& function = storage_.functions()[index];

  const std::optional<ValueShape> result = shape_of(function.meta.return_type);
  if (!result.has_value()) {
    return unsupported(
        diag::Span{},
        ir::type_to_str(storage_.types()[function.meta.return_type].tag));
  }
  sret_ = is_aggregate_tag(storage_.types()[function.meta.return_type].tag) &&
          result->words == 1;
  std::vector<ValType> params;
  u32 param_words = 0;
  if (sret_) {
    // The caller brings the storage for the result as a leading pointer.
    params.push_back(ValType::I32);
    ++param_words;
  }
  for (const ir::TypeIdx param : function.meta.param_types) {
    const std::optional<ValueShape> shape = shape_of(param);
    if (!shape.has_value()) {
      return unsupported(diag::Span{},
                         ir::type_to_str(storage_.types()[param].tag));
    }
    params.insert(params.end(), shape->words, shape->type);
    param_words += shape->words;
  }
  std::vector<ValType> results;
  if (!sret_) {
    results.assign(result->words, result->type);
  }

  const u32 type = builder_.add_type(FuncType{params, results});
  const u32 wasm = builder_.add_function(type);
  // The index was assigned when the roots were chosen, so a forward call
  // already knows it; adding in order is what keeps the two equal.
  DCHECK_EQ(wasm, function_index_[index.idx]);

  begin_body(param_words);
  if (build_locals(function).is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  stack_need_ += frame_bytes_;

  // The shadow stack pointer is restored on every return, so a loop that
  // allocates does not walk the stack up.
  global_get(GLOBAL_SP);
  local_set(frame_local_);
  // The frame's own slots sit above the saved pointer; the shadow stack
  // moves past them once, and a return restores it.
  local_get(frame_local_);
  i32_const(static_cast<i32>(frame_bytes_));
  op(OP_I32_ADD);
  // Past the reserve the frame lands on the heap, which is how a deep
  // recursion used to overwrite a live buffer and keep running. The
  // bound is a panic rather than that corruption.
  local_set(scratch0_);
  guard_stack_end(scratch0_);
  local_get(scratch0_);
  global_set(GLOBAL_SP);
  set_state(0);
  if (emit_dispatch().is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  finish_body(wasm);
  return base::make_ok();
}

Emitter::EmitResult Emitter::build_locals(const ir::Function& function) {
  reg_base_.assign(storage_.registers().size(), NO_LOCAL);
  reg_shape_.assign(storage_.registers().size(), ValueShape{});
  reg_slot_.assign(storage_.registers().size(), NO_LOCAL);
  frame_bytes_ = 0;
  alloca_elem_.assign(storage_.registers().size(), ir::TypeIdx::invalid());
  blocks_.clear();
  blocks_.reserve(function.blocks.size());
  for (const ir::BlockIdx block : function.blocks) {
    blocks_.push_back(block);
  }
  block_case_.assign(storage_.blocks().size(), NO_LOCAL);
  for (u32 case_index = 0; case_index < blocks_.size(); ++case_index) {
    block_case_[blocks_[case_index].idx] = case_index;
  }

  frame_local_ = allocate_local(ValType::I32);
  state_local_ = allocate_local(ValType::I32);
  scratch0_ = allocate_local(ValType::I32);
  scratch1_ = allocate_local(ValType::I32);
  scratch_wide_ = allocate_local(ValType::I64);
  scratch_wide2_ = allocate_local(ValType::I64);

  // The entry block's parameters are the function's parameters; the wasm
  // parameters are already locals 0..param_words-1, so those registers
  // share them instead of taking fresh slots.
  const ir::Block& entry = storage_.blocks()[function.blocks.head()];
  u32 word = sret_ ? 1 : 0;
  u32 param = 0;
  for (const ir::TypeIdx type : function.meta.param_types) {
    if (param >= entry.block_params.size()) {
      return unsupported(diag::Span{}, "function parameters");
    }
    const std::optional<ValueShape> shape = shape_of(type);
    DCHECK(shape.has_value());
    const ir::RegisterIdx reg =
        storage_.block_params()[entry.block_params[param]].reg;
    reg_base_[reg.idx] = word;
    reg_shape_[reg.idx] = *shape;
    word += shape->words;
    ++param;
  }
  if (word != param_words_) {
    return unsupported(diag::Span{}, "function parameters");
  }

  for (const ir::BlockIdx block_index : blocks_) {
    if (block_index.idx == function.blocks.head().idx) {
      continue;
    }
    const ir::Block& block = storage_.blocks()[block_index];
    for (const ir::BlockParamIdx param_index : block.block_params) {
      const ir::BlockParam& block_param = storage_.block_params()[param_index];
      const std::optional<ValueShape> shape = shape_of(block_param.type);
      if (!shape.has_value()) {
        return unsupported(
            diag::Span{},
            ir::type_to_str(storage_.types()[block_param.type].tag));
      }
      reg_shape_[block_param.reg.idx] = *shape;
      reg_base_[block_param.reg.idx] = NO_LOCAL;
      for (u32 word_index = 0; word_index < shape->words; ++word_index) {
        const u32 local = allocate_local(shape->type);
        if (word_index == 0) {
          reg_base_[block_param.reg.idx] = local;
        }
      }
    }
  }

  if (allocate_register_locals().is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }

  // An aggregate produced by a call or a load owns a slot the frame
  // reserves here; the def writes its address into the register and the
  // words through it. Reserving at entry, not at the def, is what keeps
  // a loop from walking the shadow stack up.
  for (const ir::BlockIdx block_index : blocks_) {
    const ir::Block& block = storage_.blocks()[block_index];
    for (const ir::InstructionIdx instr_index : block.instrs) {
      const ir::Instruction& instr = storage_.instrs()[instr_index];
      if (!instr.dst.is_valid() || reg_slot_[instr.dst.idx] != NO_LOCAL) {
        continue;
      }
      if (!needs_slot(instr)) {
        continue;
      }
      const ir::TypeIdx type = storage_.registers()[instr.dst].type;
      const ir::TypeLayout layout = storage_.layout_of(type, target_.width);
      frame_bytes_ = static_cast<u32>(
          ir::align_up(frame_bytes_, layout.align == 0 ? 1 : layout.align));
      reg_slot_[instr.dst.idx] = frame_bytes_;
      frame_bytes_ += static_cast<u32>(layout.size);
    }
  }
  // A constant-count alloca is frame storage the same way. Reserving it
  // here keeps a loop body's binding from walking the shadow stack up
  // one slot per iteration, which is what let a long loop run the frame
  // past the stack reserve and into the heap. A variable count keeps
  // the dynamic bump, since its size is not known until the program
  // runs.
  for (const ir::BlockIdx block_index : blocks_) {
    const ir::Block& block = storage_.blocks()[block_index];
    for (const ir::InstructionIdx instr_index : block.instrs) {
      const ir::Instruction& instr = storage_.instrs()[instr_index];
      if (instr.op != ir::Opcode::Alloca || !instr.dst.is_valid() ||
          reg_slot_[instr.dst.idx] != NO_LOCAL || instr.operands.empty()) {
        continue;
      }
      const ir::Operand& count = storage_.operands()[instr.operands.head()];
      if (!count.is<ir::ImmutableIdx>()) {
        continue;
      }
      const ir::Immutable& imm = storage_.immutables()[count.as_immutable()];
      const ir::TypeTag tag = storage_.types()[imm.type.idx].tag;
      if (!ir::is_integer_type(tag)) {
        continue;
      }
      const u64 elements = imm.as_u64_integer(tag);
      const ir::TypeIdx type = storage_.registers()[instr.dst].type;
      const ir::TypeLayout layout = storage_.layout_of(type, target_.width);
      const u64 bytes = layout.size * elements;
      if (bytes > 0x7fffffff) {
        continue;
      }
      const u32 align = layout.align == 0 ? 1 : static_cast<u32>(layout.align);
      frame_bytes_ = static_cast<u32>(ir::align_up(frame_bytes_, align));
      reg_slot_[instr.dst.idx] = frame_bytes_;
      frame_bytes_ += static_cast<u32>(bytes);
    }
  }
  // A wasm function declares all of its locals at once, and the engines
  // cap that count (V8 refuses more than 50000). The pool keeps the count
  // near the values a block holds at once rather than the values the
  // function names, but a block that itself names more values than the
  // cap allows still reaches it; the module would then not parse. Report
  // the function rather than write it.
  if (locals_.size() > LOCAL_LIMIT) {
    const ir::Block& entry = storage_.blocks()[function.blocks.head()];
    return unsupported(
        entry.instrs.empty() ? diag::Span{} : span_of(entry.instrs.head()),
        "a function with more than 50000 locals");
  }
  frame_bytes_ = static_cast<u32>(ir::align_up(frame_bytes_, 16));
  return base::make_ok();
}

void Emitter::collect_reads(ir::InstructionIdx instr_idx,
                            const ir::Instruction& instr,
                            std::vector<ir::RegisterIdx>& out) const {
  out.clear();
  for (const ir::OperandIdx operand_index : instr.operands) {
    const ir::Operand& operand = storage_.operands()[operand_index];
    if (operand.is<ir::RegisterIdx>()) {
      out.push_back(operand.as_register());
    }
  }
  if (const overlay::Entry* entry = overlay_entry(instr_idx);
      entry != nullptr && entry->operand.is_valid()) {
    const ir::Operand& operand = storage_.operands()[entry->operand];
    if (operand.is<ir::RegisterIdx>()) {
      out.push_back(operand.as_register());
    }
  }
}

void Emitter::mark_dedicated_registers() {
  reg_dedicated_.assign(storage_.registers().size(), 0);
  const u32 registers = static_cast<u32>(storage_.registers().size());
  std::vector<u32> definer(registers, NO_LOCAL);
  std::vector<ir::RegisterIdx> reads;
  for (const ir::BlockIdx block_index : blocks_) {
    const ir::Block& block = storage_.blocks()[block_index];
    const u32 defining_case = block_case_[block_index.idx];
    for (const ir::InstructionIdx instr_index : block.instrs) {
      const ir::Instruction& instr = storage_.instrs()[instr_index];
      if (instr.dst.is_valid()) {
        definer[instr.dst.idx] = defining_case;
      }
      collect_reads(instr_index, instr, reads);
      for (const ir::RegisterIdx reg : reads) {
        if (definer[reg.idx] != defining_case) {
          reg_dedicated_[reg.idx] = 1;
        }
      }
    }
  }
}

Emitter::EmitResult Emitter::allocate_register_locals() {
  mark_dedicated_registers();
  const u32 registers = static_cast<u32>(storage_.registers().size());
  // Where in the block being walked each register is last read; a read
  // list keeps the reset to the registers the block actually names.
  std::vector<u32> last_read(registers, NO_LOCAL);
  std::vector<u32> touched;
  std::vector<ir::RegisterIdx> reads;
  pool_.clear();
  for (const ir::BlockIdx block_index : blocks_) {
    const ir::Block& block = storage_.blocks()[block_index];
    for (PooledLocal& entry : pool_) {
      entry.held = false;
    }
    u32 position = 0;
    for (const ir::InstructionIdx instr_index : block.instrs) {
      collect_reads(instr_index, storage_.instrs()[instr_index], reads);
      for (const ir::RegisterIdx reg : reads) {
        if (last_read[reg.idx] == NO_LOCAL) {
          touched.push_back(reg.idx);
        }
        last_read[reg.idx] = position;
      }
      ++position;
    }
    position = 0;
    for (const ir::InstructionIdx instr_index : block.instrs) {
      const ir::Instruction& instr = storage_.instrs()[instr_index];
      if (!instr.dst.is_valid()) {
        ++position;
        continue;
      }
      const u32 reg = instr.dst.idx;
      if (reg_base_[reg] != NO_LOCAL) {
        ++position;
        continue;
      }
      const std::optional<ValueShape> shape = shape_of_definition(instr);
      if (!shape.has_value()) {
        const ir::TypeIdx type = storage_.registers()[reg].type;
        return unsupported(span_of(instr_index),
                           ir::type_to_str(storage_.types()[type].tag));
      }
      reg_shape_[reg] = *shape;
      if (shape->words != 0) {
        // A register nothing in its block reads is dead the moment it is
        // defined, so its run is as short as any def's.
        const u32 read_at = last_read[reg];
        const u32 dead_after = read_at == NO_LOCAL ? position : read_at;
        u32 base = NO_LOCAL;
        if (reg_dedicated_[reg] == 0) {
          for (PooledLocal& entry : pool_) {
            if (entry.type != shape->type || entry.words != shape->words) {
              continue;
            }
            if (entry.held && entry.last_read >= position) {
              continue;
            }
            entry.held = true;
            entry.last_read = dead_after;
            base = entry.base;
            break;
          }
        }
        if (base == NO_LOCAL) {
          base = allocate_words(*shape);
          if (reg_dedicated_[reg] == 0) {
            pool_.push_back(
                PooledLocal{shape->type, shape->words, base, dead_after, true});
          }
        }
        reg_base_[reg] = base;
      }
      ++position;
    }
    for (const u32 touched_reg : touched) {
      last_read[touched_reg] = NO_LOCAL;
    }
    touched.clear();
  }
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_dispatch() {
  const u32 cases = static_cast<u32>(blocks_.size());
  DCHECK(cases > 0);
  loop_void();
  for (u32 i = 0; i < cases; ++i) {
    block_void();
  }
  local_get(state_local_);
  op(OP_BR_TABLE);
  body_.u32_leb(cases);
  for (u32 i = 0; i < cases; ++i) {
    body_.u32_leb(i);
  }
  body_.u32_leb(cases - 1);
  for (u32 k = 0; k < cases; ++k) {
    end_op();  // Closes case k; its body follows, inside the outer cases.
    dispatch_depth_ = cases - 1 - k;
    if (emit_block(blocks_[k]).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
  end_op();  // Closes the dispatch loop.
  op(OP_UNREACHABLE);
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_block(ir::BlockIdx block_index) {
  const ir::Block& block = storage_.blocks()[block_index];
  for (const ir::InstructionIdx instr_index : block.instrs) {
    current_span_ = span_of(instr_index);
    const ir::Instruction& instr = storage_.instrs()[instr_index];
    if (emit_instruction(instr_index, instr).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
#if BUILD_FLAG(IS_DEBUG)
  DCHECK(block.instrs.empty() ||
         ir::is_terminator(
             storage_.instrs()[block.instrs[block.instrs.size() - 1]].op));
#endif
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_instruction(ir::InstructionIdx instr_idx,
                                              const ir::Instruction& instr) {
  using O = ir::Opcode;
  switch (instr.op) {
    case O::Noop: return base::make_ok();

    case O::IntAdd:
    case O::IntSub:
    case O::IntMul:
    case O::IntAddWrap:
    case O::IntSubWrap:
    case O::IntMulWrap:
    case O::IntDiv:
    case O::UintDiv:
    case O::IntRem:
    case O::UintRem:
    case O::FAdd:
    case O::FSub:
    case O::FMul:
    case O::FDiv:
    case O::FNeg:
    case O::And:
    case O::Or:
    case O::Xor:
    case O::ShiftLeft:
    case O::ArithmeticShiftRight:
    case O::LogicalShiftRight:
    case O::Not:
    case O::BitReverse:
    case O::Eq:
    case O::Ne:
    case O::Le:
    case O::Lt:
    case O::Ge:
    case O::Gt:
    case O::TypeCast:
    case O::TypeSizeOf:
    case O::TypeAlignOf:
    case O::Select:
    case O::Move:
    case O::Borrow:
    case O::Drop:
    case O::FunctionPointer: return emit_compute(instr_idx, instr);

    case O::Alloca:
    case O::Load:
    case O::Store:
    case O::Memcopy:
    case O::Memset:
    case O::GetElementPtr:
    case O::ElemOffset:
    case O::EnumTagLoad:
    case O::EnumTagSet:
    case O::EnumFieldAddr:
    case O::ParametricDrop:
    case O::ExtractValue:
    case O::InsertValue: return emit_memory(instr);

    case O::Br:
    case O::CondBr:
    case O::Switch:
    case O::Call:
    case O::Ret:
    case O::Unreachable: return emit_control(instr);

    default: return unsupported(current_span_, ir::opcode_to_str(instr.op));
  }
}

Emitter::EmitResult Emitter::emit_control(const ir::Instruction& instr) {
  using O = ir::Opcode;
  switch (instr.op) {
    case O::Br: return emit_br(instr);
    case O::CondBr: return emit_cond_br(instr);
    case O::Switch: return emit_switch(instr);
    case O::Call: return emit_call(instr);
    case O::Ret: return emit_ret(instr);
    case O::Unreachable: op(OP_UNREACHABLE); return base::make_ok();
    default: return unsupported(current_span_, ir::opcode_to_str(instr.op));
  }
}

u32 Emitter::case_of(ir::BlockIdx block) const {
  const u32 case_index = block_case_[block.idx];
  DCHECK(case_index != NO_LOCAL);
  return case_index;
}

void Emitter::set_state(u32 block) {
  i32_const(static_cast<i32>(block));
  local_set(state_local_);
}

Emitter::EmitResult Emitter::branch_to(ir::BlockIdx target,
                                       ir::OperandIdxRange args) {
  const ir::Block& target_block = storage_.blocks()[target];
  if (args.size() != target_block.block_params.size()) {
    return unsupported(current_span_, "block parameters");
  }
  for (u32 position = 0; position < target_block.block_params.size();
       ++position) {
    const ir::BlockParam& param =
        storage_.block_params()[target_block.block_params[position]];
    const ir::Operand& arg = storage_.operands()[args[position]];
    const ValueShape shape = reg_shape_[param.reg.idx];
    for (u32 word = 0; word < shape.words; ++word) {
      if (push_word(arg, word, shape.type).is_err()) {
        return base::make_err(codegen::EmitError::Unsupported);
      }
      local_set(reg_base_[param.reg.idx] + word);
    }
  }
  set_state(case_of(target));
  br(dispatch_depth_);
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_br(const ir::Instruction& instr) {
  const ir::OperandIdxRange ops = instr.operands;
  DCHECK(!ops.empty());
  const ir::BlockIdx target = storage_.operands()[ops.head()].as_block();
  return branch_to(target, ir::OperandIdxRange{ops.head() + 1, ops.size() - 1});
}

Emitter::EmitResult Emitter::emit_cond_br(const ir::Instruction& instr) {
  const ir::OperandIdxRange ops = instr.operands;
  DCHECK_EQ(ops.size(), 3u);
  const ir::Operand& cond = storage_.operands()[ops.head()];
  const ir::BlockIdx yes = storage_.operands()[ops.head() + 1].as_block();
  const ir::BlockIdx no = storage_.operands()[ops.head() + 2].as_block();
  if (push_word(cond, 0, ValType::I32).is_err()) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  if_void();
  set_state(case_of(yes));
  else_op();
  set_state(case_of(no));
  end_op();
  br(dispatch_depth_);
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_switch(const ir::Instruction& instr) {
  const ir::OperandIdxRange ops = instr.operands;
  DCHECK(ops.size() >= 2);

  const ir::Operand& value = storage_.operands()[ops.head()];
  const ir::TypeTag tag = storage_.types()[value.type].tag;
  const bool wide = tag == ir::TypeTag::I64 || tag == ir::TypeTag::U64 ||
                    (target_.width == ir::PointerWidth::W64 &&
                     (tag == ir::TypeTag::Isize || tag == ir::TypeTag::Usize));
  const ir::BlockIdx fallback = storage_.operands()[ops.head() + 1].as_block();
  set_state(case_of(fallback));

  for (u32 index = 2; index + 1 < ops.size(); index += 2) {
    const ir::Operand& case_value = storage_.operands()[ops.head() + index];
    const ir::BlockIdx target =
        storage_.operands()[ops.head() + index + 1].as_block();
    DCHECK(case_value.is<ir::ImmutableIdx>());
    const ir::Immutable& immutable =
        storage_.immutables()[case_value.as_immutable()];
    const ir::TypeTag case_tag = storage_.types()[immutable.type].tag;
    const u64 raw = immutable.as_u64_integer(case_tag);

    // state = value == case ? target : state, folded through the operand
    // stack's select so no branch nests.
    i32_const(static_cast<i32>(case_of(target)));
    local_get(state_local_);
    if (wide) {
      i64_const(static_cast<i64>(raw));
      if (push_word(value, 0, ValType::I64).is_err()) {
        return base::make_err(codegen::EmitError::Unsupported);
      }
      op(OP_I64_EQ);
    } else {
      i32_const(static_cast<i32>(raw));
      if (push_word(value, 0, ValType::I32).is_err()) {
        return base::make_err(codegen::EmitError::Unsupported);
      }
      op(OP_I32_EQ);
    }
    op(OP_SELECT);
    local_set(state_local_);
  }
  br(dispatch_depth_);
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_call(const ir::Instruction& instr) {
  const ir::OperandIdxRange ops = instr.operands;
  DCHECK(!ops.empty());
  const ir::Operand& callee = storage_.operands()[ops.head()];
  if (callee.is<ir::RegisterIdx>()) {
    return emit_indirect_call(instr, callee);
  }
  if (!callee.is<ir::FunctionIdx>() && !callee.is<ir::ExternalFunctionIdx>()) {
    return unsupported(current_span_, "this call");
  }

  u32 callee_index = NO_LOCAL;
  if (callee.is<ir::FunctionIdx>()) {
    callee_index = function_index_[callee.as_function().idx];
    DCHECK(callee_index != NO_LOCAL);
  } else {
    const u32 extern_index = callee.as_external_function().idx;
    const ir::ExternalFunction& external =
        storage_.external_functions()[callee.as_external_function()];
    const std::string_view name = strings_->get(external.meta.name);
    if (extern_index < extern_imports_.size() &&
        extern_imports_[extern_index] != NO_LOCAL) {
      callee_index = extern_imports_[extern_index];
    } else {
      return unsupported(current_span_, name);
    }
  }

  const bool aggregate_result =
      callee.is<ir::FunctionIdx>() &&
      is_aggregate_tag(storage_
                           .types()[storage_.functions()[callee.as_function()]
                                        .meta.return_type]
                           .tag);
  u32 slot = NO_LOCAL;
  if (aggregate_result) {
    DCHECK(instr.dst.is_valid());
    slot = reg_slot_[instr.dst.idx];
    DCHECK(slot != NO_LOCAL);
    // The result's storage leads the arguments, the way the callee's
    // signature declares it.
    local_get(frame_local_);
    i32_const(static_cast<i32>(slot));
    op(OP_I32_ADD);
  }

  // The callee's parameters say which arguments take words: a
  // zero-sized one carries a placeholder operand, and pushing it would
  // leave the call a word deep and shift whatever reads next.
  std::vector<ir::TypeIdx> param_types;
  if (callee.is<ir::FunctionIdx>()) {
    for (const ir::TypeIdx param :
         storage_.functions()[callee.as_function()].meta.param_types) {
      param_types.push_back(param);
    }
  } else {
    for (const ir::TypeIdx param :
         storage_.external_functions()[callee.as_external_function()]
             .meta.param_types) {
      param_types.push_back(param);
    }
  }
  for (u32 index = 1; index < ops.size(); ++index) {
    if (argument_is_zero_sized(param_types, index - 1)) {
      continue;
    }
    if (push_operand(storage_.operands()[ops.head() + index]).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
  call(callee_index);

  if (aggregate_result) {
    local_get(frame_local_);
    i32_const(static_cast<i32>(slot));
    op(OP_I32_ADD);
    local_set(reg_base_[instr.dst.idx]);
  } else if (instr.dst.is_valid() && reg_shape_[instr.dst.idx].words > 0) {
    pop_words(reg_base_[instr.dst.idx], reg_shape_[instr.dst.idx].words);
  }
  return base::make_ok();
}

// A call through a function value: the value is {code, env}, the callee
// takes the environment first, and the code word is the table slot an
// indirect call names.
Emitter::EmitResult Emitter::emit_indirect_call(const ir::Instruction& instr,
                                                const ir::Operand& callee) {
  const ir::OperandIdxRange ops = instr.operands;
  const ir::RegisterIdx closure = callee.as_register();
  const ir::TypeIdx closure_type = storage_.registers()[closure].type;
  const ir::TypeTag closure_tag = storage_.types()[closure_type].tag;
  if (closure_tag != ir::TypeTag::Func) {
    return unsupported(current_span_, "a call through this value");
  }
  const ir::FuncType& signature =
      storage_.func_types()[storage_.types()[closure_type].as_func()];

  std::vector<ValType> params;
  std::vector<ValType> results;
  const std::optional<ValueShape> result = shape_of(signature.ret);
  if (!result.has_value()) {
    return unsupported(current_span_, "this call's result");
  }
  const bool aggregate_result =
      is_aggregate_tag(storage_.types()[signature.ret].tag);
  if (aggregate_result) {
    params.push_back(ValType::I32);
  }
  const bool c_convention = signature.convention == ir::CallingConvention::C;
  if (!c_convention) {
    params.push_back(ValType::I32);  // The environment.
  }
  std::vector<ir::TypeIdx> param_types;
  for (const ir::TypeIdx param : signature.params) {
    const std::optional<ValueShape> shape = shape_of(param);
    if (!shape.has_value()) {
      return unsupported(current_span_, "this call's parameters");
    }
    param_types.push_back(param);
    params.insert(params.end(), shape->words, shape->type);
  }
  if (!aggregate_result) {
    results.assign(result->words, result->type);
  }
  const u32 type = builder_.add_type(FuncType{params, results});

  u32 slot = NO_LOCAL;
  if (aggregate_result) {
    if (!instr.dst.is_valid()) {
      return unsupported(current_span_, "this call's result");
    }
    slot = reg_slot_[instr.dst.idx];
    DCHECK(slot != NO_LOCAL);
    local_get(frame_local_);
    i32_const(static_cast<i32>(slot));
    op(OP_I32_ADD);
  }
  if (!c_convention) {
    local_get(reg_base_[closure.idx] + 1);  // The environment.
  }
  for (u32 index = 1; index < ops.size(); ++index) {
    if (argument_is_zero_sized(param_types, index - 1)) {
      continue;
    }
    if (push_operand(storage_.operands()[ops.head() + index]).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
  local_get(reg_base_[closure.idx]);  // The table slot.
  op(OP_CALL_INDIRECT);
  body_.u32_leb(type);
  body_.u32_leb(0);

  if (aggregate_result) {
    local_get(frame_local_);
    i32_const(static_cast<i32>(slot));
    op(OP_I32_ADD);
    local_set(reg_base_[instr.dst.idx]);
  } else if (instr.dst.is_valid() && reg_shape_[instr.dst.idx].words > 0) {
    pop_words(reg_base_[instr.dst.idx], reg_shape_[instr.dst.idx].words);
  }
  return base::make_ok();
}

Emitter::EmitResult Emitter::emit_ret(const ir::Instruction& instr) {
  const ir::OperandIdxRange ops = instr.operands;
  DCHECK(ops.size() <= 1);
  // The frame slot holds the stack pointer the function started with, so
  // an allocation in a loop does not walk the stack up across returns.
  local_get(frame_local_);
  global_set(GLOBAL_SP);
  if (sret_ && !ops.empty()) {
    // The result goes to the caller's storage, which is the leading
    // parameter. The frame is already restored; the copy reads the
    // value's own slot, which the caller's frame also holds.
    const ir::Operand& value = storage_.operands()[ops.head()];
    const u32 size =
        static_cast<u32>(storage_.layout_of(value.type, target_.width).size);
    local_get(0);
    if (push_word(value, 0, ValType::I32).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
    i32_const(static_cast<i32>(size));
    body_.bytes(MEMORY_COPY);
    op(OP_RETURN);
    return base::make_ok();
  }
  if (!ops.empty()) {
    if (push_operand(storage_.operands()[ops.head()]).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
  op(OP_RETURN);
  return base::make_ok();
}

Emitter::EmitResult Emitter::push_operand(const ir::Operand& operand) {
  const std::optional<ValueShape> shape = shape_of(operand.type);
  if (!shape.has_value()) {
    return unsupported(current_span_,
                       ir::type_to_str(storage_.types()[operand.type].tag));
  }
  for (u32 word = 0; word < shape->words; ++word) {
    if (push_word(operand, word, shape->type).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }
  return base::make_ok();
}

Emitter::EmitResult Emitter::push_word(const ir::Operand& operand,
                                       u32 word,
                                       ValType type) {
  (void)type;
  using Payload = ir::Operand::Payload;
  switch (operand.tag()) {
    case Payload::TagOf<ir::RegisterIdx>: {
      const u32 base = reg_base_[operand.as_register().idx];
      if (base == NO_LOCAL) {
        return unsupported(current_span_, "an undefined value");
      }
      local_get(base + word);
      return base::make_ok();
    }
    case Payload::TagOf<ir::ImmutableIdx>:
      return push_immutable(storage_.immutables()[operand.as_immutable()],
                            word);
    case Payload::TagOf<ir::FunctionIdx>: {
      // The table slot the body lives at; an indirect call names it.
      const u32 wasm = function_index_[operand.as_function().idx];
      if (wasm == NO_LOCAL) {
        return unsupported(current_span_, "this function value");
      }
      i32_const(static_cast<i32>(wasm));
      return base::make_ok();
    }
    default: return unsupported(current_span_, "this operand");
  }
}

Emitter::EmitResult Emitter::push_immutable(const ir::Immutable& immutable,
                                            u32 word) {
  const ir::TypeTag tag = storage_.types()[immutable.type].tag;
  if (ir::is_integer_type(tag)) {
    const u64 raw = immutable.as_u64_integer(tag);
    if (word == 0 &&
        (tag == ir::TypeTag::I64 || tag == ir::TypeTag::U64 ||
         (target_.width == ir::PointerWidth::W64 &&
          (tag == ir::TypeTag::Isize || tag == ir::TypeTag::Usize)))) {
      i64_const(static_cast<i64>(raw));
    } else {
      i32_const(static_cast<i32>(static_cast<u32>(raw)));
    }
    return base::make_ok();
  }
  if (ir::is_float_type(tag)) {
    if (tag == ir::TypeTag::F32) {
      f32_const(static_cast<f32>(immutable.as_f64_fp(tag)));
    } else {
      f64_const(immutable.as_f64_fp(tag));
    }
    return base::make_ok();
  }
  if (tag == ir::TypeTag::Str) {
    const std::string_view text = string_text(immutable.data.str_id_value);
    if (word == 0) {
      i32_const(static_cast<i32>(data_for(immutable.data.str_id_value)));
      return base::make_ok();
    }
    i32_const(static_cast<i32>(text.size()));
    return base::make_ok();
  }
  if (is_thin_pointer(tag)) {
    i32_const(static_cast<i32>(static_cast<u32>(immutable.data.ptr)));
    return base::make_ok();
  }
  return unsupported(current_span_, ir::type_to_str(tag));
}

Emitter::EmitResult Emitter::copy_operand(const ir::Operand& operand,
                                          u32 dst_base,
                                          ValueShape shape) {
  for (u32 word = 0; word < shape.words; ++word) {
    if (push_word(operand, word, shape.type).is_err()) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
    local_set(dst_base + word);
  }
  return base::make_ok();
}

void Emitter::pop_words(u32 base, u32 words) {
  for (u32 word = words; word > 0; --word) {
    local_set(base + word - 1);
  }
}

void Emitter::copy_locals(u32 src_base, u32 dst_base, u32 words) {
  for (u32 word = 0; word < words; ++word) {
    local_get(src_base + word);
    local_set(dst_base + word);
  }
}

std::string_view Emitter::string_text(str::StringPoolId id) const {
  return strings_->get(id);
}

u32 Emitter::data_for(std::string_view text) {
  const u32 offset = data_end_;
  builder_.add_data(std::span<const u8>(
      reinterpret_cast<const u8*>(text.data()), text.size()));
  data_end_ = offset + static_cast<u32>(text.size());
  return offset;
}

u32 Emitter::data_for(str::StringPoolId id) {
  const u32 handle = ir::handle_value(id);
  const auto found = string_data_.find(handle);
  if (found != string_data_.end()) {
    return found->second;
  }
  const u32 offset = data_for(string_text(id));
  string_data_.emplace(handle, offset);
  return offset;
}

u32 Emitter::newline_offset() {
  if (newline_ == NO_LOCAL) {
    newline_ = data_for("\n");
  }
  return newline_;
}

void Emitter::add_memory_and_globals() {
  scratch_ = static_cast<u32>(ir::align_up(data_end_, SCRATCH_BYTES));
  stack_base_ = scratch_ + SCRATCH_BYTES;
  // A chain visits each function once unless it recurses, so the frames
  // the program declares sum to a reserve no acyclic chain outgrows.
  const u64 need = ir::align_up(stack_need_, 16);
  stack_reserve_ = static_cast<u32>(std::min<u64>(
      std::max<u64>(need, STACK_RESERVE_FLOOR), STACK_RESERVE_LIMIT));
  heap_base_ = stack_base_ + stack_reserve_;
  // One page of heap beyond the cursor keeps the first small allocation
  // from having to grow the memory at all.
  const u32 pages = (heap_base_ + PAGE_BYTES) / PAGE_BYTES;
  builder_.set_memory(pages == 0 ? 1 : pages);
  builder_.add_global(ValType::I32, true, static_cast<i32>(stack_base_));
  builder_.add_global(ValType::I32, true, static_cast<i32>(heap_base_));
  const u32 limit =
      builder_.add_global(ValType::I32, false, static_cast<i32>(heap_base_));
  DCHECK_EQ(limit, GLOBAL_STACK_LIMIT);
  if (p2_) {
    // The stream handles the entry gathers before the program runs.
    builder_.add_global(ValType::I32, true, static_cast<i32>(-1));
    builder_.add_global(ValType::I32, true, static_cast<i32>(-1));
    builder_.add_global(ValType::I32, true, static_cast<i32>(-1));
  }
}

// The runtime the program's `alcy_*` declarations resolve to, written
// directly: a retry loop around `fd_write`, one call around the wasip2
// stream, and a bump allocator.
void Emitter::emit_runtime_bodies() {
  if (p2_) {
    // alcy_write_all(fd, ptr, len): one blocking write-and-flush through
    // the stream handle the descriptor names. The call writes the whole
    // buffer or reports a stream error, so there is no loop to run.
    begin_body(3);
    const u32 handle = allocate_local(ValType::I32);
    // handle = fd == 2 ? stderr : stdout
    global_get(GLOBAL_STDERR_HANDLE);
    global_get(GLOBAL_STDOUT_HANDLE);
    local_get(0);
    i32_const(2);
    op(OP_I32_EQ);
    op(OP_SELECT);
    local_set(handle);
    local_get(handle);
    local_get(1);
    local_get(2);
    i32_const(static_cast<i32>(scratch_));
    call(SHIM_WRITE);
    // A result discriminant of zero is ok; anything else carries a
    // stream error the runtime cannot name, and the write gives up the
    // way a failed descriptor call does.
    i32_const(static_cast<i32>(scratch_));
    i32_load(body_, 2, 0);
    if_void();
    i32_const(static_cast<i32>(scratch_ + 4));
    i32_load(body_, 2, 0);
    if_void();
    i32_const(static_cast<i32>(scratch_ + 8));
    i32_load(body_, 2, 0);
    call(DROP_ERROR);
    end_op();
    end_op();
    finish_body(WRITE_ALL);
  } else {
    // alcy_write_all(fd, ptr, len)
    begin_body(3);
    const u32 written = allocate_local(ValType::I32);
    const u32 count = allocate_local(ValType::I32);
    i32_const(0);
    local_set(written);
    block_void();
    loop_void();
    local_get(written);
    local_get(2);
    op(OP_I32_GE_U);
    op(OP_BR_IF);  // $done
    body_.u32_leb(1);
    i32_const(static_cast<i32>(scratch_));
    local_get(1);
    local_get(written);
    op(OP_I32_ADD);
    i32_store(body_, 2, 0);
    i32_const(static_cast<i32>(scratch_ + 4));
    local_get(2);
    local_get(written);
    op(OP_I32_SUB);
    i32_store(body_, 2, 0);
    local_get(0);
    i32_const(static_cast<i32>(scratch_));
    i32_const(1);
    i32_const(static_cast<i32>(scratch_ + 8));
    call(FD_WRITE);
    op(OP_BR_IF);  // A nonzero errno ends the loop.
    body_.u32_leb(1);
    i32_const(static_cast<i32>(scratch_ + 8));
    i32_load(body_, 2, 0);
    local_set(count);
    local_get(count);
    i32_const(0);
    op(OP_I32_LE_S);
    op(OP_BR_IF);
    body_.u32_leb(1);
    local_get(written);
    local_get(count);
    op(OP_I32_ADD);
    local_set(written);
    br(0);
    end_op();
    end_op();
    finish_body(WRITE_ALL);
  }
  {
    // alcy_sys_write(fd, ptr, len) -> i64: one write, answering the
    // bytes written or the negated error code.
    begin_body(3);
    const u32 errno_local = allocate_local(ValType::I32);
    if (p2_) {
      const u32 handle = allocate_local(ValType::I32);
      global_get(GLOBAL_STDERR_HANDLE);
      global_get(GLOBAL_STDOUT_HANDLE);
      local_get(0);
      i32_const(2);
      op(OP_I32_EQ);
      op(OP_SELECT);
      local_set(handle);
      local_get(handle);
      local_get(1);
      local_get(2);
      i32_const(static_cast<i32>(scratch_));
      call(SHIM_WRITE);
      // ok: the whole buffer landed. A stream error maps to the
      // runtime's own numbers: closed is 1, a failed operation is 2,
      // and the error handle it carried is dropped.
      i32_const(0);
      local_set(errno_local);
      i32_const(static_cast<i32>(scratch_));
      i32_load(body_, 2, 0);
      if_void();
      i32_const(2);
      i32_const(static_cast<i32>(scratch_ + 4));
      i32_load(body_, 2, 0);
      op(OP_I32_SUB);
      local_set(errno_local);
      i32_const(static_cast<i32>(scratch_ + 4));
      i32_load(body_, 2, 0);
      i32_const(0);
      op(OP_I32_EQ);
      if_void();
      i32_const(static_cast<i32>(scratch_ + 8));
      i32_load(body_, 2, 0);
      call(DROP_ERROR);
      end_op();
      end_op();
      // disc == 0 ? len : -errno_local
      local_get(2);
      i32_const(0);
      local_get(errno_local);
      op(OP_I32_SUB);
      i32_const(static_cast<i32>(scratch_));
      i32_load(body_, 2, 0);
      i32_const(0);
      op(OP_I32_EQ);
      op(OP_SELECT);
      op(OP_I64_EXTEND_I32_S);
      finish_body(SYS_WRITE);
    } else {
      i32_const(static_cast<i32>(scratch_));
      local_get(1);
      i32_store(body_, 2, 0);
      i32_const(static_cast<i32>(scratch_ + 4));
      local_get(2);
      i32_store(body_, 2, 0);
      local_get(0);
      i32_const(static_cast<i32>(scratch_));
      i32_const(1);
      i32_const(static_cast<i32>(scratch_ + 8));
      call(FD_WRITE);
      local_set(errno_local);
      // errno == 0 ? nwritten : -errno, widened to the i64 result.
      i32_const(static_cast<i32>(scratch_ + 8));
      i32_load(body_, 2, 0);
      i32_const(0);
      local_get(errno_local);
      op(OP_I32_SUB);
      local_get(errno_local);
      op(OP_I32_EQZ);
      op(OP_SELECT);
      op(OP_I64_EXTEND_I32_S);
      finish_body(SYS_WRITE);
    }
  }
  {
    // alcy_sys_read(fd, ptr, len) -> i64: one read, answering the bytes
    // read or the negated error code; zero is the end of input.
    begin_body(3);
    const u32 count = allocate_local(ValType::I32);
    if (p2_) {
      const u32 ptr = allocate_local(ValType::I32);
      const u32 read = allocate_local(ValType::I32);
      const u32 index = allocate_local(ValType::I32);
      // A closed stream reads as the end of input, so the default answer
      // is zero bytes and only a failed operation reports.
      i32_const(0);
      local_set(count);
      global_get(GLOBAL_STDIN_HANDLE);
      local_get(2);
      op(OP_I64_EXTEND_I32_S);
      i32_const(static_cast<i32>(scratch_));
      call(SHIM_READ);
      i32_const(static_cast<i32>(scratch_));
      i32_load(body_, 2, 0);
      i32_const(0);
      op(OP_I32_EQ);
      if_void();
      // ok: the host answers a list it allocated through the module's
      // realloc; move the bytes the caller asked for and leave the list
      // block to the bump heap.
      i32_const(static_cast<i32>(scratch_ + 4));
      i32_load(body_, 2, 0);
      local_set(ptr);
      local_get(2);
      i32_const(static_cast<i32>(scratch_ + 8));
      i32_load(body_, 2, 0);
      local_get(2);
      i32_const(static_cast<i32>(scratch_ + 8));
      i32_load(body_, 2, 0);
      op(OP_I32_GT_U);
      op(OP_SELECT);
      local_set(read);
      block_void();
      loop_void();
      local_get(index);
      local_get(read);
      op(OP_I32_GE_U);
      op(OP_BR_IF);  // $done
      body_.u32_leb(1);
      local_get(1);
      local_get(index);
      op(OP_I32_ADD);
      local_get(ptr);
      local_get(index);
      op(OP_I32_ADD);
      i32_load8_u(body_, 0, 0);
      i32_store8(body_, 0, 0);
      local_get(index);
      i32_const(1);
      op(OP_I32_ADD);
      local_set(index);
      br(0);
      end_op();
      end_op();
      local_get(read);
      local_set(count);
      end_op();
      i32_const(static_cast<i32>(scratch_));
      i32_load(body_, 2, 0);
      if_void();
      // A failed operation drops the error handle it carried and
      // reports; a closed stream stays at the zero above.
      i32_const(static_cast<i32>(scratch_ + 4));
      i32_load(body_, 2, 0);
      i32_const(0);
      op(OP_I32_EQ);
      if_void();
      i32_const(static_cast<i32>(scratch_ + 8));
      i32_load(body_, 2, 0);
      call(DROP_ERROR);
      i32_const(-2);
      local_set(count);
      end_op();
      end_op();
      local_get(count);
      op(OP_I64_EXTEND_I32_S);
      finish_body(SYS_READ);
    } else {
      const u32 errno_local = allocate_local(ValType::I32);
      i32_const(static_cast<i32>(scratch_));
      local_get(1);
      i32_store(body_, 2, 0);
      i32_const(static_cast<i32>(scratch_ + 4));
      local_get(2);
      i32_store(body_, 2, 0);
      local_get(0);
      i32_const(static_cast<i32>(scratch_));
      i32_const(1);
      i32_const(static_cast<i32>(scratch_ + 8));
      call(FD_READ);
      local_set(errno_local);
      i32_const(static_cast<i32>(scratch_ + 8));
      i32_load(body_, 2, 0);
      i32_const(0);
      local_get(errno_local);
      op(OP_I32_SUB);
      local_get(errno_local);
      op(OP_I32_EQZ);
      op(OP_SELECT);
      op(OP_I64_EXTEND_I32_S);
      finish_body(SYS_READ);
    }
  }
  {
    // alcy_panic(msg, msg_len, where, where_len): `panic at <site>:
    // <msg>` when the compiler named the site, `panic: <msg>` when it
    // had none (the entry thunk and the allocator's failure).
    begin_body(4);
    i32_const(2);
    i32_const(static_cast<i32>(panic_text_));
    i32_const(5);
    call(WRITE_ALL);
    local_get(3);
    if_void();
    i32_const(2);
    i32_const(static_cast<i32>(at_text_));
    i32_const(4);
    call(WRITE_ALL);
    i32_const(2);
    local_get(2);
    guard_null_len(2);
    call(WRITE_ALL);
    end_op();
    i32_const(2);
    i32_const(static_cast<i32>(colon_text_));
    i32_const(2);
    call(WRITE_ALL);
    i32_const(2);
    local_get(0);
    guard_null_len(0);
    call(WRITE_ALL);
    i32_const(2);
    i32_const(static_cast<i32>(newline_offset()));
    i32_const(1);
    call(WRITE_ALL);
    i32_const(1);
    call(p2_ ? EXIT : PROC_EXIT);
    op(OP_UNREACHABLE);
    finish_body(PANIC);
  }
  {
    // alcy_check_overflow(flag, where, where_len): a set condition
    // prints the overflow message at the site and aborts; a clear one
    // returns so the operation proceeds.
    begin_body(3);
    local_get(0);
    if_void();
    i32_const(static_cast<i32>(overflow_text_));
    i32_const(static_cast<i32>(OVERFLOW_FAILURE.size()));
    local_get(1);
    local_get(2);
    call(PANIC);
    op(OP_UNREACHABLE);
    end_op();
    finish_body(CHECK_OVERFLOW);
  }
  {
    // alcy_check_shift(flag, where, where_len): the count was at or past
    // the width.
    begin_body(3);
    local_get(0);
    if_void();
    i32_const(static_cast<i32>(shift_text_));
    i32_const(static_cast<i32>(SHIFT_FAILURE.size()));
    local_get(1);
    local_get(2);
    call(PANIC);
    op(OP_UNREACHABLE);
    end_op();
    finish_body(CHECK_SHIFT);
  }
  {
    // alcy_alloc(size, align)
    begin_body(2);
    const u32 block = allocate_local(ValType::I32);
    const u32 end = allocate_local(ValType::I32);
    // block = align_up(heap, align)
    global_get(GLOBAL_HEAP);
    local_get(1);
    i32_const(1);
    op(OP_I32_SUB);
    op(OP_I32_ADD);
    i32_const(0);
    local_get(1);
    op(OP_I32_SUB);
    op(OP_I32_AND);
    local_set(block);
    // end = block + max(size, 1)
    local_get(block);
    i32_const(1);
    local_get(0);
    local_get(0);
    op(OP_I32_EQZ);
    op(OP_SELECT);
    op(OP_I32_ADD);
    local_set(end);
    // Grow when the cursor runs past the memory that exists. A failed
    // grow is an abort with a message: the caller writes through the
    // pointer it gets back and does not check it.
    local_get(end);
    op(OP_MEMORY_SIZE);
    body_.byte(0x00);
    i32_const(16);
    op(OP_I32_SHL);
    op(OP_I32_GT_U);
    if_void();
    local_get(end);
    op(OP_MEMORY_SIZE);
    body_.byte(0x00);
    i32_const(16);
    op(OP_I32_SHL);
    op(OP_I32_SUB);
    i32_const(0xFFFF);
    op(OP_I32_ADD);
    i32_const(16);
    op(OP_I32_SHR_U);
    op(OP_MEMORY_GROW);
    body_.byte(0x00);
    i32_const(-1);
    op(OP_I32_EQ);
    if_void();
    i32_const(static_cast<i32>(alloc_failure_));
    i32_const(static_cast<i32>(ALLOC_FAILURE.size()));
    // The allocator has no source position to name.
    i32_const(0);
    i32_const(0);
    call(PANIC);
    op(OP_UNREACHABLE);
    end_op();
    end_op();
    local_get(end);
    global_set(GLOBAL_HEAP);
    local_get(block);
    finish_body(ALLOC);
  }
  {
    // alcy_dealloc(ptr, size, align): the bump allocator frees nothing.
    begin_body(3);
    finish_body(DEALLOC);
  }
  if (p2_) {
    // cabi_realloc(ptr, old_size, align, new_size) -> i32: the
    // canonical ABI's allocator, over the same bump heap the runtime's
    // `alloc` uses. A fresh pointer allocates; a grown one moves the
    // old bytes the bump heap keeps; a zero size frees nothing and
    // answers nothing to point at.
    begin_body(4);
    const u32 moved = allocate_local(ValType::I32);
    const u32 index = allocate_local(ValType::I32);
    i32_const(0);
    local_set(moved);
    local_get(3);
    if_void();
    local_get(0);
    if_void();
    // A fresh allocation: `alloc` rounds the cursor to the alignment
    // and grows the memory when the heap needs the room.
    local_get(3);
    local_get(2);
    call(ALLOC);
    local_set(moved);
    else_op();
    // Grow path: allocate and move the bytes the old block held.
    local_get(3);
    local_get(2);
    call(ALLOC);
    local_set(moved);
    local_get(2);
    local_get(3);
    op(OP_I32_GT_U);
    if_void();
    local_get(3);
    local_set(2);
    end_op();
    i32_const(0);
    local_set(index);
    block_void();
    loop_void();
    local_get(index);
    local_get(2);
    op(OP_I32_GE_U);
    op(OP_BR_IF);  // $done
    body_.u32_leb(1);
    local_get(moved);
    local_get(index);
    op(OP_I32_ADD);
    local_get(0);
    local_get(index);
    op(OP_I32_ADD);
    i32_load8_u(body_, 0, 0);
    i32_store8(body_, 0, 0);
    local_get(index);
    i32_const(1);
    op(OP_I32_ADD);
    local_set(index);
    br(0);
    end_op();
    end_op();
    end_op();
    end_op();
    local_get(moved);
    finish_body(CABI_REALLOC);
  }
}

void Emitter::guard_null_len(u32 ptr_local) {
  // The `(fd, ptr, ...)` operands are already pushed; only the length is
  // pushed here: zero when the pointer is null, the local otherwise.
  i32_const(0);
  local_get(ptr_local + 1);
  local_get(ptr_local);
  op(OP_I32_EQZ);
  op(OP_SELECT);
}

void Emitter::guard_stack_end(u32 end) {
  local_get(end);
  global_get(GLOBAL_STACK_LIMIT);
  op(OP_I32_GT_U);
  if_void();
  i32_const(static_cast<i32>(stack_text_));
  i32_const(static_cast<i32>(STACK_FAILURE.size()));
  i32_const(0);
  i32_const(0);
  call(PANIC);
  op(OP_UNREACHABLE);
  end_op();
}

const overlay::Entry* Emitter::overlay_entry(
    ir::InstructionIdx instr_idx) const {
  if (overlay_ == nullptr || instr_idx.idx >= overlay_->entries.size()) {
    return nullptr;
  }
  const overlay::Entry& entry = overlay_->entries[instr_idx.idx];
  return entry.kind == overlay::Check::None ? nullptr : &entry;
}

void Emitter::emit_check_call(u32 helper, str::StringPoolId site) {
  // The condition is already on the stack; the call takes the site as
  // the `(ptr, len)` the runtime's panic prints.
  const std::string_view where =
      site == str::EMPTY_STRING_ID ? std::string_view{} : string_text(site);
  i32_const(static_cast<i32>(where.empty() ? 0 : data_for(where)));
  i32_const(static_cast<i32>(where.size()));
  call(helper);
}

Emitter::EmitResult Emitter::emit_start() {
  if (!emit_entry_) {
    return base::make_ok();
  }
  const ir::TypeIdx return_type = storage_.functions()[entry_].meta.return_type;
  const ir::TypeTag ret = storage_.types()[return_type].tag;
  // wasip2's entry returns the `run` result the host reads: zero is ok,
  // and a program that means to exit nonzero calls `exit-with-code`
  // before it returns.
  const u32 type = builder_.add_type(FuncType{
      {}, p2_ ? std::vector<ValType>{ValType::I32} : std::vector<ValType>{}});
  start_index_ = builder_.add_function(type);
  begin_body(0);
  if (p2_) {
    // The stream handles every runtime write and read reads, gathered
    // once before the program runs.
    call(GET_STDOUT);
    global_set(GLOBAL_STDOUT_HANDLE);
    call(GET_STDERR);
    global_set(GLOBAL_STDERR_HANDLE);
    call(GET_STDIN);
    global_set(GLOBAL_STDIN_HANDLE);
  }
  if (ret == ir::TypeTag::Enum) {
    // A two-variant result: the first discriminant exits 0 and anything
    // else panics, matching the LLVM entry thunk.
    const ir::TypeLayout layout =
        storage_.layout_of(return_type, target_.width);
    const u32 size = static_cast<u32>(layout.size);
    const u32 align = layout.align == 0 ? 1 : static_cast<u32>(layout.align);
    const u32 slot = allocate_local(ValType::I32);
    const u32 end = allocate_local(ValType::I32);
    stack_need_ += size;
    global_get(GLOBAL_SP);
    i32_const(static_cast<i32>(align - 1));
    op(OP_I32_ADD);
    i32_const(static_cast<i32>(0u - align));
    op(OP_I32_AND);
    local_set(slot);
    local_get(slot);
    i32_const(static_cast<i32>(size));
    op(OP_I32_ADD);
    local_set(end);
    guard_stack_end(end);
    local_get(end);
    global_set(GLOBAL_SP);
    // The callee writes the result through the leading pointer.
    local_get(slot);
    call(function_index_[entry_.idx]);
    // A nonzero discriminant is the error variant.
    local_get(slot);
    i32_load(body_, 2, 0);
    if_void();
    constexpr std::string_view MAIN_ERROR = "main returned Err";
    const u32 message = data_for(MAIN_ERROR);
    i32_const(static_cast<i32>(message));
    i32_const(static_cast<i32>(MAIN_ERROR.size()));
    // The entry thunk has no source position to name.
    i32_const(0);
    i32_const(0);
    call(PANIC);
    op(OP_UNREACHABLE);
    end_op();
    if (p2_) {
      // The result the host reads: ok.
      i32_const(0);
    }
    finish_body(start_index_);
    return base::make_ok();
  }
  call(function_index_[entry_.idx]);
  if (ret == ir::TypeTag::I32) {
    if (p2_) {
      // The exit status rides `exit-with-code`, truncated to the byte
      // the host reads; the entry itself never returns.
      i32_const(0xFF);
      op(OP_I32_AND);
      call(EXIT);
      op(OP_UNREACHABLE);
    } else {
      call(PROC_EXIT);
    }
  } else if (ret == ir::TypeTag::Never) {
    op(OP_UNREACHABLE);
  } else if (p2_) {
    // A unit main's result is ok.
    i32_const(0);
  }
  finish_body(start_index_);
  return base::make_ok();
}

// --- raw encoders ---

void Emitter::op(u8 byte) {
  body_.byte(byte);
}

void Emitter::i32_const(i32 value) {
  op(OP_I32_CONST);
  body_.i32_leb(value);
}

void Emitter::i64_const(i64 value) {
  op(OP_I64_CONST);
  body_.i64_leb(value);
}

void Emitter::f32_const(f32 value) {
  op(OP_F32_CONST);
  body_.f32_bits(value);
}

void Emitter::f64_const(f64 value) {
  op(OP_F64_CONST);
  body_.f64_bits(value);
}

void Emitter::local_get(u32 local) {
  op(OP_LOCAL_GET);
  body_.u32_leb(local);
}

void Emitter::local_set(u32 local) {
  op(OP_LOCAL_SET);
  body_.u32_leb(local);
}

void Emitter::global_get(u32 global) {
  op(OP_GLOBAL_GET);
  body_.u32_leb(global);
}

void Emitter::global_set(u32 global) {
  op(OP_GLOBAL_SET);
  body_.u32_leb(global);
}

void Emitter::call(u32 function) {
  op(OP_CALL);
  body_.u32_leb(function);
}

void Emitter::if_void() {
  op(OP_IF);
  op(OP_BLOCK_VOID);
}

void Emitter::else_op() {
  op(OP_ELSE);
}

void Emitter::end_op() {
  op(OP_END);
}

void Emitter::block_void() {
  op(OP_BLOCK);
  op(OP_BLOCK_VOID);
}

void Emitter::loop_void() {
  op(OP_LOOP);
  op(OP_BLOCK_VOID);
}

void Emitter::br(u32 depth) {
  op(OP_BR);
  body_.u32_leb(depth);
}

}  // namespace codegen::direct::wasm32
