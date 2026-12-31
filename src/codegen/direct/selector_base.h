// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <concepts>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "codegen/backend.h"
#include "codegen/diag_code.h"
#include "codegen/rodata.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/result.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/messages.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "overlay/overlay.h"

namespace codegen::direct {

// What selecting one function reads. The bundle travels unchanged into
// the selector, so a caller adds a setting in one place rather than at
// both ends of a ten-argument hand-off.
struct SelectContext {
  const ir::Storage& storage;
  const ir::SymbolTable& strings;
  std::span<const diag::Span> spans;
  const ir::Function& function;
  diag::DiagBag& bag;
  ir::PointerWidth width;
  RoData& rodata;
  const overlay::Overlay* overlay = nullptr;
  std::span<const str::StringPoolId> instr_site_names;
  bool backtrace = false;
  // Tag every selected instruction with the IR instruction it came
  // from, so a debug line table can name its first byte after
  // allocation.
  bool record_starts = false;
};

// Whether a value of this type rides in memory rather than registers:
// the aggregate returns and arguments every direct backend passes by
// address.
constexpr bool is_aggregate_tag(const ir::TypeTag tag) {
  return tag == ir::TypeTag::Struct || tag == ir::TypeTag::Array ||
         tag == ir::TypeTag::Enum || tag == ir::TypeTag::Tuple;
}

// What the walk touches on a body: the instruction list it reserves and
// appends through the derived selector, the vreg types it numbers, the
// block labels it assigns, and the symbol table it interns names into.
// Everything past that surface (sizes, register assignments, allocas)
// is the backend's own record.
template <class Body>
concept DirectBody = requires(Body& body) {
  body.insts.reserve(usize{});
  body.vreg_types.push_back(u32{});
  body.block_labels.emplace(u32{}, u32{});
  { body.block_labels[u32{}] } -> std::convertible_to<u32>;
  { body.label_count } -> std::convertible_to<u32>;
  body.symbols.push_back(std::string{});
  { body.symbols.back() } -> std::convertible_to<std::string&>;
} && std::move_constructible<Body>;

// The hooks the walk calls on its derived selector, with the signatures
// the walk passes them. A backend whose hook spells differently fails
// here, at the derivation, rather than inside the walk's instantiation.
template <class Derived>
concept DirectSelector = requires(Derived& self,
                                  const ir::Instruction& instr,
                                  const diag::Span span,
                                  const overlay::Entry* check,
                                  const ir::Block& block,
                                  const ir::RegisterIdx reg,
                                  const ir::TypeIdx type) {
  { self.emit_inner(instr, span, check) } -> std::convertible_to<bool>;
  {
    self.emit_post_check(instr, std::declval<const overlay::Entry&>())
  } -> std::convertible_to<bool>;
  { self.receive_entry_params(block) } -> std::convertible_to<bool>;
  self.note_alloca(instr);
  self.record_vreg(u32{}, reg, type);
  self.note_sret();
  self.after_labels();
  self.push_nop();
  self.finish_body();
};

// The walk every direct selector shares, templated on the backend's own
// selector following the `emit_artifacts_with<Impl>` shape. The base
// owns the context plumbing, the dense vreg numbering, symbol
// interning, block labels and the per-instruction loop; the derived
// selector supplies its Body/Operand/SymbolRef types, its
// unsupported-construct diagnostic key, and the hooks below. A hook the
// backend has no use for is an empty body, written where it is read.
// The types travel as parameters rather than nested aliases: the base
// is instantiated before the derived class body exists, when its nested
// spellings are not yet declared.
template <class Derived,
          class BodyT,
          class OperandT,
          class SymbolRefT,
          i18n::Key unsupported_key>
  requires DirectBody<BodyT> && std::constructible_from<SymbolRefT, u32>
class SelectorBase {
 public:
  explicit SelectorBase(const SelectContext& context)
      : storage_(context.storage),
        strings_(context.strings),
        function_(context.function),
        spans_(context.spans),
        bag_(context.bag),
        width_(context.width),
        rodata_(context.rodata),
        overlay_(context.overlay),
        site_names_(context.instr_site_names),
        backtrace_(context.backtrace),
        record_starts_(context.record_starts) {}

  // The selector contract is checked here, not on the class: at the
  // derivation the derived selector is still being declared, so its
  // hooks cannot be named yet; by the time the walk runs they are.
  base::Result<BodyT, codegen::EmitError> run()
    requires DirectSelector<Derived>
  {
    // A function whose answer is an aggregate takes the slot the caller
    // named: one hidden vreg holds the pointer, and the return stores
    // through it.
    const ir::TypeTag returned =
        storage_.types()[function_.meta.return_type.idx].tag;
    if (is_aggregate_tag(returned)) {
      sret_vreg_ = static_cast<u32>(body_.vreg_types.size());
      body_.vreg_types.push_back(ir::primitive_idx(ir::TypeTag::Ptr).idx);
      derived().note_sret();
    }
    // Blocks need not be laid out in dominance order, and an alloca may
    // be projected from an earlier-laid-out block than the one defining
    // it. Note every alloca up front so the first use still marks its
    // vreg the way the definition needs.
    usize ir_instructions = 0;
    for (const ir::BlockIdx block : function_.blocks) {
      ir_instructions += storage_.blocks()[block].instrs.size();
      for (const ir::InstructionIdx instr_idx :
           storage_.blocks()[block].instrs) {
        const ir::Instruction& instr = storage_.instrs()[instr_idx];
        if (instr.op == ir::Opcode::Alloca) {
          derived().note_alloca(instr);
        }
      }
    }
    body_.insts.reserve(ir_instructions * 4 + 8);
    // Every block gets a label, whether or not a branch names it: a
    // block's first instruction is where its label sits.
    for (const ir::BlockIdx block : function_.blocks) {
      body_.block_labels.emplace(block.idx, body_.label_count++);
    }
    derived().after_labels();
    bool entry = true;
    for (const ir::BlockIdx block_idx : function_.blocks) {
      label_ = label_of(block_idx.idx);
      placed_ = false;
      const ir::Block& block = storage_.blocks()[block_idx];
      if (entry) {
        entry = false;
        if (!derived().receive_entry_params(block)) {
          return base::make_err(codegen::EmitError::Unsupported);
        }
      }
      for (const ir::InstructionIdx instr_idx : block.instrs) {
        current_instr_idx_ = instr_idx;
        const ir::Instruction& instr = storage_.instrs()[instr_idx];
        const usize first_inst = body_.insts.size();
        const overlay::Entry* check = check_of(instr_idx);
        if (!derived().emit_inner(instr, span_of(instr_idx), check)) {
          return base::make_err(codegen::EmitError::Unsupported);
        }
        if (check != nullptr && check->kind == overlay::Check::EnumTag &&
            !derived().emit_post_check(instr, *check)) {
          return base::make_err(codegen::EmitError::Unsupported);
        }
        if (record_starts_) {
          for (usize at = first_inst; at < body_.insts.size(); ++at) {
            body_.insts[at].src = instr_idx.idx;
          }
        }
      }
      if (!placed_) {
        // Instructions that lower to no machine words still need a
        // label so branches to this block do not land in the next one.
        derived().push_nop();
      }
    }
    if (failed_) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
    body_.vreg_index = vregs_;
    derived().finish_body();
    return base::make_ok(std::move(body_));
  }

 protected:
  using Body = BodyT;
  using Operand = OperandT;
  using SymbolRef = SymbolRefT;

  Derived& derived() noexcept { return static_cast<Derived&>(*this); }
  const Derived& derived() const noexcept {
    return static_cast<const Derived&>(*this);
  }

  // The vreg one IR register selects to, making one on first use. The
  // register indexes are the module's, so the map is what keeps a body's
  // vregs dense. What else a new vreg records (its size, its signedness,
  // its register number) is the backend's `record_vreg`.
  [[nodiscard]] u32 vreg_of(const ir::RegisterIdx reg, const ir::TypeIdx type) {
    const auto found = vregs_.find(reg.idx);
    if (found != vregs_.end()) {
      return found->second;
    }
    const u32 index = static_cast<u32>(body_.vreg_types.size());
    vregs_.emplace(reg.idx, index);
    body_.vreg_types.push_back(type.idx);
    derived().record_vreg(index, reg, type);
    return index;
  }

  [[nodiscard]] u32 vreg_of(const ir::Operand& operand) {
    return vreg_of(operand.as_register(), operand.type);
  }

  [[nodiscard]] diag::Span span_of(const ir::InstructionIdx index) const {
    return index.idx < spans_.size() ? spans_[index.idx] : diag::Span{};
  }

  // The label a block was given in `run`.
  [[nodiscard]] u32 label_of(const u32 block) {
    return body_.block_labels[block];
  }

  // The overlay check on one instruction, when the overlay carries one
  // for it; a check of kind `None` reads as no check.
  [[nodiscard]] const overlay::Entry* check_of(
      const ir::InstructionIdx index) const {
    if (overlay_ == nullptr || index.idx >= overlay_->entries.size()) {
      return nullptr;
    }
    const overlay::Entry& entry = overlay_->entries[index.idx];
    return entry.kind != overlay::Check::None ? &entry : nullptr;
  }

  // The symbol table entry spelling `symbol`, interning it on first use
  // so a body's names stay dense.
  [[nodiscard]] SymbolRef string_ref(const std::string& symbol) {
    const auto found = symbol_ids_.find(symbol);
    if (found != symbol_ids_.end()) {
      return SymbolRef{found->second};
    }
    const u32 at = static_cast<u32>(body_.symbols.size());
    body_.symbols.push_back(symbol);
    symbol_ids_.emplace(body_.symbols.back(), at);
    return SymbolRef{at};
  }

  // A construct with no lowering, at the place it was written. Only the
  // first is reported; the walk stops at the error either way.
  bool unsupported(const diag::Span span, const std::string_view what) {
    if (!failed_) {
      (void)bag_.emit<unsupported_key>(codegen::DiagCode::Unsupported, span,
                                       std::string(what));
      failed_ = true;
    }
    return false;
  }

  const ir::Storage& storage_;
  const ir::SymbolTable& strings_;
  const ir::Function& function_;
  std::span<const diag::Span> spans_;
  diag::DiagBag& bag_;
  ir::PointerWidth width_;
  RoData& rodata_;
  const overlay::Overlay* overlay_ = nullptr;
  std::span<const str::StringPoolId> site_names_;
  bool backtrace_ = false;
  bool record_starts_ = false;
  bool failed_ = false;
  ir::InstructionIdx current_instr_idx_ = ir::InstructionIdx::invalid();
  Body body_;
  std::unordered_map<u32, u32> vregs_;
  std::unordered_map<std::string, u32> symbol_ids_;
  u32 label_ = 0;
  bool placed_ = false;
  static constexpr u32 NO_SRET = 0xffffffff;
  u32 sret_vreg_ = NO_SRET;
};

}  // namespace codegen::direct
