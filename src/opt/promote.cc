// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/promote.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "fpag/base/numeric.h"
#include "ir/block.h"
#include "ir/block_param.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/register.h"
#include "ir/storage.h"
#include "ir/type.h"
#include "ir/type_util.h"

namespace opt {
namespace {

using ir::InstructionIdx;
using ir::Opcode;
using ir::Operand;
using ir::RegisterIdx;
using ir::StorageState;
using ir::TypeIdx;
using ir::TypeTag;

constexpr u32 MAX_ROUNDS = 64;
// The most resolve-chain hops before assuming a cycle: the chain is
// short in practice, and the cap bounds the walk if a store/load cycle
// the def/use analysis missed would spin it.
constexpr u32 MAX_RESOLVE_STEPS = 1000;
constexpr u32 NO_BLOCK = base::INVALID_IDX;

bool promotable(TypeTag tag) {
  switch (tag) {
    case TypeTag::I1:
    case TypeTag::I8:
    case TypeTag::I16:
    case TypeTag::I32:
    case TypeTag::I64:
    case TypeTag::U8:
    case TypeTag::U16:
    case TypeTag::U32:
    case TypeTag::U64:
    case TypeTag::F32:
    case TypeTag::F64:
    case TypeTag::Char:
    case TypeTag::Rune:
    case TypeTag::Ptr:
    case TypeTag::Ref:
    case TypeTag::MutRef:
    case TypeTag::RawPtr:
    case TypeTag::RawMutPtr:
    case TypeTag::Isize:
    case TypeTag::Usize: return true;
    default: return false;
  }
}

bool same_value(const Operand& a, const Operand& b) {
  if (a.tag() != b.tag()) {
    return false;
  }
  switch (a.tag()) {
    case Operand::TAG_OF<RegisterIdx>:
      return a.as_register() == b.as_register();
    case Operand::TAG_OF<ir::ImmutableIdx>:
      return a.as_immutable() == b.as_immutable();
    case Operand::TAG_OF<ir::BlockIdx>: return a.as_block() == b.as_block();
    case Operand::TAG_OF<ir::FunctionIdx>:
      return a.as_function() == b.as_function();
    case Operand::TAG_OF<ir::ExternalFunctionIdx>:
      return a.as_external_function() == b.as_external_function();
    case Operand::TAG_OF<ir::ParametricCalleeIdx>:
      return a.as_parametric_callee() == b.as_parametric_callee();
    default: return false;
  }
}

bool same_optional(const std::optional<Operand>& a,
                   const std::optional<Operand>& b) {
  if (!a.has_value() || !b.has_value()) {
    return a.has_value() == b.has_value();
  }
  return same_value(*a, *b);
}

struct Var {
  RegisterIdx slot;
  TypeIdx type;
  InstructionIdx alloca;
  std::vector<InstructionIdx> loads;
  std::vector<InstructionIdx> stores;
  bool ok = true;
};

// One function's CFG and promotable slots. Indexes into `blocks` are local;
// `pred_is_br` records whether an incoming edge can carry block parameters,
// which the verifier only permits for Br.
struct Analysis {
  std::vector<ir::BlockIdx> blocks;
  std::vector<u32> local_of;
  std::vector<std::vector<u32>> pred;
  std::vector<std::vector<bool>> pred_is_br;
  std::vector<std::vector<InstructionIdx>> pred_edge;
  std::vector<Var> vars;
  std::vector<i32> var_of_slot;
  // Pending block parameters and Br arguments, keyed by local block / global
  // instruction index. Materialized once so ranges stay contiguous.
  std::vector<std::vector<std::pair<TypeIdx, RegisterIdx>>> phis;
  std::vector<std::vector<Operand>> br_args;
  std::vector<InstructionIdx> br_instrs;
  // Every load result replaced so far. Br arguments are held as values until
  // materialization, so later promotions must be applied to them too.
  std::vector<Operand> values;
  std::vector<bool> valid;
  // reg -> defining block (local index), -1 when unknown or a constant.
  std::vector<i32> def_block;
  // dom[b][d]: block d dominates block b.
  std::vector<std::vector<bool>> dom;
  // The immediate dominator of each block, derived from `dom`: the
  // entry and blocks nothing reaches are their own roots. Dominance
  // questions walk this chain instead of reading the matrix.
  std::vector<i32> idom;
};

i32 local_of_block(const Analysis& a, ir::BlockIdx block) {
  if (block.idx >= a.local_of.size()) {
    return -1;
  }
  return static_cast<i32>(a.local_of[block.idx]);
}

// Whether block `dom` dominates block `b`, by walking `b`'s idom chain
// to its root. Roots are their own idom, so the walk stops there.
bool dominates(const Analysis& a, u32 dom, u32 b) {
  u32 at = b;
  while (true) {
    if (at == dom) {
      return true;
    }
    const i32 parent = a.idom[at];
    if (parent < 0 || static_cast<u32>(parent) == at) {
      return false;
    }
    at = static_cast<u32>(parent);
  }
}

void add_edge(Analysis& a,
              u32 from,
              u32 to,
              bool via_br,
              InstructionIdx terminator) {
  a.pred[to].push_back(from);
  a.pred_is_br[to].push_back(via_br);
  a.pred_edge[to].push_back(terminator);
}

i32 edge_slot(Analysis& a, InstructionIdx terminator) {
  for (u32 i = 0; i < a.br_instrs.size(); ++i) {
    if (a.br_instrs[i] == terminator) {
      return static_cast<i32>(i);
    }
  }
  a.br_instrs.push_back(terminator);
  a.br_args.emplace_back();
  return static_cast<i32>(a.br_instrs.size() - 1);
}

Analysis analyze(const StorageState& state, ir::FunctionIdx fn) {
  Analysis a;
  const ir::Function& function = state.functions[fn];
  if (function.blocks.empty()) {
    return a;
  }
  for (ir::BlockIdx block : function.blocks) {
    a.blocks.push_back(block);
  }
  const u32 n = static_cast<u32>(a.blocks.size());
  a.local_of.assign(state.blocks.size(), NO_BLOCK);
  for (u32 i = 0; i < n; ++i) {
    a.local_of[a.blocks[i].idx] = i;
  }
  a.pred.resize(n);
  a.pred_is_br.resize(n);
  a.pred_edge.resize(n);

  for (u32 i = 0; i < n; ++i) {
    const ir::Block& block = state.blocks[a.blocks[i]];
    if (block.instrs.empty()) {
      continue;
    }
    const InstructionIdx term_idx =
        block.instrs.head() + static_cast<u32>(block.instrs.size()) - 1;
    const ir::Instruction& term = state.instrs[term_idx];
    if (term.op == Opcode::Br && !term.operands.empty()) {
      const Operand& target = state.operands[term.operands.head()];
      if (target.is<ir::BlockIdx>()) {
        const i32 to = local_of_block(a, target.as_block());
        if (to >= 0) {
          add_edge(a, i, static_cast<u32>(to), true, term_idx);
        }
      }
    } else if (term.op == Opcode::CondBr && term.operands.size() == 3) {
      for (u32 offset = 1; offset <= 2; ++offset) {
        const Operand& target = state.operands[term.operands.head() + offset];
        if (!target.is<ir::BlockIdx>()) {
          continue;
        }
        const i32 to = local_of_block(a, target.as_block());
        if (to >= 0) {
          add_edge(a, i, static_cast<u32>(to), false, term_idx);
        }
      }
    } else if (term.op == Opcode::Switch && term.operands.size() >= 2) {
      for (u32 offset = 1; offset < term.operands.size(); offset += 2) {
        const Operand& target = state.operands[term.operands.head() + offset];
        if (!target.is<ir::BlockIdx>()) {
          continue;
        }
        const i32 to = local_of_block(a, target.as_block());
        if (to >= 0) {
          add_edge(a, i, static_cast<u32>(to), false, term_idx);
        }
      }
    }
  }

  a.var_of_slot.assign(state.registers.size(), -1);
  for (u32 i = 0; i < n; ++i) {
    for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
      const ir::Instruction& inst = state.instrs[idx];
      if (inst.op != Opcode::Alloca || !inst.dst.is_valid()) {
        continue;
      }
      const TypeIdx type = state.registers[inst.dst].type;
      if (!type.is_valid() || !promotable(state.types[type.idx].tag)) {
        continue;
      }
      a.var_of_slot[inst.dst.idx] = static_cast<i32>(a.vars.size());
      a.vars.push_back(Var{inst.dst, type, idx, {}, {}, true});
    }
  }
  // A slot may only be read and written directly. Any other use (an address
  // taken, a GEP, a call argument, an ownership marker) keeps it in memory.
  for (u32 i = 0; i < n; ++i) {
    for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
      const ir::Instruction& inst = state.instrs[idx];
      for (u32 offset = 0; offset < inst.operands.size(); ++offset) {
        const Operand& op = state.operands[inst.operands.head() + offset];
        if (!op.is<RegisterIdx>()) {
          continue;
        }
        const RegisterIdx reg = op.as_register();
        if (reg.idx >= a.var_of_slot.size() || a.var_of_slot[reg.idx] < 0) {
          continue;
        }
        const bool direct = (inst.op == Opcode::Load && offset == 0) ||
                            (inst.op == Opcode::Store && offset == 1);
        Var& var = a.vars[static_cast<u32>(a.var_of_slot[reg.idx])];
        if (!direct) {
          var.ok = false;
        } else if (inst.op == Opcode::Load) {
          var.loads.push_back(idx);
        } else {
          var.stores.push_back(idx);
        }
      }
    }
  }
  a.phis.resize(n);
  a.values.assign(state.registers.size(), Operand::invalid());
  a.valid.assign(state.registers.size(), false);
  a.def_block.assign(state.registers.size(), -1);
  for (u32 i = 0; i < n; ++i) {
    for (ir::BlockParamIdx p : state.blocks[a.blocks[i]].block_params) {
      const RegisterIdx reg = state.block_params[p].reg;
      if (reg.idx < a.def_block.size()) {
        a.def_block[reg.idx] = static_cast<i32>(i);
      }
    }
    for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
      const ir::RegisterIdx dst = state.instrs[idx].dst;
      if (dst.is_valid() && dst.idx < a.def_block.size()) {
        a.def_block[dst.idx] = static_cast<i32>(i);
      }
    }
  }
  u32 entry = 0;
  for (u32 i = 0; i < n; ++i) {
    if (a.pred[i].empty()) {
      entry = i;
      break;
    }
  }
  a.dom.assign(n, std::vector<bool>(n, false));
  for (u32 d = 0; d < n; ++d) {
    a.dom[entry][d] = d == entry;
    for (u32 b = 0; b < n; ++b) {
      if (b != entry) {
        a.dom[b][d] = true;
      }
    }
  }
  a.idom.assign(n, -1);
  bool changed = true;
  while (changed) {
    changed = false;
    for (u32 b = 0; b < n; ++b) {
      if (b == entry || a.pred[b].empty()) {
        continue;
      }
      for (u32 d = 0; d < n; ++d) {
        if (d == b) {
          continue;
        }
        bool all = true;
        for (u32 p : a.pred[b]) {
          if (!a.dom[p][d]) {
            all = false;
            break;
          }
        }
        if (all && !a.dom[b][d]) {
          a.dom[b][d] = true;
          changed = true;
        } else if (!all && a.dom[b][d]) {
          a.dom[b][d] = false;
          changed = true;
        }
      }
    }
  }
  // The immediate dominator is the strict dominator with the most
  // dominators of its own: strict dominators of a block form a chain,
  // so the deepest one is unique. The entry roots itself, and a block
  // nothing reached keeps the root the matrix gave it (every block
  // "dominates" it there), which the walk below reads as its own tree
  // rather than the entry's.
  for (u32 b = 0; b < n; ++b) {
    if (b == entry) {
      a.idom[b] = static_cast<i32>(b);
      continue;
    }
    i32 best = -1;
    usize best_depth = 0;
    for (u32 d = 0; d < n; ++d) {
      if (d == b || !a.dom[b][d]) {
        continue;
      }
      usize depth = 0;
      for (u32 other = 0; other < n; ++other) {
        if (a.dom[d][other]) {
          ++depth;
        }
      }
      if (best < 0 || depth > best_depth) {
        best = static_cast<i32>(d);
        best_depth = depth;
      }
    }
    a.idom[b] = best < 0 ? static_cast<i32>(b) : best;
  }
  return a;
}

Operand resolve_all(const Analysis& a, Operand op) {
  u32 guard = 0;
  while (op.is<RegisterIdx>() && guard++ < MAX_RESOLVE_STEPS) {
    const RegisterIdx reg = op.as_register();
    if (reg.idx >= a.valid.size() || !a.valid[reg.idx]) {
      break;
    }
    op = a.values[reg.idx];
  }
  return op;
}

bool stores_slot(const StorageState& state,
                 const ir::Block& block,
                 RegisterIdx slot) {
  for (InstructionIdx idx : block.instrs) {
    const ir::Instruction& inst = state.instrs[idx];
    if (inst.op == Opcode::Store && inst.operands.size() == 2 &&
        state.operands[inst.operands.head() + 1].is<RegisterIdx>() &&
        state.operands[inst.operands.head() + 1].as_register() == slot) {
      return true;
    }
  }
  return false;
}

bool must_define(const StorageState& state, const Analysis& a, const Var& var) {
  const u32 n = static_cast<u32>(a.blocks.size());
  std::vector<bool> must(n, false), next(n, false);
  for (u32 round = 0; round < MAX_ROUNDS; ++round) {
    for (u32 i = 0; i < n; ++i) {
      bool all_preds = true;
      for (u32 p : a.pred[i]) {
        if (!must[p]) {
          all_preds = false;
          break;
        }
      }
      const bool entry = a.pred[i].empty();
      next[i] = stores_slot(state, state.blocks[a.blocks[i]], var.slot) ||
                (entry ? false : all_preds);
    }
    if (next == must) {
      break;
    }
    must = next;
  }
  // A load needs a definition on every path reaching that point, not merely
  // one somewhere in its block.
  for (u32 i = 0; i < n; ++i) {
    bool reached = !a.pred[i].empty();
    for (u32 p : a.pred[i]) {
      if (!must[p]) {
        reached = false;
        break;
      }
    }
    for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
      const ir::Instruction& inst = state.instrs[idx];
      if (inst.op == Opcode::Store && inst.operands.size() == 2 &&
          state.operands[inst.operands.head() + 1].is<RegisterIdx>() &&
          state.operands[inst.operands.head() + 1].as_register() == var.slot) {
        reached = true;
      } else if (inst.op == Opcode::Load && inst.operands.size() == 1 &&
                 state.operands[inst.operands.head()].is<RegisterIdx>() &&
                 state.operands[inst.operands.head()].as_register() ==
                     var.slot &&
                 !reached) {
        return false;
      }
    }
  }
  return true;
}

struct Replacement {
  std::unordered_map<u32, Operand> values;

  Operand resolve(Operand op) const {
    u32 guard = 0;
    while (op.is<RegisterIdx>() && guard++ < MAX_RESOLVE_STEPS) {
      const auto found = values.find(op.as_register().idx);
      if (found == values.end()) {
        break;
      }
      op = found->second;
    }
    return op;
  }
};

bool run_dataflow(StorageState& state,
                  Analysis& a,
                  const Var& var,
                  Replacement& repl,
                  std::vector<std::optional<Operand>>& in,
                  std::vector<std::optional<Operand>>& out,
                  std::vector<std::optional<RegisterIdx>>& phi) {
  const u32 n = static_cast<u32>(a.blocks.size());
  for (u32 round = 0; round < MAX_ROUNDS; ++round) {
    bool changed = false;
    for (u32 i = 0; i < n; ++i) {
      std::optional<Operand> entry;
      bool conflict = false;
      if (!a.pred[i].empty()) {
        for (u32 p : a.pred[i]) {
          if (!out[p].has_value()) {
            continue;
          }
          const Operand value = repl.resolve(*out[p]);
          if (!entry.has_value()) {
            entry = value;
          } else if (!same_value(*entry, value)) {
            conflict = true;
          }
        }
      }
      std::optional<Operand> at_entry;
      if (conflict) {
        if (!phi[i].has_value()) {
          for (bool via_br : a.pred_is_br[i]) {
            if (!via_br) {
              return false;
            }
          }
          const RegisterIdx created = state.registers.emplace_back(ir::Register{
              .type = var.type, .def_idx = InstructionIdx(base::INVALID_IDX)});
          if (created.idx >= a.def_block.size()) {
            a.def_block.resize(created.idx + 1, -1);
          }
          a.def_block[created.idx] = static_cast<i32>(i);
          phi[i] = created;
        }
        at_entry = Operand::from_register(*phi[i], var.type);
      } else {
        at_entry = entry;
      }
      if (!same_optional(in[i], at_entry)) {
        in[i] = at_entry;
        changed = true;
      }

      std::optional<Operand> cur = at_entry;
      for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
        const ir::Instruction& inst = state.instrs[idx];
        if (inst.op == Opcode::Store && inst.operands.size() == 2 &&
            state.operands[inst.operands.head() + 1].is<RegisterIdx>() &&
            state.operands[inst.operands.head() + 1].as_register() ==
                var.slot) {
          cur = repl.resolve(state.operands[inst.operands.head()]);
        } else if (inst.op == Opcode::Load && inst.operands.size() == 1 &&
                   state.operands[inst.operands.head()].is<RegisterIdx>() &&
                   state.operands[inst.operands.head()].as_register() ==
                       var.slot &&
                   cur.has_value()) {
          repl.values.insert_or_assign(inst.dst.idx, *cur);
        }
      }
      if (!same_optional(out[i], cur)) {
        out[i] = cur;
        changed = true;
      }
    }
    if (!changed) {
      // A phi with a predecessor that has no reaching definition would
      // need a made-up incoming value. Leave such a slot in memory.
      for (u32 i = 0; i < n; ++i) {
        if (!phi[i].has_value()) {
          continue;
        }
        for (u32 p : a.pred[i]) {
          if (!out[p].has_value()) {
            return false;
          }
        }
      }
      // A final ordered walk confirms every load has a reaching definition.
      for (u32 i = 0; i < n; ++i) {
        std::optional<Operand> cur = in[i];
        for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
          const ir::Instruction& inst = state.instrs[idx];
          if (inst.op == Opcode::Store && inst.operands.size() == 2 &&
              state.operands[inst.operands.head() + 1].is<RegisterIdx>() &&
              state.operands[inst.operands.head() + 1].as_register() ==
                  var.slot) {
            cur = repl.resolve(state.operands[inst.operands.head()]);
          } else if (inst.op == Opcode::Load && inst.operands.size() == 1 &&
                     state.operands[inst.operands.head()].is<RegisterIdx>() &&
                     state.operands[inst.operands.head()].as_register() ==
                         var.slot &&
                     !cur.has_value()) {
            return false;
          }
        }
      }
      return true;
    }
  }
  return false;
}

Operand zero_operand(StorageState& state, TypeIdx type) {
  const TypeTag tag = state.types[type.idx].tag;
  ir::Immutable imm{.type = type, .data = {}};
  switch (tag) {
    case TypeTag::I1: imm.data.i1_value = false; break;
    case TypeTag::I8: imm.data.i8_value = 0; break;
    case TypeTag::I16: imm.data.i16_value = 0; break;
    case TypeTag::I32: imm.data.i32_value = 0; break;
    case TypeTag::I64:
    case TypeTag::Isize: imm.data.i64_value = 0; break;
    case TypeTag::U8:
    case TypeTag::Char: imm.data.u8_value = 0; break;
    case TypeTag::U16: imm.data.u16_value = 0; break;
    case TypeTag::U32:
    case TypeTag::Rune: imm.data.u32_value = 0; break;
    case TypeTag::U64:
    case TypeTag::Usize: imm.data.u64_value = 0; break;
    case TypeTag::F32: imm.data.f32_value = 0.0f; break;
    case TypeTag::F64: imm.data.f64_value = 0.0; break;
    default: imm.data.u64_value = 0; break;
  }
  return Operand::from_immutable(state.immutables.emplace_back(imm), type);
}

void noop(ir::Instruction& inst) {
  inst.op = Opcode::Noop;
  inst.flags = {};
  inst.dst = RegisterIdx(base::INVALID_IDX);
  inst.measure = TypeIdx::invalid();
  inst.operands = {};
}

bool commit_var(StorageState& state,
                Analysis& a,
                const Var& var,
                const Replacement& repl,
                const std::vector<std::optional<Operand>>& out,
                const std::vector<std::optional<RegisterIdx>>& phi) {
  const u32 n = static_cast<u32>(a.blocks.size());
  for (u32 i = 0; i < n; ++i) {
    if (!phi[i].has_value()) {
      continue;
    }
    a.phis[i].emplace_back(var.type, *phi[i]);
    for (u32 k = 0; k < a.pred[i].size(); ++k) {
      const u32 p = a.pred[i][k];
      // An edge with no reaching definition is always followed by a store
      // before any load (must_define proved that), so a constant is safe
      // here and, unlike another block's phi, dominates this predecessor.
      Operand value = Operand::invalid();
      if (out[p].has_value()) {
        value = repl.resolve(*out[p]);
      } else {
        value = zero_operand(state, var.type);
      }
      if (value.is<RegisterIdx>()) {
        const u32 reg = value.as_register().idx;
        const i32 def = reg < a.def_block.size() ? a.def_block[reg] : -1;
        if (def < 0 || static_cast<u32>(def) >= a.blocks.size() ||
            !dominates(a, static_cast<u32>(def), p)) {
          value = zero_operand(state, var.type);
        }
      }
      value.type = var.type;
      const i32 slot = edge_slot(a, a.pred_edge[i][k]);
      a.br_args[static_cast<u32>(slot)].push_back(value);
    }
  }

  // Registers are single-definition, so substituting every use of a load's
  // result is valid for the whole function.
  for (Operand& op : state.operands) {
    if (!op.is<RegisterIdx>()) {
      continue;
    }
    const auto found = repl.values.find(op.as_register().idx);
    if (found == repl.values.end()) {
      continue;
    }
    Operand value = found->second;
    value.type = op.type;
    op = value;
  }
  for (InstructionIdx idx : var.loads) {
    const RegisterIdx dst = state.instrs[idx].dst;
    const auto found =
        dst.is_valid() ? repl.values.find(dst.idx) : repl.values.end();
    if (found != repl.values.end() && dst.idx < a.valid.size()) {
      a.values[dst.idx] = found->second;
      a.valid[dst.idx] = true;
    }
  }
  noop(state.instrs[var.alloca]);
  for (InstructionIdx idx : var.stores) {
    noop(state.instrs[idx]);
  }
  for (InstructionIdx idx : var.loads) {
    noop(state.instrs[idx]);
  }
  return true;
}

void materialize(StorageState& state, Analysis& a) {
  for (u32 i = 0; i < a.br_instrs.size(); ++i) {
    const InstructionIdx idx = a.br_instrs[i];
    ir::Instruction& inst = state.instrs[idx];
    const ir::OperandIdxRange old = inst.operands;
    const u32 extra = static_cast<u32>(a.br_args[i].size());
    if (extra == 0) {
      continue;
    }
    const u32 begin = static_cast<u32>(state.operands.size());
    for (ir::OperandIdx op : old) {
      const Operand copy = state.operands[op];
      state.operands.emplace_back(copy);
    }
    for (const Operand& arg : a.br_args[i]) {
      Operand value = resolve_all(a, arg);
      value.type = arg.type;
      state.operands.emplace_back(value);
    }
    inst.operands = ir::OperandIdxRange(ir::OperandIdx(begin),
                                        static_cast<u32>(old.size() + extra));
  }

  for (u32 i = 0; i < a.blocks.size(); ++i) {
    if (a.phis[i].empty()) {
      continue;
    }
    ir::Block& block = state.blocks[a.blocks[i]];
    const u32 begin = static_cast<u32>(state.block_params.size());
    for (ir::BlockParamIdx param : block.block_params) {
      const ir::BlockParam copy = state.block_params[param];
      state.block_params.emplace_back(copy);
    }
    for (const auto& [type, reg] : a.phis[i]) {
      state.block_params.emplace_back(ir::BlockParam{.type = type, .reg = reg});
    }
    block.block_params = ir::BlockParamIdxRange(
        ir::BlockParamIdx(begin),
        static_cast<u32>(block.block_params.size() + a.phis[i].size()));
  }
}

void promote_function(StorageState& state, ir::FunctionIdx fn) {
  Analysis a = analyze(state, fn);
  if (a.vars.empty()) {
    return;
  }
  std::vector<bool> promoted(a.vars.size(), false);
  for (u32 v = 0; v < a.vars.size(); ++v) {
    const Var& var = a.vars[v];
    if (!var.ok || var.loads.empty() || !must_define(state, a, var)) {
      continue;
    }
    Replacement repl;
    std::vector<std::optional<Operand>> in(a.blocks.size()),
        out(a.blocks.size());
    std::vector<std::optional<RegisterIdx>> phi(a.blocks.size());
    if (!run_dataflow(state, a, var, repl, in, out, phi)) {
      continue;
    }
    commit_var(state, a, var, repl, out, phi);
    promoted[v] = true;
  }
  if (std::find(promoted.begin(), promoted.end(), true) != promoted.end()) {
    materialize(state, a);
  }
}

}  // namespace

void promote_allocas(StorageState& state) {
  const u32 count = static_cast<u32>(state.functions.size());
  for (u32 fn = 0; fn < count; ++fn) {
    promote_function(state, ir::FunctionIdx(fn));
  }
}

}  // namespace opt
