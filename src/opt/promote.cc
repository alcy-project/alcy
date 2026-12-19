// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "opt/promote.h"

#include <algorithm>
#include <cstdint>
#include <optional>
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

// The most resolve-chain hops before assuming a cycle: the chain is
// short in practice, and the cap bounds the walk if a store/load cycle
// the def/use analysis missed would spin it.
constexpr u32 MAX_RESOLVE_STEPS = 1000;
constexpr u32 NO_BLOCK = base::INVALID_IDX;

// A reference is one register wide only when its pointee is thin: a
// reference to a slice carries the slice's own length beside the
// address, so a phi of one would be a two-word value. The layout
// rules spell it the same way (Ref and MutRef to Slice are the one
// two-word case; everything else with a tag in the promotable set is
// one word).
bool ref_is_thin(const StorageState& state, TypeIdx type) {
  const TypeIdx pointee =
      state.ref_types[state.types[type.idx].as_ref()].pointee;
  return state.types[pointee.idx].tag != TypeTag::Slice;
}

bool promotable(const StorageState& state, TypeIdx type) {
  const TypeTag tag = state.types[type.idx].tag;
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
    case TypeTag::RawPtr:
    case TypeTag::RawMutPtr:
    case TypeTag::Isize:
    case TypeTag::Usize: return true;
    case TypeTag::Ref:
    case TypeTag::MutRef: return ref_is_thin(state, type);
    default: return false;
  }
}

struct Var {
  RegisterIdx slot;
  TypeIdx type;
  InstructionIdx alloca;
  // Each load and store with the local block that holds it.
  std::vector<std::pair<InstructionIdx, u32>> loads;
  std::vector<std::pair<InstructionIdx, u32>> stores;
  bool ok = true;
};

// One function's CFG and promotable slots. Indexes into `blocks` are local;
// `pred_is_br` records whether an incoming edge can carry block parameters,
// which the verifier only permits for Br.
// One value the rename walk carries: an operand as it stood, or the
// phi a block opens with one for. Placeholders name their phi by the
// variable and block that own it and resolve to a register at commit,
// when register numbers are handed out in one fixed order.
struct SsaValue {
  bool undef = true;
  bool is_phi = false;
  Operand op = Operand::invalid();
  u32 phi_var = 0;
  u32 phi_block = 0;
};

// Register-keyed tables shared by every function in one promotion
// run. Each carries a generation stamp: an entry counts only when
// its stamp is the current function's, so a function's facts cost
// the registers it touches rather than the whole program's table -
// the tables used to be assigned (zeroed) at their full size for
// every function, which on a large program dwarfed the promotion
// itself.
struct PromoteScratch {
  std::vector<Operand> values;
  std::vector<i32> def_block;
  std::vector<i32> var_of_slot;
  std::vector<SsaValue> reg_value;
  std::vector<u32> value_stamp;
  std::vector<u32> def_stamp;
  std::vector<u32> slot_stamp;
  std::vector<u32> reg_stamp;
  u32 generation = 0;

  void ensure(usize registers) {
    if (registers <= values.size()) {
      return;
    }
    values.resize(registers, Operand::invalid());
    def_block.resize(registers, -1);
    var_of_slot.resize(registers, -1);
    reg_value.resize(registers);
    value_stamp.resize(registers, 0);
    def_stamp.resize(registers, 0);
    slot_stamp.resize(registers, 0);
    reg_stamp.resize(registers, 0);
  }

  u32 begin() {
    ++generation;
    if (generation == 0) {
      std::fill(value_stamp.begin(), value_stamp.end(), 0);
      std::fill(def_stamp.begin(), def_stamp.end(), 0);
      std::fill(slot_stamp.begin(), slot_stamp.end(), 0);
      std::fill(reg_stamp.begin(), reg_stamp.end(), 0);
      generation = 1;
    }
    return generation;
  }
};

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
  // Every load result replaced so far, in the scratch tables: Br
  // arguments are held as values until materialization, so later
  // promotions must be applied to them too. Entries count only under
  // this function's generation.
  PromoteScratch* scratch = nullptr;
  u32 generation = 0;

  [[nodiscard]] bool has_value(u32 reg) const {
    return reg < scratch->values.size() &&
           scratch->value_stamp[reg] == generation;
  }
  [[nodiscard]] Operand value_of(u32 reg) const { return scratch->values[reg]; }
  void set_value(u32 reg, Operand value) {
    scratch->ensure(reg + 1);
    scratch->values[reg] = std::move(value);
    scratch->value_stamp[reg] = generation;
  }
  // reg -> defining block (local index), -1 when unknown or a constant.
  [[nodiscard]] i32 def_of(u32 reg) const {
    return reg < scratch->def_block.size() &&
                   scratch->def_stamp[reg] == generation
               ? scratch->def_block[reg]
               : -1;
  }
  void set_def(u32 reg, i32 block) {
    scratch->ensure(reg + 1);
    scratch->def_block[reg] = block;
    scratch->def_stamp[reg] = generation;
  }
  [[nodiscard]] i32 slot_of(u32 reg) const {
    return reg < scratch->var_of_slot.size() &&
                   scratch->slot_stamp[reg] == generation
               ? scratch->var_of_slot[reg]
               : -1;
  }
  void set_slot(u32 reg, i32 var) {
    scratch->ensure(reg + 1);
    scratch->var_of_slot[reg] = var;
    scratch->slot_stamp[reg] = generation;
  }
  [[nodiscard]] bool has_reg_value(u32 reg) const {
    return reg < scratch->reg_value.size() &&
           scratch->reg_stamp[reg] == generation;
  }
  [[nodiscard]] SsaValue reg_value_of(u32 reg) const {
    return reg < scratch->reg_value.size() ? scratch->reg_value[reg]
                                           : SsaValue{};
  }
  void set_reg_value(u32 reg, SsaValue value) {
    scratch->ensure(reg + 1);
    scratch->reg_value[reg] = std::move(value);
    scratch->reg_stamp[reg] = generation;
  }
  std::vector<std::vector<u32>> succ;
  // The immediate dominator of each block: the entry and blocks
  // nothing reaches are their own roots. Dominance questions walk
  // this chain.
  std::vector<i32> idom;
  // Immediate-dominator children in local block order, the walk the
  // rename pass makes.
  std::vector<std::vector<u32>> dom_children;
  // The dominance frontier of each block: the joins a value defined
  // here may reach a second definition at.
  std::vector<std::vector<u32>> dom_frontier;
  std::vector<char> reachable;
  u32 entry = 0;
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
  a.succ[from].push_back(to);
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

Analysis analyze(const StorageState& state,
                 ir::FunctionIdx fn,
                 PromoteScratch& scratch) {
  Analysis a;
  a.scratch = &scratch;
  a.generation = scratch.begin();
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
  a.succ.assign(n, {});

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

  for (u32 i = 0; i < n; ++i) {
    for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
      const ir::Instruction& inst = state.instrs[idx];
      if (inst.op != Opcode::Alloca || !inst.dst.is_valid()) {
        continue;
      }
      const TypeIdx type = state.registers[inst.dst].type;
      if (!type.is_valid() || !promotable(state, type)) {
        continue;
      }
      a.set_slot(inst.dst.idx, static_cast<i32>(a.vars.size()));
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
        if (a.slot_of(reg.idx) < 0) {
          continue;
        }
        const bool direct = (inst.op == Opcode::Load && offset == 0) ||
                            (inst.op == Opcode::Store && offset == 1);
        Var& var = a.vars[static_cast<u32>(a.slot_of(reg.idx))];
        if (!direct) {
          var.ok = false;
        } else if (inst.op == Opcode::Load) {
          var.loads.emplace_back(idx, i);
        } else {
          var.stores.emplace_back(idx, i);
        }
      }
    }
  }
  a.phis.resize(n);
  for (u32 i = 0; i < n; ++i) {
    for (ir::BlockParamIdx p : state.blocks[a.blocks[i]].block_params) {
      a.set_def(state.block_params[p].reg.idx, static_cast<i32>(i));
    }
    for (InstructionIdx idx : state.blocks[a.blocks[i]].instrs) {
      const ir::RegisterIdx dst = state.instrs[idx].dst;
      if (dst.is_valid()) {
        a.set_def(dst.idx, static_cast<i32>(i));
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
  a.entry = entry;
  // Reverse postorder from the entry, the order the immediate
  // dominators are intersected in (Cooper's simple iterative
  // algorithm). Blocks nothing reaches keep their own root and take
  // no part in the walk.
  std::vector<u32> postorder;
  std::vector<char> seen(n, 0);
  std::vector<std::pair<u32, usize>> stack;
  seen[entry] = 1;
  stack.emplace_back(entry, 0);
  while (!stack.empty()) {
    auto& [block, next] = stack.back();
    if (next < a.succ[block].size()) {
      const u32 succ = a.succ[block][next++];
      if (!seen[succ]) {
        seen[succ] = 1;
        stack.emplace_back(succ, 0);
      }
    } else {
      postorder.push_back(block);
      stack.pop_back();
    }
  }
  a.reachable = seen;
  const std::vector<u32> rpo(postorder.rbegin(), postorder.rend());
  std::vector<i32> rpo_index(n, -1);
  for (u32 i = 0; i < rpo.size(); ++i) {
    rpo_index[rpo[i]] = static_cast<i32>(i);
  }
  const auto intersect = [&](i32 b1, i32 b2) {
    while (b1 != b2) {
      while (rpo_index[static_cast<u32>(b1)] >
             rpo_index[static_cast<u32>(b2)]) {
        b1 = a.idom[static_cast<u32>(b1)];
      }
      while (rpo_index[static_cast<u32>(b2)] >
             rpo_index[static_cast<u32>(b1)]) {
        b2 = a.idom[static_cast<u32>(b2)];
      }
    }
    return b1;
  };
  a.idom.assign(n, -1);
  a.idom[entry] = static_cast<i32>(entry);
  bool changed = true;
  while (changed) {
    changed = false;
    for (usize i = 1; i < rpo.size(); ++i) {
      const u32 b = rpo[i];
      i32 fresh = -1;
      for (u32 pred : a.pred[b]) {
        if (a.idom[pred] >= 0) {
          fresh = static_cast<i32>(pred);
          break;
        }
      }
      if (fresh < 0) {
        continue;
      }
      for (u32 pred : a.pred[b]) {
        if (a.idom[pred] >= 0 && static_cast<i32>(pred) != fresh) {
          fresh = intersect(static_cast<i32>(pred), fresh);
        }
      }
      if (a.idom[b] != fresh) {
        a.idom[b] = fresh;
        changed = true;
      }
    }
  }
  for (u32 b = 0; b < n; ++b) {
    if (a.idom[b] < 0) {
      a.idom[b] = static_cast<i32>(b);
    }
  }
  a.dom_children.assign(n, {});
  for (u32 b = 0; b < n; ++b) {
    if (b == entry || !a.reachable[b]) {
      continue;
    }
    const i32 parent = a.idom[b];
    if (parent >= 0 && static_cast<u32>(parent) != b) {
      a.dom_children[static_cast<u32>(parent)].push_back(b);
    }
  }
  a.dom_frontier.assign(n, {});
  for (u32 b = 0; b < n; ++b) {
    if (!a.reachable[b] || a.pred[b].size() < 2) {
      continue;
    }
    for (const u32 pred : a.pred[b]) {
      u32 runner = pred;
      while (runner != static_cast<u32>(a.idom[b])) {
        a.dom_frontier[runner].push_back(b);
        runner = static_cast<u32>(a.idom[runner]);
      }
    }
  }
  return a;
}

Operand resolve_all(const Analysis& a, Operand op) {
  u32 guard = 0;
  while (op.is<RegisterIdx>() && guard++ < MAX_RESOLVE_STEPS) {
    const RegisterIdx reg = op.as_register();
    if (!a.has_value(reg.idx)) {
      break;
    }
    op = a.value_of(reg.idx);
  }
  return op;
}

SsaValue operand_value(Operand op) {
  return SsaValue{false, false, std::move(op), 0, 0};
}

// Per-variable state for one promotion: where its phis sit, and
// whether the walk killed it.
struct VarState {
  std::vector<char> phi_at;
  std::vector<u32> phi_blocks;
  bool dead = false;
};

// Where this variable's phis sit: the iterated dominance frontier of
// its store blocks. A phi is recorded for a successor whose immediate
// dominator is not the block the value arrives from, and propagates
// from there. The set is all the placement decides; the walk below
// fills it.
void place_phis(const Analysis& a, const Var& var, VarState& work) {
  const u32 n = static_cast<u32>(a.blocks.size());
  work.phi_at.assign(n, 0);
  std::vector<char> defined(n, 0);
  for (const auto& [idx, block] : var.stores) {
    defined[block] = 1;
  }
  std::vector<u32> queue;
  for (u32 b = 0; b < n; ++b) {
    if (defined[b]) {
      queue.push_back(b);
    }
  }
  std::vector<char> has_phi(n, 0);
  for (usize head = 0; head < queue.size(); ++head) {
    const u32 block = queue[head];
    for (const u32 join : a.dom_frontier[block]) {
      if (has_phi[join]) {
        continue;
      }
      has_phi[join] = 1;
      queue.push_back(join);
    }
  }
  for (u32 b = 0; b < n; ++b) {
    if (has_phi[b]) {
      work.phi_at[b] = 1;
      work.phi_blocks.push_back(b);
    }
  }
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

struct RenameState {
  std::vector<std::vector<SsaValue>> stacks;
  std::vector<std::vector<SsaValue>> block_out;
  std::vector<char> phi_used;
};

// The single rename walk: dominator-tree order, one stack per
// variable. A store replaces the variable's current value with its
// (already resolved) operand; a load takes the stack top. Leaving a
// block records every variable's exit value, which is what the phis
// at its successors are filled from. A load with an empty stack kills
// its variable - there is no reaching definition on that path.
void rename_walk(const StorageState& state,
                 Analysis& a,
                 const std::vector<Var>& vars,
                 std::vector<VarState>& works,
                 RenameState& rs) {
  const u32 n = static_cast<u32>(a.blocks.size());
  const u32 var_count = static_cast<u32>(vars.size());
  rs.stacks.assign(var_count, {});
  rs.block_out.assign(n, std::vector<SsaValue>(var_count));
  rs.phi_used.assign(static_cast<usize>(var_count) * n, 0);
  const auto value_of = [&](const Operand& op) -> SsaValue {
    if (op.is<RegisterIdx>()) {
      const u32 reg = op.as_register().idx;
      if (a.has_reg_value(reg)) {
        return a.reg_value_of(reg);
      }
    }
    return operand_value(op);
  };
  const auto enter = [&](u32 block, std::vector<usize>& saved) {
    saved.assign(var_count, 0);
    for (u32 v = 0; v < var_count; ++v) {
      saved[v] = rs.stacks[v].size();
      if (!works[v].dead && block < works[v].phi_at.size() &&
          works[v].phi_at[block]) {
        rs.stacks[v].push_back(
            SsaValue{false, true, Operand::invalid(), v, block});
      }
    }
    for (const InstructionIdx idx : state.blocks[a.blocks[block]].instrs) {
      const ir::Instruction& inst = state.instrs[idx];
      const auto slot_var = [&](usize offset) -> i32 {
        if (offset >= inst.operands.size()) {
          return -1;
        }
        const Operand& op = state.operands[inst.operands.head() + offset];
        if (!op.is<RegisterIdx>()) {
          return -1;
        }
        return a.slot_of(op.as_register().idx);
      };
      if (inst.op == Opcode::Store && inst.operands.size() == 2) {
        const i32 v = slot_var(1);
        if (v >= 0 && !works[static_cast<u32>(v)].dead) {
          rs.stacks[static_cast<u32>(v)].push_back(
              value_of(state.operands[inst.operands.head()]));
        }
      } else if (inst.op == Opcode::Load && inst.operands.size() == 1 &&
                 inst.dst.is_valid()) {
        const i32 v = slot_var(0);
        if (v < 0 || works[static_cast<u32>(v)].dead) {
          continue;
        }
        auto& stack = rs.stacks[static_cast<u32>(v)];
        if (stack.empty()) {
          works[static_cast<u32>(v)].dead = true;
          continue;
        }
        const SsaValue top = stack.back();
        a.set_reg_value(inst.dst.idx, top);
        if (top.is_phi) {
          rs.phi_used[static_cast<usize>(v) * n + top.phi_block] = 1;
        }
      }
    }
    for (u32 v = 0; v < var_count; ++v) {
      rs.block_out[block][v] =
          rs.stacks[v].empty() ? SsaValue{} : rs.stacks[v].back();
    }
  };
  struct Frame {
    u32 block;
    usize child;
    std::vector<usize> saved;
  };
  std::vector<Frame> stack;
  {
    std::vector<usize> saved;
    enter(a.entry, saved);
    stack.push_back(Frame{a.entry, 0, std::move(saved)});
  }
  while (!stack.empty()) {
    Frame& frame = stack.back();
    if (frame.child < a.dom_children[frame.block].size()) {
      const u32 child = a.dom_children[frame.block][frame.child++];
      std::vector<usize> saved;
      enter(child, saved);
      stack.push_back(Frame{child, 0, std::move(saved)});
    } else {
      // Leaving the block restores every stack to its entry size:
      // the stores a block made are visible only to the blocks it
      // dominates, and a sibling subtree must not read them.
      for (u32 v = 0; v < var_count; ++v) {
        rs.stacks[v].resize(frame.saved[v]);
      }
      stack.pop_back();
    }
  }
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

void promote_function(StorageState& state,
                      ir::FunctionIdx fn,
                      PromoteScratch& scratch) {
  Analysis a = analyze(state, fn, scratch);
  if (a.vars.empty()) {
    return;
  }
  const u32 n = static_cast<u32>(a.blocks.size());
  const u32 var_count = static_cast<u32>(a.vars.size());
  std::vector<VarState> works(var_count);
  for (u32 v = 0; v < var_count; ++v) {
    const Var& var = a.vars[v];
    place_phis(a, var, works[v]);
    bool dead = !var.ok || var.loads.empty();
    for (const auto& [idx, block] : var.loads) {
      dead = dead || !a.reachable[block];
    }
    for (const auto& [idx, block] : var.stores) {
      dead = dead || !a.reachable[block];
    }
    // A phi is only materializable on Br edges: the other terminators
    // carry no block parameters for the join to read.
    for (const u32 block : works[v].phi_blocks) {
      for (const bool via_br : a.pred_is_br[block]) {
        dead = dead || !via_br;
      }
    }
    works[v].dead = dead;
  }

  RenameState rs;
  rename_walk(state, a, a.vars, works, rs);

  // A value that flows through a dead variable's phi is not a value
  // the survivor may take: propagate death along load results and
  // used phi incomings until it settles.
  bool changed = true;
  while (changed) {
    changed = false;
    for (u32 v = 0; v < var_count; ++v) {
      if (works[v].dead) {
        continue;
      }
      bool dies = false;
      for (const auto& [idx, block] : a.vars[v].loads) {
        const RegisterIdx dst = state.instrs[idx].dst;
        const SsaValue value = a.reg_value_of(dst.idx);
        dies = dies || (value.is_phi && works[value.phi_var].dead);
      }
      for (const u32 block : works[v].phi_blocks) {
        for (const u32 pred : a.pred[block]) {
          const SsaValue& incoming = rs.block_out[pred][v];
          dies = dies || incoming.undef ||
                 (incoming.is_phi && works[incoming.phi_var].dead);
        }
      }
      if (dies) {
        works[v].dead = true;
        changed = true;
      }
    }
  }

  // Phi registers are handed out in one fixed order - variable,
  // then block - so the numbers a later pass reads are a function of
  // the program, not of the walk that found them.
  std::vector<i32> phi_reg(static_cast<usize>(var_count) * n, -1);
  bool any = false;
  for (u32 v = 0; v < var_count; ++v) {
    if (works[v].dead) {
      continue;
    }
    any = true;
    const Var& var = a.vars[v];
    for (const u32 block : works[v].phi_blocks) {
      const RegisterIdx created = state.registers.emplace_back(ir::Register{
          .type = var.type, .def_idx = InstructionIdx(base::INVALID_IDX)});
      a.set_def(created.idx, static_cast<i32>(block));
      phi_reg[static_cast<usize>(v) * n + block] =
          static_cast<i32>(created.idx);
      a.phis[block].emplace_back(var.type, created);
    }
  }
  if (!any) {
    return;
  }

  const auto resolve_value = [&](const SsaValue& value,
                                 TypeIdx type) -> Operand {
    if (value.undef) {
      return zero_operand(state, type);
    }
    if (value.is_phi) {
      const i32 reg =
          phi_reg[static_cast<usize>(value.phi_var) * n + value.phi_block];
      if (reg < 0) {
        return zero_operand(state, type);
      }
      return Operand::from_register(RegisterIdx(static_cast<u32>(reg)), type);
    }
    return value.op;
  };

  for (u32 v = 0; v < var_count; ++v) {
    if (works[v].dead) {
      continue;
    }
    const Var& var = a.vars[v];
    for (const u32 block : works[v].phi_blocks) {
      for (u32 k = 0; k < a.pred[block].size(); ++k) {
        const u32 pred = a.pred[block][k];
        // An edge with no reaching definition is always followed by a
        // store before any load (the walk proved that for used phis),
        // so a constant is safe here and, unlike another block's phi,
        // dominates this predecessor.
        Operand value = resolve_value(rs.block_out[pred][v], var.type);
        if (value.is<RegisterIdx>()) {
          const u32 reg = value.as_register().idx;
          const i32 def = a.def_of(reg);
          if (def < 0 || static_cast<u32>(def) >= a.blocks.size() ||
              !dominates(a, static_cast<u32>(def), pred)) {
            value = zero_operand(state, var.type);
          }
        }
        value.type = var.type;
        const i32 slot = edge_slot(a, a.pred_edge[block][k]);
        a.br_args[static_cast<u32>(slot)].push_back(value);
      }
    }
    for (const auto& [idx, block] : var.loads) {
      const RegisterIdx dst = state.instrs[idx].dst;
      if (dst.is_valid()) {
        a.set_value(dst.idx, resolve_value(a.reg_value_of(dst.idx), var.type));
      }
    }
    noop(state.instrs[var.alloca]);
    for (const auto& [idx, block] : var.stores) {
      noop(state.instrs[idx]);
    }
    for (const auto& [idx, block] : var.loads) {
      noop(state.instrs[idx]);
    }
  }

  // Registers are single-definition, so substituting every use of a
  // load's result is valid for the whole function. Only this
  // function's own instructions can use them, so only they are read.
  for (const ir::BlockIdx block_id : a.blocks) {
    for (const InstructionIdx idx : state.blocks[block_id].instrs) {
      ir::Instruction& inst = state.instrs[idx];
      for (u32 offset = 0; offset < inst.operands.size(); ++offset) {
        Operand& op = state.operands[inst.operands.head() + offset];
        if (!op.is<RegisterIdx>()) {
          continue;
        }
        const u32 reg = op.as_register().idx;
        if (!a.has_value(reg)) {
          continue;
        }
        Operand value = resolve_all(a, a.value_of(reg));
        value.type = op.type;
        op = value;
      }
    }
  }
  materialize(state, a);
}

}  // namespace

void promote_allocas(StorageState& state) {
  PromoteScratch scratch;
  scratch.ensure(state.registers.size());
  const u32 count = static_cast<u32>(state.functions.size());
  for (u32 fn = 0; fn < count; ++fn) {
    promote_function(state, ir::FunctionIdx(fn), scratch);
  }
}

}  // namespace opt
