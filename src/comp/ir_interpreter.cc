// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "comp/ir_interpreter.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "comp/comp_value.h"
#include "debug/check.h"
#include "debug/dcheck.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "ir/block.h"
#include "ir/block_param.h"
#include "ir/common.h"
#include "ir/external_function.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/register.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "symbol/mangle.h"

namespace comp {
namespace {
using ir::Opcode;
using ir::TypeTag;

// The run's memory ceiling. The quota bounds iterations, not bytes, so
// a single large allocation needs a bound of its own.
constexpr u64 MEMORY_LIMIT = 1ull << 28;

// A register's value: scalar bits, or the address of a memory object.
struct Slot {
  enum class Kind : u8 { Scalar, Address, Semantic };
  Kind kind = Kind::Scalar;
  u32 semantic_index = 0;
  u64 bits = 0;
  u64 address = 0;
};

u32 int_width_bits(TypeTag tag) {
  return tag == TypeTag::I1 ? 1 : int_bytes(tag) * 8;
}

// The width bits an integer of `tag` keeps. `comp::mask` treats I1 as
// a default-width integer; the engine must not.
u64 int_mask(TypeTag tag) {
  return tag == TypeTag::I1 ? 1 : mask(tag);
}

class Interpreter {
 public:
  Interpreter(const ir::StorageState& storage,
              const ir::SymbolTable& strings,
              ir::PointerWidth width,
              u64& quota,
              u32& depth,
              std::span<const CompVal> comp_values,
              u32 reg_base,
              u32 reg_limit)
      : storage_(storage),
        strings_(strings),
        width_(width),
        quota_(quota),
        depth_(depth),
        comp_values_(comp_values),
        reg_base_(reg_base),
        reg_limit_(reg_limit) {
    // Address zero is never a live object.
    memory_.push_back(0);
  }

  base::Result<CompVal, IrRunError> run(ir::FunctionIdx function,
                                        std::span<const CompVal> args);

 private:
  struct Frame {
    u32 base = 0;
    std::vector<Slot> regs;
    Slot& at(u32 idx) {
      CHECK(idx >= base && idx - base < regs.size());
      return regs[idx - base];
    }
    const Slot& at(u32 idx) const {
      CHECK(idx >= base && idx - base < regs.size());
      return regs[idx - base];
    }
  };

  struct Returned {
    Slot slot;
    ir::TypeIdx type = ir::TypeIdx(base::INVALID_IDX);
  };

  const ir::Operand& operand_at(ir::InstructionIdx instr, u32 offset) const {
    const ir::Instruction& ins = storage_.instrs[instr];
    return storage_.operands[ir::OperandIdx(ins.operands.head().idx + offset)];
  }

  TypeTag tag_of(ir::TypeIdx type) const { return storage_.types[type].tag; }

  ir::TypeIdx reg_type(ir::RegisterIdx reg) const {
    return storage_.registers[reg].type;
  }

  ir::TypeLayout layout_of(ir::TypeIdx type) const {
    return ir::type_layout(storage_, type, width_);
  }

  u64 word_bytes() const { return width_ == ir::PointerWidth::W64 ? 8 : 4; }

  ir::TypeIdx pointee_of(ir::TypeIdx type) const {
    return storage_.ref_types[storage_.types[type].as_ref()].pointee;
  }

  bool fail(IrRunError::Kind kind,
            ir::InstructionIdx instr,
            std::string_view what) {
    if (kind == IrRunError::Kind::Unsupported) {
      DCHECK(declared_refusal(what));
    }
    if (!error_.has_value()) {
      error_ = IrRunError{kind, instr, what, {}};
      error_->call_trace.assign(call_stack_.rbegin(), call_stack_.rend());
    }
    return false;
  }

  base::Result<CompVal, IrRunError> error_result() {
    if (!error_.has_value()) {
      return base::make_err(IrRunError{IrRunError::Kind::Internal,
                                       ir::InstructionIdx(base::INVALID_IDX),
                                       "interpreter failed without an error",
                                       {}});
    }
    const IrRunError error = *error_;
    error_.reset();
    return base::make_err(error);
  }

  bool spend(ir::InstructionIdx instr) {
    if (quota_ == 0) {
      return fail(IrRunError::Kind::Quota, instr,
                  "comp evaluation quota exhausted");
    }
    --quota_;
    return true;
  }

  bool alloc(ir::TypeIdx type,
             u64 count,
             ir::InstructionIdx instr,
             u64& address);
  bool read(ir::TypeIdx type, u64 address, ir::InstructionIdx instr, Slot& out);
  bool write(ir::TypeIdx type,
             const Slot& value,
             u64 address,
             ir::InstructionIdx instr);
  bool read_bytes(u64 address, u64 size, ir::InstructionIdx instr, u64& out);
  bool write_bytes(u64 address, u64 size, u64 value, ir::InstructionIdx instr);
  bool copy_bytes(u64 dst, u64 src, u64 size, ir::InstructionIdx instr);

  bool resolve(const ir::Operand& operand,
               ir::InstructionIdx instr,
               const Frame& frame,
               Slot& out);
  bool resolve_at(ir::InstructionIdx instr,
                  u32 offset,
                  const Frame& frame,
                  Slot& out);
  bool resolve_int_at(ir::InstructionIdx instr,
                      u32 offset,
                      const Frame& frame,
                      u64& out);

  bool bind_slot(ir::TypeIdx type,
                 const Slot& from,
                 Slot& to,
                 ir::InstructionIdx instr);
  bool comp_val_to_slot(ir::TypeIdx type, const CompVal& value, Slot& out);

  bool execute_function(ir::FunctionIdx function,
                        std::span<const Slot> args,
                        ir::InstructionIdx at,
                        Returned& out);
  bool execute_blocks(const ir::Function& function,
                      Frame& frame,
                      Returned& out);
  bool execute_instruction(ir::InstructionIdx instr,
                           ir::BlockIdx block,
                           Frame& frame);
  bool execute_gep(ir::InstructionIdx instr, Frame& frame);
  bool execute_binary(ir::InstructionIdx instr, Frame& frame);
  bool execute_not(ir::InstructionIdx instr, Frame& frame);
  bool execute_bit_reverse(ir::InstructionIdx instr, Frame& frame);
  bool execute_compare(ir::InstructionIdx instr, Frame& frame);
  bool execute_cast(ir::InstructionIdx instr, Frame& frame);
  bool execute_select(ir::InstructionIdx instr, Frame& frame);
  bool execute_call(ir::InstructionIdx instr, Frame& frame);

  const CompVal* semantic_value(const Slot& slot) const {
    const u32 index = slot.semantic_index;
    if (index < comp_values_.size()) {
      return &comp_values_[index];
    }
    const u32 local = index - static_cast<u32>(comp_values_.size());
    return local < runtime_values_.size() ? &runtime_values_[local] : nullptr;
  }

  base::Result<CompVal, IrRunError> to_result(const Returned& returned);
  bool zero_sized_value(ir::TypeIdx type, CompValue& out);
  bool read_value(ir::TypeIdx type, u64 address, CompValue& out);
  bool write_value(ir::TypeIdx type,
                   u64 address,
                   const CompValue& value,
                   ir::InstructionIdx instr);

  const ir::StorageState& storage_;
  const ir::SymbolTable& strings_;
  ir::PointerWidth width_;
  u64& quota_;
  u32& depth_;
  // The run's objects in one arena. An address stays valid for the whole
  // run, so a reference passed down a call reads the caller's object.
  std::vector<u8> memory_;
  // Values with no byte layout (strings, ZST fields) keep their CompVal
  // here, indexed by place and type, so a Store/Load round trip is lossless.
  std::unordered_map<u64, std::unordered_map<u32, CompVal>> semantic_memory_;
  std::optional<IrRunError> error_;
  // The call instructions currently executing, outermost first. A
  // failure snapshots it reversed into its trace before unwinding
  // pops it.
  std::vector<ir::InstructionIdx> call_stack_;
  bool jumped_ = false;
  ir::BlockIdx jump_target_ = ir::BlockIdx(base::INVALID_IDX);
  bool returned_ = false;
  Returned returned_value_;
  std::span<const CompVal> comp_values_;
  // Slices made at runtime are views, so they join the semantic side
  // table without copying bytes or growing the compilation's pool.
  std::vector<CompVal> runtime_values_;
  u32 reg_base_ = 0;
  u32 reg_limit_ = 0;
};

bool Interpreter::alloc(ir::TypeIdx type,
                        u64 count,
                        ir::InstructionIdx instr,
                        u64& address) {
  const ir::TypeLayout layout = layout_of(type);
  const u64 align = layout.align == 0 ? 1 : layout.align;
  if (count != 0 && layout.size > MEMORY_LIMIT / count) {
    return fail(IrRunError::Kind::Quota, instr,
                "comp evaluation memory exhausted");
  }
  const u64 bytes = layout.size * count;
  const u64 base = ir::align_up(static_cast<u64>(memory_.size()), align);
  if (base > MEMORY_LIMIT || bytes > MEMORY_LIMIT - base) {
    return fail(IrRunError::Kind::Quota, instr,
                "comp evaluation memory exhausted");
  }
  memory_.resize(static_cast<usize>(base + bytes), 0);
  address = base;
  return true;
}

bool Interpreter::read_bytes(u64 address,
                             u64 size,
                             ir::InstructionIdx instr,
                             u64& out) {
  const u64 size_available = static_cast<u64>(memory_.size());
  if (address > size_available || size > size_available - address) {
    return fail(IrRunError::Kind::Internal, instr,
                "memory access out of bounds");
  }
  u64 value = 0;
  for (u64 i = 0; i < size; ++i) {
    value |= static_cast<u64>(memory_[static_cast<usize>(address + i)])
             << (8 * i);
  }
  out = value;
  return true;
}

bool Interpreter::write_bytes(u64 address,
                              u64 size,
                              u64 value,
                              ir::InstructionIdx instr) {
  const u64 size_available = static_cast<u64>(memory_.size());
  if (address > size_available || size > size_available - address) {
    return fail(IrRunError::Kind::Internal, instr,
                "memory access out of bounds");
  }
  for (u64 i = 0; i < size; ++i) {
    memory_[static_cast<usize>(address + i)] =
        static_cast<u8>(value >> (8 * i));
  }
  return true;
}

bool Interpreter::copy_bytes(u64 dst,
                             u64 src,
                             u64 size,
                             ir::InstructionIdx instr) {
  const u64 size_available = static_cast<u64>(memory_.size());
  if (dst > size_available || size > size_available - dst ||
      src > size_available || size > size_available - src) {
    return fail(IrRunError::Kind::Internal, instr,
                "memory access out of bounds");
  }
  if (size == 0 || dst == src) {
    return true;
  }
  // A copy's ranges may touch, as the fill of an array repeat has them
  // do, so the bytes move the way overlapped ranges do.
  std::memmove(memory_.data() + static_cast<usize>(dst),
               memory_.data() + static_cast<usize>(src),
               static_cast<usize>(size));
  return true;
}

bool Interpreter::read(ir::TypeIdx type,
                       u64 address,
                       ir::InstructionIdx instr,
                       Slot& out) {
  const TypeTag tag = tag_of(type);
  if (ir::is_integer_type(tag)) {
    u64 bits = 0;
    if (!read_bytes(address, layout_of(type).size, instr, bits)) {
      return false;
    }
    out = Slot{Slot::Kind::Scalar, 0, bits & int_mask(tag)};
    return true;
  }
  if (ir::is_pointer_type(tag)) {
    if (layout_of(type).size != word_bytes()) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "fat reference load in comp evaluation");
    }
    u64 word = 0;
    if (!read_bytes(address, word_bytes(), instr, word)) {
      return false;
    }
    out = Slot{Slot::Kind::Address, 0, 0, word};
    return true;
  }
  if (ir::is_float_type(tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "float load in comp evaluation");
  }
  CompVal loaded;
  loaded.type = type;
  if (!read_value(type, address, loaded.value)) {
    return false;
  }
  runtime_values_.push_back(std::move(loaded));
  out =
      Slot{Slot::Kind::Semantic,
           static_cast<u32>(comp_values_.size() + runtime_values_.size() - 1)};
  return true;
}

bool Interpreter::write(ir::TypeIdx type,
                        const Slot& value,
                        u64 address,
                        ir::InstructionIdx instr) {
  if (value.kind == Slot::Kind::Semantic) {
    const CompVal* semantic = semantic_value(value);
    if (semantic == nullptr) {
      return fail(IrRunError::Kind::Internal, instr,
                  "store of a missing semantic value");
    }
    return write_value(type, address, semantic->value, instr);
  }
  const TypeTag tag = tag_of(type);
  if (ir::is_integer_type(tag)) {
    if (value.kind != Slot::Kind::Scalar) {
      return fail(IrRunError::Kind::Internal, instr,
                  "integer store of a non-scalar");
    }
    return write_bytes(address, layout_of(type).size,
                       value.bits & int_mask(tag), instr);
  }
  if (ir::is_pointer_type(tag)) {
    if (layout_of(type).size != word_bytes()) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "fat reference store in comp evaluation");
    }
    if (value.kind != Slot::Kind::Address) {
      return fail(IrRunError::Kind::Internal, instr,
                  "reference store of a non-address");
    }
    return write_bytes(address, word_bytes(), value.address, instr);
  }
  if (ir::is_float_type(tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "float store in comp evaluation");
  }
  return fail(IrRunError::Kind::Unsupported, instr,
              "aggregate store in comp evaluation");
}

bool Interpreter::resolve(const ir::Operand& operand,
                          ir::InstructionIdx instr,
                          const Frame& frame,
                          Slot& out) {
  if (operand.is<ir::RegisterIdx>()) {
    out = frame.at(operand.as_register().idx);
    return true;
  }
  if (operand.is<ir::ImmutableIdx>()) {
    const ir::Immutable& immutable =
        storage_.immutables[operand.as_immutable()];
    const TypeTag tag = tag_of(immutable.type);
    if (ir::is_float_type(tag)) {
      // A float rides its IEEE pattern in the scalar bits; the type
      // carries what the bits mean, and the opcodes that would read
      // them as a magnitude refuse floats on their own.
      out = Slot{Slot::Kind::Scalar, 0, immutable.as_u64_bits(tag)};
      return true;
    }
    if (!ir::is_integer_type(tag)) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "non-integer constant in comp evaluation");
    }
    out = Slot{Slot::Kind::Scalar, 0,
               immutable.as_u64_integer(tag) & int_mask(tag)};
    return true;
  }
  return fail(IrRunError::Kind::Internal, instr, "operand without a value");
}

bool Interpreter::resolve_at(ir::InstructionIdx instr,
                             u32 offset,
                             const Frame& frame,
                             Slot& out) {
  if (offset >= storage_.instrs[instr].operands.size()) {
    return fail(IrRunError::Kind::Internal, instr,
                "instruction is missing an operand");
  }
  return resolve(operand_at(instr, offset), instr, frame, out);
}

bool Interpreter::resolve_int_at(ir::InstructionIdx instr,
                                 u32 offset,
                                 const Frame& frame,
                                 u64& out) {
  Slot slot;
  if (!resolve_at(instr, offset, frame, slot)) {
    return false;
  }
  if (slot.kind != Slot::Kind::Scalar) {
    return fail(IrRunError::Kind::Internal, instr,
                "integer operand is not a scalar");
  }
  out = slot.bits & int_mask(tag_of(operand_at(instr, offset).type));
  return true;
}

bool Interpreter::bind_slot(ir::TypeIdx type,
                            const Slot& from,
                            Slot& to,
                            ir::InstructionIdx instr) {
  const TypeTag tag = tag_of(type);
  if (tag == TypeTag::Void) {
    to = Slot{};
    return true;
  }
  if (ir::is_integer_type(tag)) {
    if (from.kind != Slot::Kind::Scalar) {
      return fail(IrRunError::Kind::Internal, instr,
                  "integer value of a non-scalar");
    }
    to = Slot{Slot::Kind::Scalar, 0, from.bits & int_mask(tag)};
    return true;
  }
  if (ir::is_pointer_type(tag)) {
    if (from.kind != Slot::Kind::Address) {
      return fail(IrRunError::Kind::Internal, instr,
                  "reference value of a non-address");
    }
    to = from;
    return true;
  }
  if (ir::is_float_type(tag)) {
    if (from.kind != Slot::Kind::Scalar) {
      return fail(IrRunError::Kind::Internal, instr,
                  "float value of a non-scalar");
    }
    to = from;
    return true;
  }
  if (from.kind == Slot::Kind::Semantic || from.kind == Slot::Kind::Address) {
    to = from;
    return true;
  }
  return fail(IrRunError::Kind::Unsupported, instr,
              "aggregate value in comp evaluation");
}

bool Interpreter::comp_val_to_slot(ir::TypeIdx type,
                                   const CompVal& value,
                                   Slot& out) {
  const TypeTag tag = tag_of(type);
  if (tag == TypeTag::Void) {
    out = Slot{};
    return true;
  }
  if (ir::is_integer_type(tag)) {
    if (value.value.tag == CompValue::Tag::Bool) {
      out = Slot{Slot::Kind::Scalar, 0,
                 static_cast<u64>(value.value.bool_value ? 1 : 0)};
      return true;
    }
    if (value.value.tag == CompValue::Tag::Int) {
      out = Slot{Slot::Kind::Scalar, 0, value.value.int_value & int_mask(tag)};
      return true;
    }
    return fail(IrRunError::Kind::Unsupported,
                ir::InstructionIdx(base::INVALID_IDX),
                "comp argument is not an integer");
  }
  if (ir::is_pointer_type(tag)) {
    return fail(IrRunError::Kind::Unsupported,
                ir::InstructionIdx(base::INVALID_IDX),
                "reference argument in comp evaluation");
  }
  if (ir::is_float_type(tag)) {
    if (value.value.tag != CompValue::Tag::Float) {
      return fail(IrRunError::Kind::Unsupported,
                  ir::InstructionIdx(base::INVALID_IDX),
                  "comp argument is not an integer");
    }
    out = Slot{Slot::Kind::Scalar, 0,
               tag == TypeTag::F32
                   ? static_cast<u64>(std::bit_cast<u32>(
                         static_cast<f32>(value.value.float_value)))
                   : std::bit_cast<u64>(value.value.float_value)};
    return true;
  }
  return fail(IrRunError::Kind::Unsupported,
              ir::InstructionIdx(base::INVALID_IDX),
              "aggregate argument in comp evaluation");
}

base::Result<CompVal, IrRunError> Interpreter::run(
    ir::FunctionIdx function,
    std::span<const CompVal> args) {
  // The same incompleteness the call path guards against applies to the
  // entry the caller names.
  if (function.idx >= storage_.functions.size()) {
    fail(IrRunError::Kind::Unsupported, ir::InstructionIdx(base::INVALID_IDX),
         "function that is not lowered yet");
    return error_result();
  }
  const ir::Function& fn = storage_.functions[function];
  const ir::Block& entry = storage_.blocks[fn.blocks.head()];
  if (args.size() != entry.block_params.size()) {
    fail(IrRunError::Kind::Internal, ir::InstructionIdx(base::INVALID_IDX),
         "call arity does not match parameters");
    return error_result();
  }
  std::vector<Slot> bound;
  bound.reserve(args.size());
  u32 at = 0;
  for (const ir::BlockParamIdx param_id : entry.block_params) {
    const ir::BlockParam& param = storage_.block_params[param_id];
    Slot slot;
    if (!comp_val_to_slot(param.type, args[at], slot)) {
      return error_result();
    }
    bound.push_back(slot);
    ++at;
  }
  Returned returned;
  if (!execute_function(function, bound, ir::InstructionIdx(base::INVALID_IDX),
                        returned)) {
    return error_result();
  }
  return to_result(returned);
}

bool Interpreter::execute_function(ir::FunctionIdx function,
                                   std::span<const Slot> args,
                                   ir::InstructionIdx at,
                                   Returned& out) {
  if (!spend(at)) {
    return false;
  }
  if (depth_ >= COMP_MAX_CALL_DEPTH) {
    return fail(IrRunError::Kind::Depth, at, "comp call depth exhausted");
  }
  const ir::Function& fn = storage_.functions[function];
  const ir::Block& entry = storage_.blocks[fn.blocks.head()];
  if (args.size() != entry.block_params.size()) {
    return fail(IrRunError::Kind::Internal, at,
                "call arity does not match parameters");
  }
  Frame frame;
  frame.base = reg_base_;
  frame.regs.resize(reg_limit_ > reg_base_ ? reg_limit_ - reg_base_ : 0);
  u32 position = 0;
  for (const ir::BlockParamIdx param_id : entry.block_params) {
    const ir::BlockParam& param = storage_.block_params[param_id];
    Slot bound;
    if (!bind_slot(param.type, args[position], bound, at)) {
      return false;
    }
    frame.at(param.reg.idx) = bound;
    ++position;
  }
  ++depth_;
  const bool ok = execute_blocks(fn, frame, out);
  --depth_;
  return ok;
}

bool Interpreter::execute_blocks(const ir::Function& function,
                                 Frame& frame,
                                 Returned& out) {
  ir::BlockIdx block_idx = function.blocks.head();
  while (true) {
    const ir::Block& block = storage_.blocks[block_idx];
    bool moved = false;
    for (const ir::InstructionIdx instr : block.instrs) {
      jumped_ = false;
      returned_ = false;
      if (!execute_instruction(instr, block_idx, frame)) {
        return false;
      }
      if (returned_) {
        out = returned_value_;
        return true;
      }
      if (jumped_) {
        moved = true;
        break;
      }
    }
    if (!moved) {
      return fail(IrRunError::Kind::Internal, block.instrs.head(),
                  "block without terminator");
    }
    block_idx = jump_target_;
  }
}

bool Interpreter::execute_instruction(ir::InstructionIdx instr,
                                      ir::BlockIdx block,
                                      Frame& frame) {
  const ir::Instruction& ins = storage_.instrs[instr];
  switch (ins.op) {
    case Opcode::Noop: return true;
    case Opcode::InlineAsm:
      // An asm block is a runtime artifact; a comp-time value never
      // carries one.
      return fail(IrRunError::Kind::Unsupported, instr,
                  "inline asm is not evaluable at compile time");
    case Opcode::Move:
    case Opcode::Borrow: {
      if (!ins.dst.is_valid()) {
        return true;
      }
      Slot value;
      if (!resolve_at(instr, 0, frame, value)) {
        return false;
      }
      frame.at(ins.dst.idx) = value;
      return true;
    }
    case Opcode::Drop: return true;
    case Opcode::Alloca: {
      if (!ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "alloca without a destination");
      }
      u64 count = 0;
      if (!resolve_int_at(instr, 0, frame, count)) {
        return false;
      }
      u64 address = 0;
      if (!alloc(reg_type(ins.dst), count, instr, address)) {
        return false;
      }
      frame.at(ins.dst.idx) = Slot{Slot::Kind::Address, 0, 0, address};
      return true;
    }
    case Opcode::Load: {
      if (!ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "load without a destination");
      }
      Slot pointer;
      if (!resolve_at(instr, 0, frame, pointer)) {
        return false;
      }
      if (pointer.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "load from a non-address");
      }
      Slot value;
      if (!read(reg_type(ins.dst), pointer.address, instr, value)) {
        return false;
      }
      frame.at(ins.dst.idx) = value;
      return true;
    }
    case Opcode::Store: {
      Slot value;
      Slot pointer;
      if (!resolve_at(instr, 0, frame, value)) {
        return false;
      }
      if (!resolve_at(instr, 1, frame, pointer)) {
        return false;
      }
      if (pointer.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "store to a non-address");
      }
      return write(operand_at(instr, 0).type, value, pointer.address, instr);
    }
    case Opcode::Memset: {
      Slot pointer;
      u64 byte = 0;
      u64 len = 0;
      if (!resolve_at(instr, 0, frame, pointer) ||
          !resolve_int_at(instr, 1, frame, byte) ||
          !resolve_int_at(instr, 2, frame, len)) {
        return false;
      }
      if (pointer.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "memset to a non-address");
      }
      return write_bytes(pointer.address, len, byte * 0x0101010101010101ULL,
                         instr);
    }
    case Opcode::GetElementPtr: return execute_gep(instr, frame);
    case Opcode::ParametricDrop:
      // The specialization rewrites every one to a concrete end before
      // evaluation; a parametric body never reaches the interpreter
      return fail(IrRunError::Kind::Unsupported, instr,
                  "parametric drop in comp evaluation");
    case Opcode::EnumTagLoad: {
      if (!ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum tag load without a destination");
      }
      Slot place;
      if (!resolve_at(instr, 0, frame, place)) {
        return false;
      }
      if (place.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum tag load of a non-address");
      }
      const ir::TypeIdx enum_ty =
          ir::enum_place_type(storage_, operand_at(instr, 0).type);
      const ir::EnumNiche niche = ir::enum_niche(storage_, enum_ty);
      u64 disc = 0;
      if (ir::enum_is_zst(storage_, enum_ty)) {
        frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, 0};
        return true;
      }
      if (!niche.has) {
        const u64 disc_bytes = ir::enum_tag_width(storage_, enum_ty);
        if (!read_bytes(place.address, disc_bytes, instr, disc)) {
          return false;
        }
      } else {
        // The discriminant lives in the payload's spare pattern
        // : ask whether the slot holds the fieldless spell.
        Slot payload;
        if (!read(niche.slot, place.address, instr, payload)) {
          return false;
        }
        const bool fieldless =
            niche.slot == niche.payload
                ? (payload.kind == Slot::Kind::Address && payload.address == 0)
                : payload.bits > static_cast<u64>(niche.sentinel) - 1;
        disc = fieldless ? niche.fieldless : niche.carrying;
      }
      frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, disc};
      return true;
    }
    case Opcode::EnumTagSet: {
      Slot place;
      u64 tag = 0;
      if (!resolve_at(instr, 0, frame, place)) {
        return false;
      }
      if (place.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum tag set on a non-address");
      }
      if (!resolve_int_at(instr, 1, frame, tag)) {
        return false;
      }
      const ir::TypeIdx enum_ty =
          ir::enum_place_type(storage_, operand_at(instr, 0).type);
      const ir::EnumNiche niche = ir::enum_niche(storage_, enum_ty);
      if (ir::enum_is_zst(storage_, enum_ty)) {
        return true;
      }
      if (!niche.has) {
        const u64 disc_bytes = ir::enum_tag_width(storage_, enum_ty);
        return write_bytes(place.address, disc_bytes, tag, instr);
      }
      if (tag != niche.fieldless) {
        // The carrying variant's payload follows; the tag itself
        // stores nothing.
        return true;
      }
      // The fieldless spell: the payload's spare pattern.
      if (niche.slot == niche.payload) {
        return write_bytes(place.address, layout_of(niche.slot).size, 0, instr);
      }
      return write_bytes(place.address, layout_of(niche.slot).size,
                         niche.sentinel, instr);
    }
    case Opcode::EnumFieldAddr: {
      if (!ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum field address without a destination");
      }
      Slot place;
      u64 variant = 0;
      u64 field = 0;
      if (!resolve_at(instr, 0, frame, place)) {
        return false;
      }
      if (place.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum field address of a non-address");
      }
      if (!resolve_int_at(instr, 1, frame, variant) ||
          !resolve_int_at(instr, 2, frame, field)) {
        return false;
      }
      const ir::TypeIdx enum_ty =
          ir::enum_place_type(storage_, operand_at(instr, 0).type);
      const ir::EnumNiche niche = ir::enum_niche(storage_, enum_ty);
      if (niche.has) {
        // The payload is the slot itself.
        frame.at(ins.dst.idx) = Slot{Slot::Kind::Address, 0, 0, place.address};
        return true;
      }
      const ir::EnumType& shape =
          storage_.enum_types[storage_.types[enum_ty].as_enum()];
      if (variant >= shape.variants.size()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum variant out of range");
      }
      const ir::TypeIdxRange fields =
          storage_.enum_variant_types[shape.variants[static_cast<u32>(variant)]]
              .fields;
      if (field >= fields.size()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "enum field out of range");
      }
      // The slot is `{i32, [carrier; N]}`: the payload area follows the
      // discriminant at the area's alignment, and the field lies within
      // the area.
      const ir::TypeLayout area =
          ir::enum_payload_area(storage_, enum_ty, width_);
      const u64 align_mask = area.align == 0 ? 0 : area.align - 1;
      const u64 disc = ir::enum_tag_width(storage_, enum_ty);
      const u64 area_at = (disc + align_mask) & ~align_mask;
      const u64 at =
          place.address + area_at +
          ir::field_offset(storage_, fields, static_cast<u32>(field), width_);
      frame.at(ins.dst.idx) = Slot{Slot::Kind::Address, 0, 0, at};
      return true;
    }
    case Opcode::IntAdd:
    case Opcode::IntSub:
    case Opcode::IntMul:
    case Opcode::IntAddWrap:
    case Opcode::IntSubWrap:
    case Opcode::IntMulWrap:
    case Opcode::IntDiv:
    case Opcode::UintDiv:
    case Opcode::IntRem:
    case Opcode::UintRem:
    case Opcode::And:
    case Opcode::Or:
    case Opcode::Xor:
    case Opcode::ShiftLeft:
    case Opcode::ArithmeticShiftRight:
    case Opcode::LogicalShiftRight: return execute_binary(instr, frame);
    case Opcode::Not: return execute_not(instr, frame);
    case Opcode::BitReverse: return execute_bit_reverse(instr, frame);
    case Opcode::Eq:
    case Opcode::Ne:
    case Opcode::Le:
    case Opcode::Lt:
    case Opcode::Ge:
    case Opcode::Gt: return execute_compare(instr, frame);
    case Opcode::TypeCast: return execute_cast(instr, frame);
    case Opcode::Select: return execute_select(instr, frame);
    case Opcode::Br: {
      const ir::Operand& target_operand = operand_at(instr, 0);
      if (!target_operand.is<ir::BlockIdx>()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "branch without a target");
      }
      const ir::BlockIdx target = target_operand.as_block();
      const ir::Block& target_block = storage_.blocks[target];
      if (target.idx <= block.idx && !spend(instr)) {
        return false;
      }
      if (ins.operands.size() != 1 + target_block.block_params.size()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "branch arity does not match parameters");
      }
      u32 position = 0;
      for (const ir::BlockParamIdx param_id : target_block.block_params) {
        const ir::BlockParam& param = storage_.block_params[param_id];
        Slot value;
        if (!resolve_at(instr, 1 + position, frame, value)) {
          return false;
        }
        Slot bound;
        if (!bind_slot(param.type, value, bound, instr)) {
          return false;
        }
        frame.at(param.reg.idx) = bound;
        ++position;
      }
      jumped_ = true;
      jump_target_ = target;
      return true;
    }
    case Opcode::CondBr: {
      Slot condition;
      if (!resolve_at(instr, 0, frame, condition)) {
        return false;
      }
      if (condition.kind != Slot::Kind::Scalar) {
        return fail(IrRunError::Kind::Internal, instr,
                    "branch condition is not a scalar");
      }
      const ir::Operand& true_operand = operand_at(instr, 1);
      const ir::Operand& false_operand = operand_at(instr, 2);
      if (!true_operand.is<ir::BlockIdx>() ||
          !false_operand.is<ir::BlockIdx>()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "branch without a target");
      }
      jumped_ = true;
      jump_target_ = condition.bits != 0 ? true_operand.as_block()
                                         : false_operand.as_block();
      return true;
    }
    case Opcode::Call: return execute_call(instr, frame);
    case Opcode::FunctionPointer:
      // An address asked for at compile time: the evaluator has no
      // codegen to answer with.
      return fail(IrRunError::Kind::Unsupported, instr,
                  "a function pointer taken at compile time");
    case Opcode::Ret: {
      returned_value_ = Returned{};
      if (!ins.operands.empty()) {
        Slot value;
        if (!resolve_at(instr, 0, frame, value)) {
          return false;
        }
        returned_value_.slot = value;
        returned_value_.type = operand_at(instr, 0).type;
      } else {
        returned_value_.type = ir::primitive_idx(TypeTag::Void);
      }
      returned_ = true;
      return true;
    }
    case Opcode::Unreachable:
      // The `trap` intrinsic spells a stated unreachable: reaching one
      // is the program's declared behavior, not the evaluator's bug,
      // and the refusal names it so the census counts it.
      return fail(IrRunError::Kind::Unsupported, instr,
                  "a stated unreachable in comp evaluation");
    case Opcode::ElemOffset:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "element offset in comp evaluation");
    case Opcode::ExtractValue:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "aggregate extraction in comp evaluation");
    case Opcode::InsertValue:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "aggregate insertion in comp evaluation");
    case Opcode::Memcopy: {
      Slot dst;
      Slot src;
      u64 len = 0;
      if (!resolve_at(instr, 0, frame, dst) ||
          !resolve_at(instr, 1, frame, src) ||
          !resolve_int_at(instr, 2, frame, len)) {
        return false;
      }
      if (dst.kind != Slot::Kind::Address || src.kind != Slot::Kind::Address) {
        return fail(IrRunError::Kind::Internal, instr,
                    "memory copy of a non-address");
      }
      return copy_bytes(dst.address, src.address, len, instr);
    }
    case Opcode::FAdd:
    case Opcode::FSub:
    case Opcode::FMul:
    case Opcode::FDiv:
    case Opcode::FNeg:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "float arithmetic in comp evaluation");
    case Opcode::TypeSizeOf:
    case Opcode::TypeAlignOf: {
      const ir::TypeTag measured_tag = tag_of(ins.measure);
      if (measured_tag == ir::TypeTag::Const ||
          measured_tag == ir::TypeTag::Param) {
        return fail(IrRunError::Kind::Unsupported, instr,
                    "type query in comp evaluation");
      }
      const ir::TypeLayout measured = layout_of(ins.measure);
      const u64 value =
          ins.op == ir::Opcode::TypeSizeOf ? measured.size : measured.align;
      if (ins.dst.is_valid()) {
        frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, value};
      }
      return true;
    }
    case Opcode::Switch:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "switch in comp evaluation");
    case Opcode::AtomicLoad:
    case Opcode::AtomicStore:
    case Opcode::AtomicRmw:
    case Opcode::AtomicCompareExchange:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "atomic operation in comp evaluation");
    case Opcode::Fence:
      return fail(IrRunError::Kind::Unsupported, instr,
                  "fence in comp evaluation");
    case Opcode::CompValue: {
      u64 index = 0;
      if (!resolve_int_at(instr, 0, frame, index)) {
        return fail(IrRunError::Kind::Unsupported, instr,
                    "comp value without a side-table entry");
      }
      if (!ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "comp value without a destination");
      }
      frame.at(ins.dst.idx) =
          Slot{Slot::Kind::Semantic, static_cast<u32>(index)};
      return true;
    }
    case Opcode::CompStrByte: {
      if (ins.operands.size() < 2 || !ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "comp string byte needs a string and an index");
      }
      Slot string_slot;
      const CompVal* string_value = nullptr;
      if (!resolve_at(instr, 0, frame, string_slot) ||
          string_slot.kind != Slot::Kind::Semantic ||
          (string_value = semantic_value(string_slot)) == nullptr) {
        return fail(IrRunError::Kind::Internal, instr,
                    "comp string byte without a string value");
      }
      const CompValue& value = string_value->value;
      if (value.tag != CompValue::Tag::Str) {
        return fail(IrRunError::Kind::Internal, instr,
                    "comp string byte on a non-string value");
      }
      const std::string_view bytes = comp::string_bytes(value, strings_);
      u64 index = 0;
      if (!resolve_int_at(instr, 1, frame, index) || index >= bytes.size()) {
        return fail(IrRunError::Kind::OutOfBounds, instr,
                    "comp string byte index out of bounds");
      }
      frame.at(ins.dst.idx) =
          Slot{Slot::Kind::Scalar, 0,
               static_cast<u8>(bytes[static_cast<usize>(index)])};
      return true;
    }
    case Opcode::CompStrSlice: {
      if (ins.operands.size() < 3 || !ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "comp string slice needs a string and two indexes");
      }
      Slot string_slot;
      const CompVal* string_value = nullptr;
      if (!resolve_at(instr, 0, frame, string_slot) ||
          string_slot.kind != Slot::Kind::Semantic ||
          (string_value = semantic_value(string_slot)) == nullptr ||
          string_value->value.tag != CompValue::Tag::Str) {
        return fail(IrRunError::Kind::Internal, instr,
                    "comp string slice without a string value");
      }
      const CompValue& source = string_value->value;
      const std::string_view bytes = comp::string_bytes(source, strings_);
      u64 start = 0;
      u64 end = 0;
      if (!resolve_int_at(instr, 1, frame, start) ||
          !resolve_int_at(instr, 2, frame, end) || start > end ||
          end > bytes.size()) {
        return fail(IrRunError::Kind::OutOfBounds, instr,
                    "comp string byte index out of bounds");
      }
      const auto boundary = [&bytes](u64 at) {
        return at == 0 || at == bytes.size() ||
               (static_cast<u8>(bytes[static_cast<usize>(at)]) & 0xC0u) !=
                   0x80u;
      };
      if (!boundary(start) || !boundary(end)) {
        return fail(IrRunError::Kind::Unsupported, instr,
                    "slice not on a scalar boundary");
      }
      CompVal sliced;
      sliced.type = reg_type(ins.dst);
      sliced.value.tag = CompValue::Tag::Str;
      if (source.str_id == str::INVALID_STRING_POOL_ID) {
        sliced.value.owned_str = std::string(bytes.substr(
            static_cast<usize>(start), static_cast<usize>(end - start)));
      } else {
        sliced.value.str_id = source.str_id;
        sliced.value.str_offset = static_cast<u32>(source.str_offset + start);
        sliced.value.str_length = static_cast<u32>(end - start);
      }
      runtime_values_.push_back(std::move(sliced));
      frame.at(ins.dst.idx) = Slot{
          Slot::Kind::Semantic,
          static_cast<u32>(comp_values_.size() + runtime_values_.size() - 1)};
      return true;
    }
    case Opcode::CompMakeVariant: {
      if (ins.operands.size() < 1 || !ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "variant construction needs a tag");
      }
      u64 variant = 0;
      if (!resolve_int_at(instr, 0, frame, variant)) {
        return fail(IrRunError::Kind::Internal, instr,
                    "variant construction without a tag");
      }
      CompVal made;
      made.type = reg_type(ins.dst);
      made.value.tag = CompValue::Tag::Enum;
      made.value.variant = static_cast<u32>(variant);
      for (u32 i = 1; i < ins.operands.size(); ++i) {
        Slot field_slot;
        if (!resolve_at(instr, i, frame, field_slot)) {
          return false;
        }
        CompValue field;
        if (field_slot.kind == Slot::Kind::Semantic) {
          const CompVal* value = semantic_value(field_slot);
          if (value == nullptr) {
            return fail(IrRunError::Kind::Internal, instr,
                        "variant field without a semantic value");
          }
          field = value->value;
        } else {
          const ir::TypeIdx type = operand_at(instr, i).type;
          const TypeTag tag = tag_of(type);
          u64 bits = field_slot.bits;
          if (field_slot.kind == Slot::Kind::Address) {
            Slot loaded;
            if (!read(type, field_slot.address, instr, loaded) ||
                loaded.kind != Slot::Kind::Scalar) {
              return fail(IrRunError::Kind::Internal, instr,
                          "variant field is not a scalar");
            }
            bits = loaded.bits;
          } else if (field_slot.kind != Slot::Kind::Scalar) {
            return fail(IrRunError::Kind::Internal, instr,
                        "variant field of an unsupported slot kind");
          }
          field.tag =
              tag == TypeTag::I1 ? CompValue::Tag::Bool : CompValue::Tag::Int;
          field.int_value = bits & int_mask(tag);
          field.bool_value = bits != 0;
        }
        made.value.fields.push_back(std::move(field));
      }
      runtime_values_.push_back(std::move(made));
      frame.at(ins.dst.idx) = Slot{
          Slot::Kind::Semantic,
          static_cast<u32>(comp_values_.size() + runtime_values_.size() - 1)};
      return true;
    }
    case Opcode::CompStrLen: {
      if (ins.operands.size() < 1 || !ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "string length needs a string value");
      }
      Slot slot;
      const CompVal* value = nullptr;
      if (!resolve_at(instr, 0, frame, slot) ||
          slot.kind != Slot::Kind::Semantic ||
          (value = semantic_value(slot)) == nullptr ||
          value->value.tag != CompValue::Tag::Str) {
        return fail(IrRunError::Kind::Internal, instr,
                    "string length without a string value");
      }
      frame.at(ins.dst.idx) =
          Slot{Slot::Kind::Scalar, 0,
               comp::string_bytes(value->value, strings_).size()};
      return true;
    }
    case Opcode::CompVariantTag: {
      if (ins.operands.size() < 1 || !ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "variant tag needs a semantic value");
      }
      Slot slot;
      const CompVal* value = nullptr;
      if (!resolve_at(instr, 0, frame, slot) ||
          slot.kind != Slot::Kind::Semantic ||
          (value = semantic_value(slot)) == nullptr ||
          value->value.tag != CompValue::Tag::Enum) {
        return fail(IrRunError::Kind::Internal, instr,
                    "variant tag without an enum value");
      }
      frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, value->value.variant};
      return true;
    }
    case Opcode::CompField:
    case Opcode::CompArrayIndex: {
      const bool array = ins.op == Opcode::CompArrayIndex;
      if (ins.operands.size() < 2 || !ins.dst.is_valid()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "semantic element access needs two operands");
      }
      Slot slot;
      const CompVal* aggregate = nullptr;
      if (!resolve_at(instr, 0, frame, slot) ||
          slot.kind != Slot::Kind::Semantic ||
          (aggregate = semantic_value(slot)) == nullptr ||
          ((array && aggregate->value.tag != CompValue::Tag::Array) ||
           (!array && aggregate->value.tag != CompValue::Tag::Enum &&
            aggregate->value.tag != CompValue::Tag::Struct &&
            aggregate->value.tag != CompValue::Tag::Tuple))) {
        return fail(IrRunError::Kind::Internal, instr,
                    "semantic aggregate access on a wrong value");
      }
      u64 index = 0;
      if (!resolve_int_at(instr, 1, frame, index) ||
          index >= aggregate->value.fields.size()) {
        return fail(IrRunError::Kind::OutOfBounds, instr,
                    "semantic field index out of bounds");
      }
      const CompValue& field =
          aggregate->value.fields[static_cast<usize>(index)];
      const ir::TypeIdx field_type = reg_type(ins.dst);
      if (field.tag == CompValue::Tag::Int ||
          field.tag == CompValue::Tag::Bool) {
        const u64 bits = field.tag == CompValue::Tag::Bool
                             ? (field.bool_value ? 1u : 0u)
                             : field.int_value;
        frame.at(ins.dst.idx) =
            Slot{Slot::Kind::Scalar, 0, bits & int_mask(tag_of(field_type))};
        return true;
      }
      CompVal result;
      result.type = field_type;
      result.value = field;
      runtime_values_.push_back(std::move(result));
      frame.at(ins.dst.idx) = Slot{
          Slot::Kind::Semantic,
          static_cast<u32>(comp_values_.size() + runtime_values_.size() - 1)};
      return true;
    }
  }
  return fail(IrRunError::Kind::Internal, instr, "unknown opcode");
}

bool Interpreter::execute_gep(ir::InstructionIdx instr, Frame& frame) {
  const ir::Instruction& ins = storage_.instrs[instr];
  if (ins.operands.size() < 2) {
    return fail(IrRunError::Kind::Internal, instr,
                "getelementptr without an index");
  }
  Slot base;
  if (!resolve_at(instr, 0, frame, base)) {
    return false;
  }
  if (base.kind != Slot::Kind::Address) {
    return fail(IrRunError::Kind::Internal, instr,
                "getelementptr of a non-address");
  }
  ir::TypeIdx current = operand_at(instr, 0).type;
  if (ir::is_pointer_type(tag_of(current))) {
    current = pointee_of(current);
  }
  u64 offset = base.address;
  for (u32 index_at = 1; index_at < ins.operands.size(); ++index_at) {
    u64 index = 0;
    if (!resolve_int_at(instr, index_at, frame, index)) {
      return false;
    }
    if (index_at == 1) {
      offset += index * layout_of(current).size;
      continue;
    }
    const TypeTag tag = tag_of(current);
    if (tag == TypeTag::Struct) {
      const ir::StructType& shape =
          storage_.struct_types[storage_.types[current].as_struct()];
      const ir::TypeIdxRange fields = shape.fields;
      if (index >= fields.size()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "getelementptr field out of range");
      }
      const auto hints = ir::field_hints_of(storage_, shape);
      offset += ir::field_offset(storage_, fields, static_cast<u32>(index),
                                 width_, hints.first, hints.second);
      current = fields[static_cast<u32>(index)];
      continue;
    }
    if (tag == TypeTag::Tuple) {
      const ir::TypeIdxRange elements =
          storage_.tuple_types[storage_.types[current].as_tuple()].elements;
      if (index >= elements.size()) {
        return fail(IrRunError::Kind::Internal, instr,
                    "getelementptr element out of range");
      }
      offset +=
          ir::field_offset(storage_, elements, static_cast<u32>(index), width_);
      current = elements[static_cast<u32>(index)];
      continue;
    }
    if (tag == TypeTag::Array) {
      const ir::ArrayType& array =
          storage_.array_types[storage_.types[current].as_array()];
      offset += index * layout_of(array.element).size;
      current = array.element;
      continue;
    }
    return fail(IrRunError::Kind::Unsupported, instr,
                "getelementptr through a non-aggregate in comp evaluation");
  }
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) = Slot{Slot::Kind::Address, 0, 0, offset};
  }
  return true;
}

bool Interpreter::execute_binary(ir::InstructionIdx instr, Frame& frame) {
  const ir::Instruction& ins = storage_.instrs[instr];
  Slot lhs;
  Slot rhs;
  if (!resolve_at(instr, 0, frame, lhs) || !resolve_at(instr, 1, frame, rhs)) {
    return false;
  }
  const TypeTag tag = tag_of(operand_at(instr, 0).type);
  if (!ir::is_integer_type(tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "arithmetic on a non-integer in comp evaluation");
  }
  if (lhs.kind != Slot::Kind::Scalar || rhs.kind != Slot::Kind::Scalar) {
    return fail(IrRunError::Kind::Internal, instr,
                "integer operand is not a scalar");
  }
  const u64 left = lhs.bits & int_mask(tag);
  const u64 right = rhs.bits & int_mask(tag);
  u64 result = 0;
  switch (ins.op) {
    case Opcode::IntAdd:
      if (add_overflows(left, right, tag)) {
        return fail(IrRunError::Kind::Overflow, instr,
                    "integer overflow in comp evaluation");
      }
      result = left + right;
      break;
    case Opcode::IntAddWrap: result = left + right; break;
    case Opcode::IntSub:
      if (sub_overflows(left, right, tag)) {
        return fail(IrRunError::Kind::Overflow, instr,
                    "integer overflow in comp evaluation");
      }
      result = left - right;
      break;
    case Opcode::IntSubWrap: result = left - right; break;
    case Opcode::IntMul:
      if (mul_overflows(left, right, tag)) {
        return fail(IrRunError::Kind::Overflow, instr,
                    "integer overflow in comp evaluation");
      }
      result = left * right;
      break;
    case Opcode::IntMulWrap: result = left * right; break;
    case Opcode::And: result = left & right; break;
    case Opcode::Or: result = left | right; break;
    case Opcode::Xor: result = left ^ right; break;
    case Opcode::ShiftLeft: {
      const u64 amount = right & ((static_cast<u64>(int_bytes(tag)) * 8) - 1);
      result = left << amount;
      break;
    }
    case Opcode::LogicalShiftRight: {
      const u64 amount = right & ((static_cast<u64>(int_bytes(tag)) * 8) - 1);
      result = left >> amount;
      break;
    }
    case Opcode::ArithmeticShiftRight: {
      const u64 amount = right & ((static_cast<u64>(int_bytes(tag)) * 8) - 1);
      result = is_signed(tag)
                   ? static_cast<u64>(sign_extend(left, tag) >> amount)
                   : (left >> amount);
      break;
    }
    case Opcode::IntDiv:
    case Opcode::IntRem:
    case Opcode::UintDiv:
    case Opcode::UintRem: {
      if (right == 0) {
        return fail(IrRunError::Kind::DivisionByZero, instr,
                    "division by zero in comp evaluation");
      }
      if (ins.op == Opcode::UintDiv || ins.op == Opcode::UintRem) {
        result = ins.op == Opcode::UintDiv ? left / right : left % right;
        break;
      }
      const i64 signed_left = sign_extend(left, tag);
      const i64 signed_right = sign_extend(right, tag);
      constexpr i64 MIN = static_cast<i64>(static_cast<u64>(1) << 63);
      if (signed_left == MIN && signed_right == -1 && int_bytes(tag) == 8) {
        // `MIN / -1` wraps to `MIN`; `MIN % -1` is zero.
        result = ins.op == Opcode::IntDiv ? static_cast<u64>(MIN) : 0;
        break;
      }
      result = ins.op == Opcode::IntDiv
                   ? static_cast<u64>(signed_left / signed_right)
                   : static_cast<u64>(signed_left % signed_right);
      break;
    }
    default:
      return fail(IrRunError::Kind::Internal, instr,
                  "opcode is not a binary operation");
  }
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, result & int_mask(tag)};
  }
  return true;
}

bool Interpreter::execute_not(ir::InstructionIdx instr, Frame& frame) {
  Slot value;
  if (!resolve_at(instr, 0, frame, value)) {
    return false;
  }
  const TypeTag tag = tag_of(operand_at(instr, 0).type);
  if (!ir::is_integer_type(tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "bitwise not on a non-integer in comp evaluation");
  }
  if (value.kind != Slot::Kind::Scalar) {
    return fail(IrRunError::Kind::Internal, instr,
                "integer operand is not a scalar");
  }
  const ir::Instruction& ins = storage_.instrs[instr];
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) =
        Slot{Slot::Kind::Scalar, 0, ~value.bits & int_mask(tag)};
  }
  return true;
}

bool Interpreter::execute_bit_reverse(ir::InstructionIdx instr, Frame& frame) {
  Slot value;
  if (!resolve_at(instr, 0, frame, value)) {
    return false;
  }
  const TypeTag tag = tag_of(operand_at(instr, 0).type);
  if (!ir::is_integer_type(tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "bit reverse on a non-integer in comp evaluation");
  }
  if (value.kind != Slot::Kind::Scalar) {
    return fail(IrRunError::Kind::Internal, instr,
                "integer operand is not a scalar");
  }
  const u32 width = int_width_bits(tag);
  const u64 bits = value.bits & int_mask(tag);
  u64 reversed = 0;
  for (u32 i = 0; i < width; ++i) {
    if (((bits >> i) & 1) != 0) {
      reversed |= static_cast<u64>(1) << (width - 1 - i);
    }
  }
  const ir::Instruction& ins = storage_.instrs[instr];
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, reversed};
  }
  return true;
}

bool Interpreter::execute_compare(ir::InstructionIdx instr, Frame& frame) {
  Slot lhs;
  Slot rhs;
  if (!resolve_at(instr, 0, frame, lhs) || !resolve_at(instr, 1, frame, rhs)) {
    return false;
  }
  const ir::Instruction& ins = storage_.instrs[instr];
  const TypeTag tag = tag_of(operand_at(instr, 0).type);
  bool outcome = false;
  if (ir::is_integer_type(tag)) {
    if (lhs.kind != Slot::Kind::Scalar || rhs.kind != Slot::Kind::Scalar) {
      return fail(IrRunError::Kind::Internal, instr,
                  "integer operand is not a scalar");
    }
    const u64 left = lhs.bits & int_mask(tag);
    const u64 right = rhs.bits & int_mask(tag);
    switch (ins.op) {
      case Opcode::Eq: outcome = left == right; break;
      case Opcode::Ne: outcome = left != right; break;
      case Opcode::Le:
      case Opcode::Lt:
      case Opcode::Ge:
      case Opcode::Gt:
        if (is_signed(tag)) {
          const i64 signed_left = sign_extend(left, tag);
          const i64 signed_right = sign_extend(right, tag);
          outcome = ins.op == Opcode::Le   ? signed_left <= signed_right
                    : ins.op == Opcode::Lt ? signed_left < signed_right
                    : ins.op == Opcode::Ge ? signed_left >= signed_right
                                           : signed_left > signed_right;
        } else {
          outcome = ins.op == Opcode::Le   ? left <= right
                    : ins.op == Opcode::Lt ? left < right
                    : ins.op == Opcode::Ge ? left >= right
                                           : left > right;
        }
        break;
      default:
        return fail(IrRunError::Kind::Internal, instr,
                    "opcode is not a comparison");
    }
  } else if (ir::is_pointer_type(tag)) {
    if (ins.op != Opcode::Eq && ins.op != Opcode::Ne) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "ordering of references in comp evaluation");
    }
    if (lhs.kind != Slot::Kind::Address || rhs.kind != Slot::Kind::Address) {
      return fail(IrRunError::Kind::Internal, instr,
                  "reference operand is not an address");
    }
    const bool equal = lhs.address == rhs.address;
    outcome = ins.op == Opcode::Eq ? equal : !equal;
  } else if (ir::is_float_type(tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "float comparison in comp evaluation");
  } else {
    return fail(IrRunError::Kind::Unsupported, instr,
                "comparison of a non-integer in comp evaluation");
  }
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) =
        Slot{Slot::Kind::Scalar, 0, static_cast<u64>(outcome ? 1 : 0)};
  }
  return true;
}

bool Interpreter::execute_cast(ir::InstructionIdx instr, Frame& frame) {
  const ir::Instruction& ins = storage_.instrs[instr];
  if (!ins.dst.is_valid()) {
    return fail(IrRunError::Kind::Internal, instr,
                "cast without a destination");
  }
  Slot source;
  if (!resolve_at(instr, 0, frame, source)) {
    return false;
  }
  const ir::TypeIdx source_type = operand_at(instr, 0).type;
  const ir::TypeIdx target_type = reg_type(ins.dst);
  const TypeTag source_tag = tag_of(source_type);
  const TypeTag target_tag = tag_of(target_type);
  if (source_tag == target_tag) {
    frame.at(ins.dst.idx) = source;
    return true;
  }
  if (ir::is_integer_type(source_tag) && ir::is_integer_type(target_tag)) {
    if (source.kind != Slot::Kind::Scalar) {
      return fail(IrRunError::Kind::Internal, instr,
                  "integer operand is not a scalar");
    }
    u64 bits = source.bits & int_mask(source_tag);
    if (is_signed(source_tag)) {
      // A signed value extends by its own sign to the full word before
      // the target width keeps the low bits, so widening preserves it.
      bits = static_cast<u64>(sign_extend(bits, source_tag));
    }
    if (target_tag == TypeTag::I1) {
      bits = bits != 0 ? 1 : 0;
    } else {
      bits &= int_mask(target_tag);
    }
    frame.at(ins.dst.idx) = Slot{Slot::Kind::Scalar, 0, bits};
    return true;
  }
  if (ir::is_pointer_type(source_tag) && ir::is_pointer_type(target_tag)) {
    if (source.kind != Slot::Kind::Address) {
      return fail(IrRunError::Kind::Internal, instr,
                  "reference operand is not an address");
    }
    if (layout_of(source_type).size != word_bytes() ||
        layout_of(target_type).size != word_bytes()) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "cast of a fat reference in comp evaluation");
    }
    frame.at(ins.dst.idx) = source;
    return true;
  }
  if (ir::is_float_type(source_tag) || ir::is_float_type(target_tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "float cast in comp evaluation");
  }
  if (ir::is_pointer_type(source_tag) || ir::is_pointer_type(target_tag)) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "cast between a reference and an integer in comp evaluation");
  }
  return fail(IrRunError::Kind::Unsupported, instr,
              "cast between these types in comp evaluation");
}

bool Interpreter::execute_select(ir::InstructionIdx instr, Frame& frame) {
  Slot condition;
  Slot on_true;
  Slot on_false;
  if (!resolve_at(instr, 0, frame, condition) ||
      !resolve_at(instr, 1, frame, on_true) ||
      !resolve_at(instr, 2, frame, on_false)) {
    return false;
  }
  if (condition.kind != Slot::Kind::Scalar) {
    return fail(IrRunError::Kind::Internal, instr,
                "select condition is not a scalar");
  }
  if (on_true.kind != on_false.kind) {
    return fail(IrRunError::Kind::Internal, instr,
                "select of different value kinds");
  }
  const ir::Instruction& ins = storage_.instrs[instr];
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) = condition.bits != 0 ? on_true : on_false;
  }
  return true;
}

bool Interpreter::execute_call(ir::InstructionIdx instr, Frame& frame) {
  const ir::Instruction& ins = storage_.instrs[instr];
  const ir::Operand& callee = operand_at(instr, 0);
  if (callee.is<ir::ExternalFunctionIdx>()) {
    const ir::ExternalFunction& external =
        storage_.external_functions[callee.as_external_function()];
    const std::string_view name = strings_.get(external.meta.name);
    if (name == symbol::runtime_symbol("panic")) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "call to panic in comp evaluation");
    }
    if (name == symbol::runtime_symbol("alloc")) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "allocation in comp evaluation");
    }
    if (name == symbol::runtime_symbol("dealloc")) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "deallocation in comp evaluation");
    }
    return fail(IrRunError::Kind::Unsupported, instr,
                "call to a runtime function in comp evaluation");
  }
  if (!callee.is<ir::FunctionIdx>()) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "indirect call in comp evaluation");
  }
  const ir::FunctionIdx target = callee.as_function();
  // A caller may hold storage that is still being built (the lowering's
  // seam asks mid-pass), so a target without a function record yet is
  // refused rather than read. A finished, verified storage can never
  // take this path.
  if (target.idx >= storage_.functions.size()) {
    return fail(IrRunError::Kind::Unsupported, instr,
                "call to a function that is not lowered yet");
  }
  const ir::Function& fn = storage_.functions[target];
  const ir::Block& entry = storage_.blocks[fn.blocks.head()];
  if (ins.operands.size() - 1 != entry.block_params.size()) {
    return fail(IrRunError::Kind::Internal, instr,
                "call arity does not match parameters");
  }
  std::vector<Slot> args;
  args.reserve(entry.block_params.size());
  for (u32 offset = 1; offset < ins.operands.size(); ++offset) {
    Slot value;
    if (!resolve_at(instr, offset, frame, value)) {
      return false;
    }
    args.push_back(value);
  }
  Returned returned;
  call_stack_.push_back(instr);
  const bool called = execute_function(target, args, instr, returned);
  call_stack_.pop_back();
  if (!called) {
    return false;
  }
  // The callee's terminator left its flow in the shared slots; this call
  // is not itself a return or a branch of the caller.
  jumped_ = false;
  returned_ = false;
  if (ins.dst.is_valid()) {
    frame.at(ins.dst.idx) = returned.slot;
  }
  return true;
}

// A zero-sized value has no bytes to read: its shape is fixed by its
// type. The checker builds the same canonical value from the AST, so
// reading it back must use the same spelling (unit is an empty tuple).
bool Interpreter::zero_sized_value(ir::TypeIdx type, CompValue& out) {
  const ir::TypeTag tag = tag_of(type);
  switch (tag) {
    case ir::TypeTag::Void: out.tag = CompValue::Tag::Tuple; return true;
    case ir::TypeTag::Struct: {
      const ir::StructType& shape =
          storage_.struct_types[storage_.types[type].as_struct()];
      out.tag = CompValue::Tag::Struct;
      for (const ir::TypeIdx field : shape.fields) {
        CompValue value;
        if (!zero_sized_value(field, value)) {
          return false;
        }
        out.fields.push_back(std::move(value));
      }
      return true;
    }
    case ir::TypeTag::Tuple: {
      const ir::TupleType& shape =
          storage_.tuple_types[storage_.types[type].as_tuple()];
      out.tag = CompValue::Tag::Tuple;
      for (const ir::TypeIdx field : shape.elements) {
        CompValue value;
        if (!zero_sized_value(field, value)) {
          return false;
        }
        out.fields.push_back(std::move(value));
      }
      return true;
    }
    case ir::TypeTag::Array: {
      const ir::ArrayType& shape =
          storage_.array_types[storage_.types[type].as_array()];
      out.tag = CompValue::Tag::Array;
      for (u64 i = 0; i < shape.count; ++i) {
        CompValue value;
        if (!zero_sized_value(shape.element, value)) {
          return false;
        }
        out.fields.push_back(std::move(value));
      }
      return true;
    }
    case ir::TypeTag::Enum: {
      const ir::EnumType& shape =
          storage_.enum_types[storage_.types[type].as_enum()];
      if (!ir::enum_is_zst(storage_, type) || shape.variants.empty()) {
        return fail(IrRunError::Kind::Unsupported,
                    ir::InstructionIdx(base::INVALID_IDX),
                    "enum variant in comp evaluation");
      }
      const ir::EnumVariantType& only =
          storage_.enum_variant_types[shape.variants.head()];
      out.tag = CompValue::Tag::Enum;
      out.variant = 0;
      for (const ir::TypeIdx field : only.fields) {
        CompValue value;
        if (!zero_sized_value(field, value)) {
          return false;
        }
        out.fields.push_back(std::move(value));
      }
      return true;
    }
    default:
      return fail(IrRunError::Kind::Unsupported,
                  ir::InstructionIdx(base::INVALID_IDX),
                  "zero-sized value in comp evaluation");
  }
}

bool Interpreter::write_value(ir::TypeIdx type,
                              u64 address,
                              const CompValue& value,
                              ir::InstructionIdx instr) {
  const TypeTag tag = tag_of(type);
  if (tag == TypeTag::Void) {
    return true;
  }
  if (tag == TypeTag::Str) {
    if (value.tag != CompValue::Tag::Str) {
      return fail(IrRunError::Kind::Internal, instr,
                  "string store of a non-string value");
    }
    CompVal stored;
    stored.type = type;
    stored.value = value;
    semantic_memory_[address][type.idx] = std::move(stored);
    return true;
  }
  if (ir::is_integer_type(tag)) {
    const u64 bits = value.tag == CompValue::Tag::Bool
                         ? (value.bool_value ? 1u : 0u)
                         : value.int_value;
    return write_bytes(address, layout_of(type).size, bits & int_mask(tag),
                       instr);
  }
  if (tag == TypeTag::Struct || tag == TypeTag::Tuple) {
    ir::TypeIdxRange fields;
    const ir::TypeLayoutHints* hints = nullptr;
    u32 hint_count = 0;
    if (tag == TypeTag::Struct) {
      const ir::StructType& shape =
          storage_.struct_types[storage_.types[type].as_struct()];
      fields = shape.fields;
      const auto [found, count] = ir::field_hints_of(storage_, shape);
      hints = found;
      hint_count = count;
    } else {
      fields = storage_.tuple_types[storage_.types[type].as_tuple()].elements;
    }
    if (fields.size() != value.fields.size()) {
      return fail(IrRunError::Kind::Internal, instr,
                  "aggregate store arity mismatch");
    }
    for (u32 i = 0; i < fields.size(); ++i) {
      const u64 at = address + ir::field_offset(storage_, fields, i, width_,
                                                hints, hint_count);
      if (!write_value(fields[i], at, value.fields[i], instr)) {
        return false;
      }
    }
    return true;
  }
  if (tag == TypeTag::Array) {
    const ir::ArrayType& shape =
        storage_.array_types[storage_.types[type].as_array()];
    if (shape.count != value.fields.size()) {
      return fail(IrRunError::Kind::Internal, instr,
                  "array store arity mismatch");
    }
    for (u64 i = 0; i < shape.count; ++i) {
      const u64 at = address + i * layout_of(shape.element).size;
      if (!write_value(shape.element, at, value.fields[static_cast<usize>(i)],
                       instr)) {
        return false;
      }
    }
    return true;
  }
  if (tag == TypeTag::Enum) {
    if (ir::enum_is_zst(storage_, type)) {
      return true;
    }
    if (ir::enum_niche(storage_, type).has) {
      return fail(IrRunError::Kind::Unsupported, instr,
                  "niche enum in comp evaluation");
    }
    const u64 tag_bytes = ir::enum_tag_width(storage_, type);
    if (!write_bytes(address, tag_bytes, value.variant, instr)) {
      return false;
    }
    const ir::EnumType& shape =
        storage_.enum_types[storage_.types[type].as_enum()];
    if (value.variant >= shape.variants.size()) {
      return fail(IrRunError::Kind::Internal, instr,
                  "enum store variant out of range");
    }
    const ir::TypeIdxRange fields =
        storage_.enum_variant_types[shape.variants[value.variant]].fields;
    if (fields.size() != value.fields.size()) {
      return fail(IrRunError::Kind::Internal, instr,
                  "enum store arity mismatch");
    }
    const ir::TypeLayout area = ir::enum_payload_area(storage_, type, width_);
    const u64 align_mask = area.align == 0 ? 0 : area.align - 1;
    const u64 area_at = (tag_bytes + align_mask) & ~align_mask;
    for (u32 i = 0; i < fields.size(); ++i) {
      const u64 at =
          address + area_at + ir::field_offset(storage_, fields, i, width_);
      if (!write_value(fields[i], at, value.fields[i], instr)) {
        return false;
      }
    }
    return true;
  }
  return fail(IrRunError::Kind::Unsupported, instr,
              "string store in comp evaluation");
}

bool Interpreter::read_value(ir::TypeIdx type, u64 address, CompValue& out) {
  const TypeTag tag = tag_of(type);
  if (tag == TypeTag::Void) {
    out = CompValue{};
    out.tag = CompValue::Tag::Void;
    return true;
  }
  if (tag == TypeTag::Str) {
    const auto found = semantic_memory_.find(address);
    if (found == semantic_memory_.end()) {
      return fail(IrRunError::Kind::Internal,
                  ir::InstructionIdx(base::INVALID_IDX),
                  "string load without a stored semantic value");
    }
    const auto by_type = found->second.find(type.idx);
    if (by_type == found->second.end()) {
      return fail(IrRunError::Kind::Internal,
                  ir::InstructionIdx(base::INVALID_IDX),
                  "string load without a stored semantic value");
    }
    out = by_type->second.value;
    return true;
  }
  if (ir::is_integer_type(tag)) {
    u64 bits = 0;
    if (!read_bytes(address, layout_of(type).size,
                    ir::InstructionIdx(base::INVALID_IDX), bits)) {
      return false;
    }
    out.tag = tag == TypeTag::I1 ? CompValue::Tag::Bool : CompValue::Tag::Int;
    if (tag == TypeTag::I1) {
      out.bool_value = bits != 0;
    } else {
      out.int_value = bits & int_mask(tag);
    }
    return true;
  }
  const ir::EnumType* enum_shape = nullptr;
  if (tag == TypeTag::Enum) {
    enum_shape = &storage_.enum_types[storage_.types[type].as_enum()];
    if (ir::enum_is_zst(storage_, type)) {
      return zero_sized_value(type, out);
    }
    const ir::EnumNiche niche = ir::enum_niche(storage_, type);
    if (niche.has) {
      return fail(IrRunError::Kind::Unsupported,
                  ir::InstructionIdx(base::INVALID_IDX),
                  "niche enum in comp evaluation");
    }
    const u64 tag_bytes = ir::enum_tag_width(storage_, type);
    u64 disc = 0;
    if (!read_bytes(address, tag_bytes, ir::InstructionIdx(base::INVALID_IDX),
                    disc)) {
      return false;
    }
    if (disc >= enum_shape->variants.size()) {
      return fail(IrRunError::Kind::Unsupported,
                  ir::InstructionIdx(base::INVALID_IDX),
                  "enum variant in comp evaluation");
    }
    const ir::TypeIdxRange fields =
        storage_
            .enum_variant_types[enum_shape->variants[static_cast<u32>(disc)]]
            .fields;
    const ir::TypeLayout area = ir::enum_payload_area(storage_, type, width_);
    const u64 align_mask = area.align == 0 ? 0 : area.align - 1;
    const u64 area_at = (tag_bytes + align_mask) & ~align_mask;
    out.tag = CompValue::Tag::Enum;
    out.variant = static_cast<u32>(disc);
    for (u32 i = 0; i < fields.size(); ++i) {
      const u64 at =
          address + area_at + ir::field_offset(storage_, fields, i, width_);
      CompValue field;
      if (!read_value(fields[i], at, field)) {
        return false;
      }
      out.fields.push_back(std::move(field));
    }
    return true;
  }
  // Struct and tuple fields are laid out consecutively by field_offset.
  ir::TypeIdxRange fields;
  const ir::TypeLayoutHints* hints = nullptr;
  u32 hint_count = 0;
  if (tag == TypeTag::Struct) {
    const ir::StructType& shape =
        storage_.struct_types[storage_.types[type].as_struct()];
    fields = shape.fields;
    const auto [found, count] = ir::field_hints_of(storage_, shape);
    hints = found;
    hint_count = count;
  } else if (tag == TypeTag::Tuple) {
    fields = storage_.tuple_types[storage_.types[type].as_tuple()].elements;
  } else if (tag == TypeTag::Array) {
    // An array's fields come from its repeated element.
    const ir::ArrayType& array =
        storage_.array_types[storage_.types[type].as_array()];
    for (u64 i = 0; i < array.count; ++i) {
      CompValue element;
      const u64 offset = i * layout_of(array.element).size;
      if (!read_value(array.element, address + offset, element)) {
        return false;
      }
      out.fields.push_back(std::move(element));
    }
    out.tag = CompValue::Tag::Array;
    return true;
  } else {
    return fail(IrRunError::Kind::Unsupported,
                ir::InstructionIdx(base::INVALID_IDX),
                "aggregate value in comp evaluation");
  }
  for (u32 i = 0; i < fields.size(); ++i) {
    const u64 offset =
        ir::field_offset(storage_, fields, i, width_, hints, hint_count);
    CompValue field;
    if (!read_value(fields[i], address + offset, field)) {
      return false;
    }
    out.fields.push_back(std::move(field));
  }
  out.tag =
      tag == TypeTag::Struct ? CompValue::Tag::Struct : CompValue::Tag::Tuple;
  return true;
}

base::Result<CompVal, IrRunError> Interpreter::to_result(
    const Returned& returned) {
  if (returned.slot.kind == Slot::Kind::Semantic) {
    const CompVal* value = semantic_value(returned.slot);
    if (value == nullptr) {
      fail(IrRunError::Kind::Unsupported, ir::InstructionIdx(base::INVALID_IDX),
           "comp value without a side-table entry");
      return error_result();
    }
    return base::make_ok(*value);
  }
  const TypeTag tag = tag_of(returned.type);
  CompValue value;
  if (tag == TypeTag::Void) {
    return base::make_ok(CompVal{std::move(value), returned.type});
  }
  if (tag == TypeTag::I1) {
    if (returned.slot.kind != Slot::Kind::Scalar) {
      fail(IrRunError::Kind::Internal, ir::InstructionIdx(base::INVALID_IDX),
           "boolean result is not a scalar");
      return error_result();
    }
    value.tag = CompValue::Tag::Bool;
    value.bool_value = returned.slot.bits != 0;
    return base::make_ok(CompVal{std::move(value), returned.type});
  }
  if (ir::is_integer_type(tag)) {
    if (returned.slot.kind != Slot::Kind::Scalar) {
      fail(IrRunError::Kind::Internal, ir::InstructionIdx(base::INVALID_IDX),
           "integer result is not a scalar");
      return error_result();
    }
    value.tag = CompValue::Tag::Int;
    value.int_value = returned.slot.bits & int_mask(tag);
    return base::make_ok(CompVal{std::move(value), returned.type});
  }
  if ((tag == TypeTag::Struct || tag == TypeTag::Tuple ||
       tag == TypeTag::Array || tag == TypeTag::Enum) &&
      returned.slot.kind == Slot::Kind::Address) {
    if (!read_value(returned.type, returned.slot.address, value)) {
      return error_result();
    }
    return base::make_ok(CompVal{std::move(value), returned.type});
  }
  if (ir::is_pointer_type(tag)) {
    fail(IrRunError::Kind::Unsupported, ir::InstructionIdx(base::INVALID_IDX),
         "reference result in comp evaluation");
    return error_result();
  }
  if (ir::is_float_type(tag)) {
    if (returned.slot.kind != Slot::Kind::Scalar) {
      fail(IrRunError::Kind::Internal, ir::InstructionIdx(base::INVALID_IDX),
           "float result is not a scalar");
      return error_result();
    }
    value.tag = CompValue::Tag::Float;
    value.float_value = tag == TypeTag::F32
                            ? static_cast<f64>(std::bit_cast<f32>(
                                  static_cast<u32>(returned.slot.bits)))
                            : std::bit_cast<f64>(returned.slot.bits);
    return base::make_ok(CompVal{std::move(value), returned.type});
  }
  fail(IrRunError::Kind::Unsupported, ir::InstructionIdx(base::INVALID_IDX),
       "aggregate result in comp evaluation");
  return error_result();
}

}  // namespace

base::Result<CompVal, IrRunError> interpret_function(
    const ir::StorageState& storage,
    const ir::SymbolTable& strings,
    ir::PointerWidth width,
    ir::FunctionIdx function,
    std::span<const CompVal> args,
    u64& quota,
    u32& depth,
    std::span<const CompVal> comp_values,
    u32 reg_base,
    u32 reg_limit) {
  Interpreter interpreter(
      storage, strings, width, quota, depth, comp_values, reg_base,
      reg_limit == 0 ? static_cast<u32>(storage.registers.size()) : reg_limit);
  return interpreter.run(function, args);
}

std::span<const std::string_view> unsupported_refusals() {
  return UNSUPPORTED_REFUSALS;
}

}  // namespace comp
