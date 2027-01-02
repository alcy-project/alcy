// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/direct/wasm32/module.h"
#include "codegen/direct/wasm32/writer.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/instruction.h"
#include "ir/operand.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "overlay/overlay.h"

namespace codegen::direct::wasm32 {

// A value's wasm shape: the machine type of each of its words. A scalar
// is one word; `str`, `slice`, and the two-word closure values are two.
struct ValueShape {
  ValType type = ValType::I32;
  u32 words = 0;
};

// One address word: `Ptr`, either raw pointer, a reference, and a
// function. A reference to a slice is the fat pointer the callers
// handle beside these, not one of them.
inline bool is_thin_pointer(ir::TypeTag tag) {
  return tag == ir::TypeTag::Ptr || tag == ir::TypeTag::RawPtr ||
         tag == ir::TypeTag::RawMutPtr || tag == ir::TypeTag::Ref ||
         tag == ir::TypeTag::MutRef || tag == ir::TypeTag::Function;
}

// A value whose words live elsewhere: a struct, a tuple, an enum, and an
// array occupy storage of their own, and the value that names them is
// that storage's address.
inline bool is_aggregate_tag(ir::TypeTag tag) {
  return tag == ir::TypeTag::Struct || tag == ir::TypeTag::Tuple ||
         tag == ir::TypeTag::Enum || tag == ir::TypeTag::Array;
}

// A value that rides as one address word. A thin pointer names where the
// pointee lives, and an aggregate names where its own words live, so a
// cast between the two relabels the same word rather than converting it.
inline bool rides_as_address(ir::TypeTag tag) {
  return is_thin_pointer(tag) || is_aggregate_tag(tag);
}

// Turns the program's reachable IR into one wasm module: the program's
// functions, the `alcy_*` runtime they call, and a WASI `_start` when the
// request owns the entry.
//
// Every IR block becomes a case of a `br_table` selected by a state
// local, so any CFG emits without a relooper. Values live in wasm locals:
// a register another block reads keeps one of its own, and a register
// whose reads all sit in the block that defines it borrows one from a
// pool every block starts empty. `Alloca` bumps a shadow stack pointer
// that each function restores on return. A construct the emitter does
// not encode is a spanned diagnostic, never a wrong encoding.
class Emitter {
 public:
  explicit Emitter(codegen::EmitRequest request);
  ~Emitter() = default;

  Emitter(const Emitter&) = delete;
  Emitter& operator=(const Emitter&) = delete;

  [[nodiscard]] base::Result<std::vector<u8>, codegen::EmitError> run();

 private:
  using EmitResult = base::Result<void, codegen::EmitError>;

  // The function index space: the WASI imports, then the runtime this
  // emitter defines, then the program's functions, then `_start`. The
  // import half belongs to the ABI: preview1 names three descriptor
  // calls, and wasip2 names the component-model surface plus the two
  // shim dispatchers the component re-points after instantiation.
  u32 FD_WRITE = 0;  // preview1
  u32 FD_READ = 0;
  u32 PROC_EXIT = 0;
  u32 DROP_ERROR = 0;  // wasip2
  u32 GET_STDOUT = 0;
  u32 GET_STDERR = 0;
  u32 GET_STDIN = 0;
  u32 EXIT = 0;
  u32 SHIM_WRITE = 0;
  u32 SHIM_READ = 0;
  // The filesystem surface's dispatch slots on wasip2: the program's
  // calls reach them through the shim's table like the stream writes
  // do, one slot per call the surface makes.
  u32 SHIM_PREOPENS = 0;
  u32 SHIM_OPEN_AT = 0;
  u32 SHIM_READ_VIA_STREAM = 0;
  u32 SHIM_WRITE_VIA_STREAM = 0;
  u32 SHIM_BLOCKING_WRITE = 0;
  u32 SHIM_BLOCKING_READ = 0;
  u32 SHIM_SYNC = 0;
  u32 SHIM_SYNC_DATA = 0;
  u32 SHIM_DROP_DESCRIPTOR = 0;
  u32 SHIM_DROP_INPUT_STREAM = 0;
  u32 SHIM_DROP_OUTPUT_STREAM = 0;
  u32 SHIM_CREATE_DIRECTORY_AT = 0;
  u32 SHIM_SET_SIZE = 0;
  u32 SHIM_STAT_AT = 0;
  u32 SHIM_RENAME_AT = 0;
  u32 SHIM_UNLINK_FILE_AT = 0;
  u32 SHIM_REMOVE_DIRECTORY_AT = 0;
  u32 WRITE_ALL = 0;
  u32 PANIC = 0;
  u32 SYS_WRITE = 0;
  u32 ALLOC = 0;
  u32 DEALLOC = 0;
  u32 CHECK_OVERFLOW = 0;
  u32 CHECK_SHIFT = 0;
  u32 SYS_READ = 0;
  u32 CABI_REALLOC = 0;
  // The runtime occupies [imports, RUNTIME_FUNCTIONS); the program's
  // functions and `_start` follow it.
  u32 RUNTIME_FUNCTIONS = 0;

  // The globals the module defines: the shadow stack pointer and the
  // bump allocator's cursor.
  static constexpr u32 GLOBAL_SP = 0;
  static constexpr u32 GLOBAL_HEAP = 1;
  // The shadow stack's bound, declared with the layout after the bodies
  // that read it, which is why a body names the index instead.
  static constexpr u32 GLOBAL_STACK_LIMIT = 2;
  // The stream handles wasip2 caches in its entry (wasip2 only).
  static constexpr u32 GLOBAL_STDOUT_HANDLE = 3;
  static constexpr u32 GLOBAL_STDERR_HANDLE = 4;
  static constexpr u32 GLOBAL_STDIN_HANDLE = 5;
  static constexpr u32 NO_LOCAL = 0xFFFFFFFF;

  // Bytes reserved between the data and the heap for the shadow stack. A
  // call chain visits each function at most once unless it recurses, so the
  // frames a program declares sum to a reserve every acyclic chain fits
  // under; the floor keeps a small program's layout at the old size.
  static constexpr u32 STACK_RESERVE_FLOOR = 64 * 1024;
  // A reserve past this many bytes is the ceiling, and a chain needing more
  // than the reserve panics rather than reaching the heap.
  static constexpr u32 STACK_RESERVE_LIMIT = 64 * 1024 * 1024;
  // The engines cap a function's locals (V8 refuses more than 50000), and
  // this emitter spends one per register, so a function past the cap is
  // reported rather than written as a module that will not parse.
  static constexpr u32 LOCAL_LIMIT = 50000;
  // The iovec and written-count slot `fd_write` reads and fills.
  static constexpr u32 SCRATCH_BYTES = 16;
  static constexpr u32 PAGE_BYTES = 64 * 1024;

  // --- module phases ---
  void declare_runtime();
  // Records where each extern "C" declaration binds: an extern the
  // runtime's slot answers, when its signature is the slot's, reuses the
  // runtime's slot; everything else stays NO_LOCAL.
  void alias_runtime_imports();
  // Imports the unbound extern "C" declarations from
  // wasi_snapshot_preview1 (preview1 only). Returns how many imports
  // were added; the indices land in extern_imports_.
  u32 import_unbound_externs();
  // The slot the runtime reserves for `name`, and the signature the slot
  // carries, when `name` is one the runtime answers itself.
  [[nodiscard]] std::optional<std::pair<FuncType, u32>> runtime_slot(
      std::string_view name) const;
  [[nodiscard]] std::optional<FuncType> wasm_extern_type(
      const ir::ExternalFunction& external) const;
  EmitResult choose_roots();
  EmitResult emit_program();
  void emit_runtime_bodies();
  EmitResult emit_start();
  void add_memory_and_globals();

  // --- one function ---
  EmitResult emit_function(ir::FunctionIdx index);
  EmitResult build_locals(const ir::Function& function);
  EmitResult emit_dispatch();
  EmitResult emit_block(ir::BlockIdx block);
  EmitResult emit_instruction(ir::InstructionIdx instr_idx,
                              const ir::Instruction& instr);
  EmitResult emit_control(const ir::Instruction& instr);
  EmitResult emit_br(const ir::Instruction& instr);
  EmitResult emit_cond_br(const ir::Instruction& instr);
  EmitResult emit_switch(const ir::Instruction& instr);
  EmitResult emit_call(const ir::Instruction& instr);
  EmitResult emit_indirect_call(const ir::Instruction& instr,
                                const ir::Operand& callee);
  EmitResult emit_ret(const ir::Instruction& instr);
  EmitResult emit_compute(ir::InstructionIdx instr_idx,
                          const ir::Instruction& instr);
  // The build's check an instruction carries, or nothing.
  [[nodiscard]] const overlay::Entry* overlay_entry(
      ir::InstructionIdx instr_idx) const;
  // The checked form of `+`, `-`, `*`: the operation's value, its
  // overflow condition, the runtime call, and the value as the result.
  EmitResult emit_checked_overflow(const ir::Instruction& instr,
                                   const overlay::Entry& entry);
  // The checks that run before their operation does: an overshift's
  // count, and a signed `MIN / -1`'s divisor.
  EmitResult emit_check_prelude(const ir::Instruction& instr,
                                const overlay::Entry& entry);
  // Pushes the call to `helper` for a condition already on the stack.
  void emit_check_call(u32 helper, str::StringPoolId site);
  EmitResult emit_memory(const ir::Instruction& instr);
  EmitResult emit_elem_offset(const ir::Operand& base,
                              const ir::Operand& index,
                              ir::TypeIdx elem,
                              const ir::Instruction& instr);
  // A field projection over an aggregate: the leading index scales the
  // whole element, a constant field index folds into the offset, and an
  // array walk keeps at most one scaled index.
  EmitResult emit_field_projection(const ir::Operand& base,
                                   ir::TypeIdx elem,
                                   ir::OperandIdxRange indices,
                                   const ir::Instruction& instr);
  // An aggregate field read: fold the indices to an offset and load.
  EmitResult emit_field_load(const ir::Operand& aggregate,
                             ir::OperandIdxRange indices,
                             const ir::Instruction& instr);

  // --- values ---
  [[nodiscard]] std::optional<ValueShape> shape_of(ir::TypeIdx type) const;
  [[nodiscard]] std::optional<ValueShape> shape_of_definition(
      const ir::Instruction& instr) const;
  // Whether the argument at `position` belongs to a zero-sized
  // parameter, whose operand is only a placeholder.
  [[nodiscard]] bool argument_is_zero_sized(
      const std::vector<ir::TypeIdx>& param_types,
      u32 position) const;
  u32 allocate_local(ValType type);
  // Reserves one local per word of `shape` and returns the first.
  u32 allocate_words(ValueShape shape);
  // Marks the registers a block other than their definer reads; those
  // keep a local of their own instead of borrowing from the pool.
  void mark_dedicated_registers();
  // Fills `out` with the registers an instruction reads: its own
  // operands, and the operand a checked build's condition reads in place
  // of a masked shift count or a selected divisor.
  void collect_reads(ir::InstructionIdx instr_idx,
                     const ir::Instruction& instr,
                     std::vector<ir::RegisterIdx>& out) const;
  // Gives every register without a local one: a borrowed pool local when
  // its reads stay in its block, its own otherwise.
  EmitResult allocate_register_locals();
  EmitResult push_operand(const ir::Operand& operand);
  EmitResult push_word(const ir::Operand& operand, u32 word, ValType type);
  EmitResult push_immutable(const ir::Immutable& immutable, u32 word);
  EmitResult copy_operand(const ir::Operand& operand,
                          u32 dst_base,
                          ValueShape shape);
  void pop_words(u32 base, u32 words);
  void copy_locals(u32 src_base, u32 dst_base, u32 words);
  void set_state(u32 block);
  EmitResult branch_to(ir::BlockIdx target, ir::OperandIdxRange args);
  [[nodiscard]] u32 case_of(ir::BlockIdx block) const;

  // --- strings and data ---
  u32 data_for(std::string_view text);
  u32 data_for(str::StringPoolId id);
  [[nodiscard]] std::string_view string_text(str::StringPoolId id) const;
  u32 newline_offset();

  // --- diagnostics ---
  EmitResult unsupported(diag::Span span, std::string_view what);
  [[nodiscard]] diag::Span span_of(ir::InstructionIdx index) const;

  // --- raw opcodes ---
  void op(u8 byte);
  void i32_const(i32 value);
  void i64_const(i64 value);
  void f32_const(f32 value);
  void f64_const(f64 value);
  void local_get(u32 local);
  void local_set(u32 local);
  void global_get(u32 global);
  void global_set(u32 global);
  void call(u32 function);
  void if_void();
  void else_op();
  void end_op();
  void block_void();
  void loop_void();
  void br(u32 depth);
  void begin_body(u32 param_words);
  void finish_body(u32 function);
  // The length half of the runtime's null guard, for the `(ptr, len)`
  // locals `ptr_local` and `ptr_local + 1`: zero when the pointer is
  // null, the length otherwise.
  void guard_null_len(u32 ptr_local);
  // Panics with "stack overflow" when the shadow stack pointer a bump
  // would leave in `end` has passed the reserve; the heap starts where
  // the reserve ends, so an unchecked bump writes over live allocations.
  void guard_stack_end(u32 end);

  // --- module state ---
  ir::Storage storage_;
  std::span<const diag::Span> spans_;
  ir::SymbolTable* strings_;
  // The build's arithmetic checks, parallel to the storage's
  // instructions; null when the build checks nothing.
  const overlay::Overlay* overlay_ = nullptr;
  diag::DiagBag* bag_;
  codegen::Target target_;
  bool emit_entry_;
  // Whether the emission carries debug information: the `name` custom
  // section is wasm's share of it.
  bool debug_names_ = false;
  // Whether the artifact is a wasip2 component: the runtime's imports,
  // bodies, and entry spell the component-model surface, and the module
  // the emitter writes is the component's inner half.
  bool p2_ = false;

  ModuleBuilder builder_;
  std::vector<bool> reachable_;
  std::vector<u32> function_index_;  // FunctionIdx -> wasm index, NO_LOCAL
  // Extern "C" declaration index -> wasm function index: the runtime's
  // own slot when the signature matches it, else a wasi_snapshot_preview1
  // import (preview1 only). NO_LOCAL
  // when the declaration does not map to one.
  std::vector<u32> extern_imports_;
  ir::FunctionIdx entry_ = ir::FunctionIdx::invalid();
  u32 start_index_ = NO_LOCAL;
  std::unordered_map<u32, u32> string_data_;  // StringPoolId offset -> data
  u32 data_end_ = 0;
  u32 scratch_ = 0;
  u32 stack_base_ = 0;
  u32 stack_reserve_ = STACK_RESERVE_FLOOR;
  u32 heap_base_ = 0;
  // Bytes of shadow stack the emitted frames and the entry's result slot
  // take, accumulated before the layout publishes the reserve.
  u64 stack_need_ = 0;
  u32 newline_ = NO_LOCAL;
  // The offset of the allocator's failure text in the data segment.
  u32 alloc_failure_ = 0;
  // The panic chrome: "panic", " at ", and ": ", placed before the
  // memory layout so the runtime body bakes their offsets in.
  u32 panic_text_ = NO_LOCAL;
  u32 at_text_ = NO_LOCAL;
  u32 colon_text_ = NO_LOCAL;
  u32 overflow_text_ = NO_LOCAL;
  u32 shift_text_ = NO_LOCAL;
  u32 stack_text_ = NO_LOCAL;

  // --- per-function state, reset by emit_function ---
  BinaryWriter body_;
  std::vector<ValType> locals_;
  std::vector<u32> reg_base_;
  std::vector<ValueShape> reg_shape_;
  // A run of locals a block's registers borrow in turn: the register that
  // took it wrote a value nothing outside the block reads, so the run is
  // free again once that value's last read has passed.
  struct PooledLocal {
    ValType type = ValType::I32;
    u32 words = 0;
    u32 base = NO_LOCAL;
    u32 last_read = 0;
    bool held = false;
  };
  std::vector<PooledLocal> pool_;
  std::vector<char> reg_dedicated_;
  // Aggregate-valued results live in the frame: the register holds the
  // address, and this is its byte offset from the frame base.
  std::vector<u32> reg_slot_;
  u32 frame_bytes_ = 0;
  bool sret_ = false;
  std::vector<ir::TypeIdx> alloca_elem_;
  std::vector<ir::BlockIdx> blocks_;
  std::vector<u32> block_case_;
  u32 param_words_ = 0;
  u32 frame_local_ = NO_LOCAL;
  u32 state_local_ = NO_LOCAL;
  u32 scratch0_ = NO_LOCAL;
  u32 scratch1_ = NO_LOCAL;
  // 64-bit slots for a checked wide operation's value and its
  // replacement divisor.
  u32 scratch_wide_ = NO_LOCAL;
  u32 scratch_wide2_ = NO_LOCAL;
  u32 dispatch_depth_ = 0;
  diag::Span current_span_;
  bool failed_ = false;
};

// The whole backend: one module from one request.
[[nodiscard]] base::Result<std::vector<u8>, codegen::EmitError> emit_module(
    codegen::EmitRequest request);

}  // namespace codegen::direct::wasm32
