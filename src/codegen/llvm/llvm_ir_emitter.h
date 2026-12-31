// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/llvm/declaration.h"
#include "codegen/llvm/llvm_ir_storage.h"
#include "codegen/llvm/target.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/debug/profiler/profiler.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "llvm/ADT/StringRef.h"
#include "opt/table.h"
#include "overlay/overlay.h"
#include "pkg/profile.h"

namespace llvm {
class AllocaInst;
class BasicBlock;
class DIBuilder;
class DICompileUnit;
class DIFile;
class DILexicalBlock;
class DILocalScope;
class DISubprogram;
class DISubroutineType;
class DIType;
class Function;
class Module;
}  // namespace llvm

namespace codegen::llvm {

// One program function of the runtime backtrace table the unwinder
// reads: the LLVM function and the source spelling a frame shows
struct BacktraceName {
  ::llvm::Function* function = nullptr;
  std::string name;
};

// Fills the table the panic walker dereferences, for a module built with
// backtrace on: every defined function gets an entry, the program's with
// the display name `visible` carries and every other one (the runtime,
// the entry thunk) with a null name, which the walker skips. Called
// after add_runtime_definitions and before optimization.
void define_backtrace_table(::llvm::Module& module,
                            const std::vector<BacktraceName>& visible);

// One call a backtrace names: the block holding only that call, and the
// rendered site the frame shows beside the function name.
struct CallSiteName {
  ::llvm::BasicBlock* block = nullptr;
  std::string site;
};

// Fills the table the panic walker reads for call sites, on the same
// terms as define_backtrace_table: one entry per recorded call, so a
// frame's return address resolves to the call it returns to.
void define_callsite_table(::llvm::Module& module,
                           const std::vector<CallSiteName>& sites);

// What a backtrace build names: the program functions and the call
// sites, each with the spelling a frame shows. Both empty unless the
// emitter was built with backtrace on.
struct EmittedBacktrace {
  std::vector<BacktraceName> functions;
  std::vector<CallSiteName> sites;
};

class LlvmIrEmitter {
 public:
  using IRBuilder = ::llvm::IRBuilder<::llvm::ConstantFolder,
                                      ::llvm::IRBuilderDefaultInserter>;

  // `storage` carries its verification proof: the emitter never
  // sees unverified IR. Unreachable opcode and shape cases below
  // rely on this; the only way to build a proof is
  // StorageBuilder::build.
  LlvmIrEmitter(::llvm::Module* module,
                ir::VerifiedStorage storage,
                ir::SymbolTable* interner,
                const Target& target,
                bool emit_entry,
                std::optional<std::span<const ir::FunctionIdx>>
                    exported_functions = std::nullopt,
                bool freestanding = false,
                const overlay::Overlay* overlay = nullptr,
                debug::Profiler* profiler = nullptr,
                bool backtrace = false,
                std::span<const diag::Span> instr_spans = {},
                std::span<const str::StringPoolId> site_names = {},
                const opt::OptimizationTable* facts = nullptr,
                pkg::DebugInfoLevel debug_level = pkg::DebugInfoLevel::Off,
                std::span<const codegen::SourceLocation> instr_locations = {},
                std::span<const codegen::SourceLocation> func_locations = {},
                std::span<const str::StringPoolId> debug_files = {},
                std::span<const codegen::DebugVariable> debug_variables = {},
                std::span<const codegen::DebugScope> debug_scopes = {},
                std::span<const u32> instr_scopes = {},
                std::span<const std::span<const str::StringPoolId>>
                    struct_field_names = {});
  ~LlvmIrEmitter();

  LlvmIrEmitter(const LlvmIrEmitter&) = delete;
  LlvmIrEmitter& operator=(const LlvmIrEmitter&) = delete;

  LlvmIrEmitter(LlvmIrEmitter&&) noexcept = default;
  LlvmIrEmitter& operator=(LlvmIrEmitter&&) noexcept = default;

  // Emits every function body. Returns what a backtrace build names,
  // empty unless the emitter was built with backtrace on.
  EmittedBacktrace emit() && noexcept;

 private:
  void check_state();

  ::llvm::Type* type(ir::TypeIdx idx) const;
  ::llvm::Type* return_type(ir::TypeIdx idx) const;
  ::llvm::Type* alignment_field(u64 align) const;

  ::llvm::Type* build_type(ir::TypeIdx idx) const;
  ::llvm::Type* enum_payload_area_type(ir::TypeIdx idx) const;

  void emit_function(::llvm::Function* llvm_function, const ir::Function& func);
  void emit_block(const ir::Block& block);
  void emit_instruction(ir::InstructionIdx instr_idx,
                        const ir::Instruction& instr);

  // Per-category instruction emission (see llvm_ir_emitter_compute.cc and
  // llvm_ir_emitter_memory.cc).
  void emit_compute(const ir::Instruction& instr);
  void emit_memory(const ir::Instruction& instr);
  void emit_control(const ir::Instruction& instr);
  void emit_inline_asm(const ir::Instruction& instr);
  // The checked forms of `+ - *`, `/ %`, and the shifts: each computes
  // the operation's overflow condition, calls the runtime check named
  // for it, and answers the operation's value. `emit_compute` takes
  // these only in a build whose `overflow_checks_` is set.
  // The build's checks: an overflow entry replaces the
  // operation's own emission with the with-overflow form, and the other
  // kinds emit their condition and the runtime call before it.
  void emit_checked_arith(const ir::Instruction& instr,
                          const overlay::Entry& entry);
  void emit_check_prelude(const ir::Instruction& instr,
                          const overlay::Entry& entry);
  // A check on the result of an enum tag load: a tag that names no
  // variant traps.
  void emit_enum_tag_check(const ir::Instruction& instr,
                           const overlay::Entry& entry);
  void emit_check(const overlay::Entry& entry,
                  ::llvm::Value* condition,
                  std::string_view helper);
  // The entry this instruction carries, or nothing when the build checks
  // nothing there.
  const overlay::Entry* overlay_entry(ir::InstructionIdx instr_idx) const;
  // The declaration of a runtime check by name, created on first use so
  // `runtime_ir` defines only the checks a build's code reaches.
  ::llvm::Function* check_function(std::string_view name);

  ::llvm::Function* create_function(
      const ir::FunctionMeta& function_meta) const;
  std::string linkable_name(const ir::FunctionMeta& function_meta) const;
  // The source spelling of a function for a backtrace frame: its module
  // path and name, without the signature the linkable name encodes.
  std::string display_name(const ir::FunctionMeta& function_meta) const;

  ::llvm::Value* resolve_operand_value(const ir::Operand& operand);

  // The size at which an aggregate stops keeping an SSA value. LLVM names
  // an aggregate's elements in one selection DAG node, so a load, a
  // store, or a call operand past this size aborts the compiler; a shape
  // this large lives in a slot of the frame instead, and its copies,
  // arguments, returns, and joins go through memory.
  static constexpr u64 IN_MEMORY_AGGREGATE_BYTES = 4096;
  bool in_memory_aggregate(ir::TypeIdx idx) const;
  // The LLVM type a parameter of the IR type crosses as.
  ::llvm::Type* parameter_type(ir::TypeIdx idx) const;
  // The bytes a value of the type occupies in memory.
  u64 memory_size(::llvm::Type* type) const;
  // The slot a call's result arrives in, named as its leading argument;
  // null for a result that crosses as a value.
  ::llvm::AllocaInst* call_result_slot(ir::TypeIdx ret, ir::RegisterIdx dst);
  // The value an argument crosses as: a large aggregate crosses as its
  // slot.
  ::llvm::Value* call_argument(const ir::Operand& operand,
                               ::llvm::Type* wanted);
  // An alloca in the entry block for a value an instruction builds: one
  // slot per value, so a loop reuses it across iterations.
  ::llvm::AllocaInst* frame_slot(::llvm::Type* type) const;
  // The slot an operand names, spilling a value operand first.
  ::llvm::Value* operand_slot(const ir::Operand& operand, ::llvm::Type* type);
  // Copies an operand's bytes into an existing slot of the same type.
  void copy_to_slot(::llvm::Value* slot,
                    const ir::Operand& operand,
                    ::llvm::Type* type);
  // The value an argument carries, as the callee's parameter type
  // wants it. A zero-sized parameter has no bits to fill, and the unit
  // type lowers to a dummy operand, so the empty struct is what goes
  // there whatever the operand holds.
  ::llvm::Value* argument_value(const ir::Operand& operand,
                                ::llvm::Type* wanted);
  ::llvm::Function* resolve_operand_function(const ir::Operand& operand) const;

  // Whether an instruction is a call a backtrace names: a call whose
  // site the emission carries. Anything else emits inline, and the
  // site table stays without it.
  [[nodiscard]] bool has_call_site(ir::InstructionIdx instr_idx) const;
  // Emits a named call in a block of its own, so the site table maps
  // the call's address and not its neighbors'. Records the split for
  // the fixup below: successor PHIs still name the block as it was.
  void emit_sited_call(ir::InstructionIdx instr_idx,
                       const ir::Instruction& instr);

  void setup_immutables(const std::vector<bool>& referenced);
  void setup_external_functions(const std::vector<bool>& referenced);

  // The debug-info builder's setup: the compile unit and one file
  // per rendered source file, before any function is declared.
  // `begin_debug` runs only when the emission carries debug
  // information; `declare_debug_function` then attaches a
  // subprogram to each declared function, and
  // `set_instruction_debug_location` names each instruction's
  // source place as it emits.
  void begin_debug();
  void declare_debug_function(ir::FunctionIdx idx,
                              ::llvm::Function* llvm_function,
                              const ir::FunctionMeta& meta);
  // The DIE scope a scope index names, its parent chain built with
  // it; the function scope answers the subprogram.
  ::llvm::DILocalScope* scope_die(u32 scope);
  void set_instruction_debug_location(ir::InstructionIdx instr_idx);
  // The debug type for an IR type, built once and shared. Only the
  // `full` level builds them; anything without a type record reads
  // as unspecified.
  ::llvm::DIType* debug_type(ir::TypeIdx idx);
  ::llvm::DIType* unspecified_debug_type();
  // Size and alignment in bits as the emitted LLVM type lays the
  // value out; both zero for a type with no storage.
  std::pair<u64, u64> debug_size_align(ir::TypeIdx idx);
  // One variable's record at the current insertion point: declared
  // on its slot when it has one, valued otherwise.
  void declare_debug_variable(const codegen::DebugVariable& var,
                              ::llvm::Value* value,
                              u32 arg_no);
  // Declares the current function's parameter variables at the
  // entry block, and one alloca-backed variable where its alloca
  // is emitted.
  void declare_debug_variables();
  void declare_debug_alloca(ir::RegisterIdx reg);

  // True for a zero-parameter `main` whose return form maps to an
  // exit code: `()`, `i32`, or a two-variant enum whose first variant
  // holds `` (see).
  bool is_entry_candidate(const ir::Function& function) const;
  // The functions the image can still reach: the entry a binary names
  // or the surface a library exports, and everything they call or
  // reference as a value, walked over the lowered operands. An empty
  // vector means no root was found and every function stays.
  [[nodiscard]] std::vector<bool> reachable_functions(
      const std::vector<bool>& parametric) const;
  // Emits the C-ABI `main` wrapper around a renamed user entry,
  // supplying a slot for a result past the direct limit.
  void emit_entry(::llvm::Function* entry_function, ir::TypeIdx ret);
  void emit_entry_body(::llvm::Function* wrapper,
                       ::llvm::Function* entry_function,
                       ir::TypeIdx entry_return);
  // Ends a freestanding program through the target's exit syscall.
  // Answers false for a target with no sequence here, which the
  // pipeline refuses before emission.
  bool emit_exit(::llvm::Value* code32);
  bool emit_exit_windows(::llvm::Value* code32);
  bool emit_stderr_message(::llvm::StringRef message);

  ::llvm::Module* module_;
  ir::VerifiedStorage storage_;
  std::unique_ptr<IRBuilder> builder_;
  ir::SymbolTable* interner_;
  ir::PointerWidth width_;
  // The target's triple, kept for the freestanding exit sequence.
  std::string triple_;
  // Where the trace events go, or nothing. The function bodies emit one
  // region each under "emit-fn".
  debug::Profiler* profiler_ = nullptr;
  // Entry synthesis belongs to binaries; a library's `main` stays an
  // ordinary item, wrapped in nothing.
  bool emit_entry_;
  // The functions a library's surface names; nothing for a request
  // that names no surface, which keeps every symbol.
  std::optional<std::span<const ir::FunctionIdx>> exported_functions_;
  // Whether the entry is `_start`, ending through the exit syscall
  // instead of returning to a C runtime.
  bool freestanding_ = false;
  // The build's arithmetic checks, parallel to the storage's
  // instructions; null when the build checks nothing.
  const overlay::Overlay* overlay_ = nullptr;
  // Whether the panic walker gets a table to read; the emitter creates
  // the slot it lands in, and define_backtrace_table fills it once the
  // runtime exists.
  bool backtrace_ = false;
  std::vector<BacktraceName> visible_functions_;
  // Source spans parallel to storage instructions, and the rendered
  // site spellings beside them. Both empty unless a backtrace asked
  // for call sites.
  std::span<const diag::Span> instr_spans_;
  std::span<const str::StringPoolId> site_names_;
  const opt::OptimizationTable* facts_ = nullptr;
  // The rendered debug locations beside the spans, and the builder
  // that turns them into metadata. All empty when the emission
  // carries no debug information.
  pkg::DebugInfoLevel debug_level_ = pkg::DebugInfoLevel::Off;
  std::span<const codegen::SourceLocation> instr_locations_;
  std::span<const codegen::SourceLocation> func_locations_;
  std::span<const str::StringPoolId> debug_file_names_;
  std::unique_ptr<::llvm::DIBuilder> debug_builder_;
  ::llvm::DICompileUnit* compile_unit_ = nullptr;
  std::vector<::llvm::DIFile*> debug_files_;
  std::vector<::llvm::DISubprogram*> subprograms_;
  ::llvm::DISubprogram* current_subprogram_ = nullptr;
  ::llvm::DISubroutineType* subroutine_type_ = nullptr;
  std::span<const codegen::DebugVariable> debug_variables_;
  // The lexical scopes and the per-instruction attribution; both
  // empty when the emission carries no scopes.
  std::span<const codegen::DebugScope> debug_scopes_;
  std::span<const u32> instr_scopes_;
  // The current function's scopes as DIE scopes, built on demand: a
  // block opens with its parent as its own scope, so the chain hangs
  // off the subprogram.
  std::unordered_map<u32, ::llvm::DILexicalBlock*> scope_dies_;
  // Register index -> position in `debug_variables_`, built when
  // debug info opens so an alloca finds its variable in one lookup.
  std::unordered_map<u32, u32> debug_var_by_reg_;
  // Register index -> formal parameter number, for the parameters
  // whose slot only appears mid-body.
  std::unordered_map<u32, u32> debug_param_args_;
  std::unordered_map<u32, char> declared_debug_regs_;
  std::span<const std::span<const str::StringPoolId>> struct_field_names_;
  std::vector<::llvm::DIType*> debug_types_;
  std::vector<char> debug_types_done_;
  ::llvm::DIType* unspecified_type_ = nullptr;
  ir::FunctionIdx current_function_ = ir::FunctionIdx::invalid();
  // Calls this emission gave a block of their own, with the block that
  // continues after each. Successor PHIs are rewritten from the former
  // to the latter once the function is whole.
  std::vector<CallSiteName> call_sites_;
  std::vector<std::pair<::llvm::BasicBlock*, ::llvm::BasicBlock*>>
      split_blocks_;
  LlvmIrStorage values_;
  // The slot a return past the direct limit fills, named by the caller as
  // the function's leading argument; null when the return crosses as a
  // value.
  ::llvm::Value* return_slot_ = nullptr;
  // LLVM types are immutable once built, and one shape is requested for
  // every register, operand, and signature that names it, so each is
  // constructed once and shared.
  mutable std::vector<::llvm::Type*> type_cache_;

  static constexpr usize FUNCTION_ARGS_SOO_SIZE = 8;
};

}  // namespace codegen::llvm
