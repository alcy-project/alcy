// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/x86_64/allocator.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/direct/x86_64/frame.h"
#include "codegen/direct/x86_64/isa.h"
#include "codegen/direct/x86_64/minst.h"
#include "debug/dcheck.h"

namespace codegen::direct::x86_64 {

namespace {
// What one opcode does with its operands. `read0` and `read1` say which
// operand positions are values the opcode reads, `write0` whether it
// leaves a result in the first; a read of the position it also writes is
// what makes an opcode two-operand.
struct Shape {
  bool read0 = false;
  bool read1 = false;
  bool write0 = false;
};

bool is_float_op(const MOp op) {
  switch (op) {
    case MOp::Movss:
    case MOp::Movsd:
    case MOp::Fadd:
    case MOp::Fsub:
    case MOp::Fmul:
    case MOp::Fdiv:
    case MOp::Fneg:
    case MOp::Fcom:
    case MOp::CvtI2F:
    case MOp::CvtF2I:
    case MOp::CvtF2F: return true;
    default: return false;
  }
}

Shape shape_of(const MOp op) {
  switch (op) {
    case MOp::Mov:
    case MOp::Movzx:
    case MOp::Movsx:
    case MOp::Lea: return {.read0 = false, .read1 = true, .write0 = true};
    case MOp::Add:
    case MOp::Sub:
    case MOp::And:
    case MOp::Or:
    case MOp::Xor:
    case MOp::Imul:
    case MOp::Shl:
    case MOp::Sar:
    case MOp::Shr: return {.read0 = true, .read1 = true, .write0 = true};
    case MOp::Not:
    case MOp::Neg: return {.read0 = true, .read1 = false, .write0 = true};
    case MOp::Cmp:
    case MOp::Test: return {.read0 = true, .read1 = true, .write0 = false};
    case MOp::Idiv:
    case MOp::Udiv:
    case MOp::Umul:
    case MOp::Push: return {.read0 = true, .read1 = false, .write0 = false};
    case MOp::Setcc:
    case MOp::Pop: return {.read0 = false, .read1 = false, .write0 = true};
    case MOp::Jmp:
    case MOp::Jcc:
    case MOp::Call:
    case MOp::CallReg:
    case MOp::Ret:
    case MOp::Syscall:
    case MOp::Nop:
    case MOp::Cqo:
    case MOp::Movss:
    case MOp::Movsd:
    case MOp::Movdqu:
    case MOp::Fadd:
    case MOp::Fsub:
    case MOp::Fmul:
    case MOp::Fdiv:
    case MOp::Fneg:
    case MOp::Fcom:
    case MOp::CvtI2F:
    case MOp::CvtF2I:
    case MOp::CvtF2F:
    case MOp::RepMovsb:
    case MOp::RepStosb:
    case MOp::Ud2: return {};
  }
  return {};
}

// The registers allocation borrows, in the order reads take them. A
// divide reads its dividend and its sign out of `rax` and `rdx`, which
// the selector set up, so its one read takes `rcx` and only `rcx`.
constexpr Reg READ_SCRATCHES[] = {Reg::Rax, Reg::Rcx, Reg::Rdx, Reg::R10,
                                  Reg::R11};
constexpr Reg DIVISOR_SCRATCHES[] = {Reg::Rcx};

constexpr Mem slot(const i32 disp) {
  return make_mem(Reg::Rbp, std::nullopt, 1, disp);
}

// Whether a value of this many bytes rides in one register, which is
// what decides a move's shape. Anything else crosses as bytes.
bool register_sized(const u32 size) {
  return size == 1 || size == 2 || size == 4 || size == 8;
}

// The register a memory operand's base names, which a copy needs before
// it runs.
Reg reg_of(const RegRef& ref) {
  return std::get<Reg>(ref);
}

bool same_ref(const std::optional<RegRef>& a, const std::optional<RegRef>& b) {
  if (a.has_value() != b.has_value()) {
    return false;
  }
  if (!a.has_value()) {
    return true;
  }
  if (a->index() != b->index()) {
    return false;
  }
  if (const Reg* reg = std::get_if<Reg>(&*a); reg != nullptr) {
    return *reg == std::get<Reg>(*b);
  }
  return std::get<VReg>(*a).index == std::get<VReg>(*b).index;
}

bool same_mem(const Mem& a, const Mem& b) {
  return same_ref(a.base, b.base) && same_ref(a.index, b.index) &&
         a.scale == b.scale && a.disp == b.disp;
}

bool is_prologue(const MInst& inst) {
  return inst.op == MOp::Push && inst.count == 1 &&
         std::holds_alternative<Reg>(inst.ops[0]) &&
         std::get<Reg>(inst.ops[0]) == Reg::Rbp;
}

// The reference count of one memory operand across the body after the
// prologue. A pass that asks per position builds the table once: the
// count is a property of the whole body, not of the asking position.
// A slot a loop reads at its head can be live across the back edge
// even when that read appears before the store, so a forward scan
// alone is not enough.
// The table is keyed by what same_mem compares, never by the operand's
// raw bytes: two Mem values that compare equal are interchangeable as
// keys, whatever bytes their optionals and padding happen to hold.
struct MemKey {
  u64 base = 0;
  u64 index = 0;
  u8 scale = 1;
  i32 disp = 0;
  bool operator==(const MemKey&) const = default;
};

// Folds the register one ref names into one machine word: absent is
// zero, a VReg gets an odd code, a hardware register an even one, so no
// two distinct refs ever share a code.
u64 ref_code(const std::optional<RegRef>& ref) {
  if (!ref.has_value()) {
    return 0;
  }
  if (ref->index() == 0) {
    return 1 + (static_cast<u64>(std::get<VReg>(*ref).index) << 1);
  }
  return 2 + (static_cast<u64>(static_cast<u8>(std::get<Reg>(*ref))) << 1);
}

MemKey mem_key(const Mem& mem) {
  return MemKey{ref_code(mem.base), ref_code(mem.index), mem.scale, mem.disp};
}

struct MemKeyHash {
  usize operator()(const MemKey& key) const {
    u64 hash = key.base;
    const auto mix = [&hash](u64 word) {
      hash ^= word + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    };
    mix(key.index);
    mix(key.scale);
    mix(static_cast<u32>(key.disp));
    return static_cast<usize>(hash);
  }
};

std::unordered_map<MemKey, u32, MemKeyHash> mem_reference_counts(
    const std::vector<MInst>& out) {
  std::unordered_map<MemKey, u32, MemKeyHash> counts;
  // The distinct operands are at most one per operand slot; reserving
  // keeps the map from rehashing through its growth steps.
  counts.reserve(64);
  u32 start = 0;
  while (start < out.size() && !is_prologue(out[start])) {
    ++start;
  }
  for (u32 i = start; i < out.size(); ++i) {
    if (i > start && is_prologue(out[i])) {
      break;
    }
    for (u32 k = 0; k < out[i].count; ++k) {
      if (const Mem* other = std::get_if<Mem>(&out[i].ops[k]);
          other != nullptr) {
        ++counts[mem_key(*other)];
      }
    }
  }
  return counts;
}

u32 reference_count(const std::unordered_map<MemKey, u32, MemKeyHash>& counts,
                    const Mem& mem) {
  const auto found = counts.find(mem_key(mem));
  return found == counts.end() ? 0 : found->second;
}

// The branch that tests a boolean for false takes the opposite condition
// from the one that produced it.
Cond invert(const Cond cond) {
  switch (cond) {
    case Cond::O: return Cond::No;
    case Cond::No: return Cond::O;
    case Cond::E: return Cond::Ne;
    case Cond::Ne: return Cond::E;
    case Cond::L: return Cond::Ge;
    case Cond::Le: return Cond::G;
    case Cond::G: return Cond::Le;
    case Cond::Ge: return Cond::L;
    case Cond::B: return Cond::Ae;
    case Cond::Be: return Cond::A;
    case Cond::A: return Cond::Be;
    case Cond::Ae: return Cond::B;
    case Cond::S: return Cond::Ns;
    case Cond::Ns: return Cond::S;
    case Cond::P: return Cond::Np;
    case Cond::Np: return Cond::P;
  }
  return Cond::E;
}

// True when `reg` is not read again before an instruction overwrites it.
// Backward liveness over the body's control-flow graph, for the GPRs
// the peephole folds reason about. A register is live at a point when
// some path from there reads it before any redefinition; calls clobber
// the caller-saved set and preserve the callee-saved one, and the
// implicit register effects of division, sign extension and the string
// instructions are part of the transfer. A read-modify-write (Add and
// friends) reads its destination, so the use wins over the write.
class BodyLiveness {
 public:
  explicit BodyLiveness(const std::vector<MInst>& insts) : insts_(insts) {
    // Block starts: the first instruction and every labeled one.
    starts_.push_back(0);
    for (u32 i = 1; i < insts.size(); ++i) {
      if (insts[i].label != MInst::NO_LABEL) {
        starts_.push_back(i);
      }
    }
    for (u32 b = 0; b < starts_.size(); ++b) {
      Block block;
      block.begin = starts_[b];
      block.end = b + 1 < starts_.size() ? starts_[b + 1]
                                         : static_cast<u32>(insts.size());
      const MInst& first = insts[block.begin];
      if (first.label != MInst::NO_LABEL) {
        label_block_[first.label] = b;
      }
      blocks_.push_back(block);
    }
    for (u32 b = 0; b < blocks_.size(); ++b) {
      Block& block = blocks_[b];
      const MInst& last = insts[block.end - 1];
      bool ends_uncond = last.op == MOp::Ret || last.op == MOp::Ud2;
      for (u32 j = block.begin; j < block.end; ++j) {
        if (insts[j].op != MOp::Jmp && insts[j].op != MOp::Jcc) {
          continue;
        }
        for (u32 k = 0; k < insts[j].count; ++k) {
          if (const Label* target = std::get_if<Label>(&insts[j].ops[k]);
              target != nullptr) {
            const auto found = label_block_.find(target->id);
            if (found != label_block_.end()) {
              block.succs.push_back(found->second);
              if (insts[j].op == MOp::Jmp) {
                ends_uncond = true;
              }
            }
          }
        }
      }
      if (!ends_uncond && b + 1 < blocks_.size()) {
        block.succs.push_back(b + 1);
      }
    }
    // The use and def of an instruction is fixed: computed once here,
    // read by the fixpoint below and by every dead_after query, where
    // recomputing ran the operand walk once per round and once per
    // query.
    use_.resize(insts.size());
    def_.resize(insts.size());
    for (u32 j = 0; j < insts.size(); ++j) {
      use_def(insts[j], use_[j], def_[j]);
    }
    live_out_.assign(blocks_.size(), 0);
    live_in_.assign(blocks_.size(), 0);
    bool changed = true;
    while (changed) {
      changed = false;
      for (u32 b = static_cast<u32>(blocks_.size()); b-- > 0;) {
        u32 out = 0;
        for (const u32 s : blocks_[b].succs) {
          out |= live_in_[s];
        }
        u32 live = out;
        for (u32 j = blocks_[b].end; j-- > blocks_[b].begin;) {
          const u32 use = use_[j];
          const u32 def = def_[j];
          live = (live & ~def) | use;
        }
        if (out != live_out_[b] || live != live_in_[b]) {
          live_out_[b] = out;
          live_in_[b] = live;
          changed = true;
        }
      }
    }
  }

  // Whether the register is dead from instruction `at` onward: not read
  // along any path before a redefinition that does not also read it.
  bool dead_after(u32 at, Reg reg) const {
    if (at >= insts_.size()) {
      return true;
    }
    const u32 b = block_of(at);
    const u32 bit = bit_of(reg);
    for (u32 j = at; j < blocks_[b].end; ++j) {
      const u32 use = use_[j];
      const u32 def = def_[j];
      if ((use & bit) != 0) {
        return false;
      }
      if ((def & bit) != 0) {
        return true;
      }
    }
    return (live_out_[b] & bit) == 0;
  }

 private:
  struct Block {
    u32 begin = 0;
    u32 end = 0;
    std::vector<u32> succs;
  };

  static u32 bit_of(Reg reg) {
    return is_xmm(reg) ? 0 : 1u << static_cast<u8>(reg);
  }

  u32 block_of(u32 at) const {
    for (u32 b = static_cast<u32>(blocks_.size()); b-- > 0;) {
      if (at >= blocks_[b].begin) {
        return b;
      }
    }
    return 0;
  }

  void use_def(const MInst& inst, u32& use, u32& def) const {
    // An instruction may write registers its operands do not name (inline
    // asm clobbers); those registers die here as if the operands said so.
    def |= static_cast<u32>(inst.extra_def);
    switch (inst.op) {
      case MOp::Call:
      case MOp::CallReg:
        use |= bit_of(Reg::Rdi) | bit_of(Reg::Rsi) | bit_of(Reg::Rdx) |
               bit_of(Reg::Rcx) | bit_of(Reg::R8) | bit_of(Reg::R9);
        def |= bit_of(Reg::Rax) | bit_of(Reg::Rcx) | bit_of(Reg::Rdx) |
               bit_of(Reg::Rsi) | bit_of(Reg::Rdi) | bit_of(Reg::R8) |
               bit_of(Reg::R9) | bit_of(Reg::R10) | bit_of(Reg::R11);
        break;
      case MOp::Syscall:
        use |= bit_of(Reg::Rax) | bit_of(Reg::Rdi) | bit_of(Reg::Rsi) |
               bit_of(Reg::Rdx) | bit_of(Reg::R10) | bit_of(Reg::R8) |
               bit_of(Reg::R9);
        def |= bit_of(Reg::Rax) | bit_of(Reg::Rcx) | bit_of(Reg::R11);
        break;
      case MOp::Idiv:
      case MOp::Udiv:
        use |= bit_of(Reg::Rax) | bit_of(Reg::Rdx);
        def |= bit_of(Reg::Rax) | bit_of(Reg::Rdx);
        break;
      case MOp::Cqo:
        use |= bit_of(Reg::Rax);
        def |= bit_of(Reg::Rdx);
        break;
      case MOp::Umul:
        use |= bit_of(Reg::Rax) | bit_of(Reg::Rdx);
        def |= bit_of(Reg::Rax) | bit_of(Reg::Rdx);
        break;
      case MOp::RepMovsb:
        use |= bit_of(Reg::Rsi) | bit_of(Reg::Rdi) | bit_of(Reg::Rcx);
        def |= bit_of(Reg::Rsi) | bit_of(Reg::Rdi) | bit_of(Reg::Rcx);
        break;
      case MOp::RepStosb:
        use |= bit_of(Reg::Rax) | bit_of(Reg::Rdi) | bit_of(Reg::Rcx);
        def |= bit_of(Reg::Rdi) | bit_of(Reg::Rcx);
        break;
      default: break;
    }
    const Shape shape = shape_of(inst.op);
    for (u32 k = 0; k < inst.count; ++k) {
      if (const Reg* r = std::get_if<Reg>(&inst.ops[k]);
          r != nullptr && !is_xmm(*r)) {
        const u32 bit = bit_of(*r);
        if ((k == 0 && shape.read0) || (k == 1 && shape.read1)) {
          use |= bit;
        }
        if (k == 0 && shape.write0) {
          def |= bit;
        }
      } else if (const Mem* m = std::get_if<Mem>(&inst.ops[k]); m != nullptr) {
        for (const auto& part : {m->base, m->index}) {
          if (part && std::holds_alternative<Reg>(*part) &&
              !is_xmm(std::get<Reg>(*part))) {
            use |= bit_of(std::get<Reg>(*part));
          }
        }
      }
    }
    if (inst.op == MOp::CallReg) {
      for (u32 k = 0; k < inst.count; ++k) {
        if (const Reg* r = std::get_if<Reg>(&inst.ops[k]);
            r != nullptr && !is_xmm(*r)) {
          use |= bit_of(*r);
        }
      }
    }
  }

  const std::vector<MInst>& insts_;
  std::vector<u32> starts_;
  std::vector<Block> blocks_;
  std::unordered_map<u32, u32> label_block_;
  std::vector<u32> live_in_;
  std::vector<u32> live_out_;
  std::vector<u32> use_;
  std::vector<u32> def_;
};

// A copy whose only use is the store right after it is dead: the store can
// name the source register itself. The copy is kept while the intermediate
// register is still live further down the same block.
void fold_copy_store(std::vector<MInst>& out, const BodyLiveness& liveness) {
  for (u32 at = 0; at + 1 < out.size(); ++at) {
    const MInst& copy = out[at];
    if (copy.op != MOp::Mov || copy.count != 2) {
      continue;
    }
    const Reg* through = std::get_if<Reg>(&copy.ops[0]);
    const Reg* value = std::get_if<Reg>(&copy.ops[1]);
    if (through == nullptr || value == nullptr || *through == *value) {
      continue;
    }
    MInst& store = out[at + 1];
    if (store.op != MOp::Mov || store.count != 2 ||
        !std::holds_alternative<Mem>(store.ops[0]) ||
        !std::holds_alternative<Reg>(store.ops[1]) ||
        std::get<Reg>(store.ops[1]) != *through) {
      continue;
    }
    if (!liveness.dead_after(at + 2, *through)) {
      continue;
    }
    // The copy may open a block. Keep that label on the surviving store;
    // two labels cannot share one instruction, so leave both in place.
    if (copy.label != MInst::NO_LABEL) {
      if (store.label != MInst::NO_LABEL) {
        continue;
      }
      store.label = copy.label;
    }
    store.ops[1] = Operand{*value};
    // Mark, do not erase: the liveness is computed for the pre-fold body,
    // and erasing would shift the indices later folds query.
    out[at] = make_inst(MOp::Nop, 8);
  }
}

// A branch that fills block parameters emits one move per parameter. When
// those parameters live in registers, two moves can form a cycle (a <- b,
// b <- a); one scratch register breaks every such chain.
void lower_parallel_copies(std::vector<MInst>& out) {
  // The runs to replace, recorded in source order: one rebuild at the
  // end splices them all, where an erase and an insert per run shifted
  // the whole tail twice per run.
  struct Splice {
    u32 at;
    u32 end;
    std::vector<MInst> lowered;
  };
  std::vector<Splice> splices;
  for (u32 at = 0; at < out.size();) {
    u32 end = at;
    while (end < out.size() && out[end].op == MOp::Mov && out[end].count == 2 &&
           std::holds_alternative<Reg>(out[end].ops[0]) &&
           std::holds_alternative<Reg>(out[end].ops[1]) &&
           out[end].label == MInst::NO_LABEL) {
      ++end;
    }
    if (end == at || end >= out.size() ||
        (out[end].op != MOp::Jmp && out[end].op != MOp::Jcc &&
         out[end].op != MOp::Ret)) {
      at = end + 1;
      continue;
    }
    std::vector<std::pair<Reg, Reg>> moves;
    for (u32 i = at; i < end; ++i) {
      moves.emplace_back(std::get<Reg>(out[i].ops[0]),
                         std::get<Reg>(out[i].ops[1]));
    }
    std::vector<MInst> lowered;
    // A permutation of registers needs a scratch: copying each pair in
    // order would overwrite a source before another move reads it. A
    // single move or a chain with a free source needs no scratch.
    bool permutation = moves.size() > 1;
    for (u32 i = 0; i < moves.size() && permutation; ++i) {
      if (moves[i].first == moves[i].second || moves[i].first == Reg::Rax ||
          moves[i].second == Reg::Rax) {
        permutation = false;
        break;
      }
      for (u32 j = 0; j < i; ++j) {
        if (moves[j].first == moves[i].first ||
            moves[j].second == moves[i].second) {
          permutation = false;
          break;
        }
      }
    }
    if (permutation) {
      for (const auto& move : moves) {
        bool is_source = false;
        for (const auto& other : moves) {
          if (other.second == move.first) {
            is_source = true;
            break;
          }
        }
        if (!is_source) {
          permutation = false;
          break;
        }
      }
    }
    if (permutation) {
      lowered.push_back(make_inst(MOp::Mov, 8, Operand{Reg::Rax},
                                  Operand{moves.front().first}));
      u32 at_cycle = 0;
      const Reg first_dst = moves.front().first;
      while (at_cycle < moves.size()) {
        const Reg dst = moves[at_cycle].first;
        const Reg source = moves[at_cycle].second;
        const Reg from = source == first_dst ? Reg::Rax : source;
        lowered.push_back(make_inst(MOp::Mov, 8, Operand{dst}, Operand{from}));
        moves.erase(moves.begin() + at_cycle);
        u32 next = moves.size();
        for (u32 k = 0; k < moves.size(); ++k) {
          if (moves[k].first == source) {
            next = k;
            break;
          }
        }
        at_cycle = next;
      }
    } else {
      // Emit only moves whose source is no longer a destination, so a
      // chain `a <- b, b <- c` runs as `b <- c` then `a <- b`. A real
      // cycle has no such move; pin one source in Rax to break it.
      while (!moves.empty()) {
        bool ready = false;
        for (u32 i = 0; i < moves.size(); ++i) {
          const Reg dst = moves[i].first;
          const Reg src = moves[i].second;
          if (dst == src) {
            moves.erase(moves.begin() + i);
            ready = true;
            break;
          }
          // A destination still named as another pending move's source
          // must wait: that move needs the old value it holds.
          bool needed_as_source = false;
          for (u32 j = 0; j < moves.size(); ++j) {
            if (j != i && moves[j].second == dst) {
              needed_as_source = true;
              break;
            }
          }
          if (!needed_as_source) {
            lowered.push_back(
                make_inst(MOp::Mov, 8, Operand{dst}, Operand{src}));
            moves.erase(moves.begin() + i);
            ready = true;
            break;
          }
        }
        if (ready) {
          continue;
        }
        const Reg pinned = moves.front().second;
        lowered.push_back(
            make_inst(MOp::Mov, 8, Operand{Reg::Rax}, Operand{pinned}));
        for (auto& move : moves) {
          if (move.second == pinned) {
            move.second = Reg::Rax;
          }
        }
      }
    }
    splices.push_back(Splice{at, end, std::move(lowered)});
    at = end + 1;
  }
  if (splices.empty()) {
    return;
  }
  u32 total = static_cast<u32>(out.size());
  for (const Splice& s : splices) {
    total += static_cast<u32>(s.lowered.size()) - (s.end - s.at);
  }
  std::vector<MInst> result;
  result.reserve(total);
  u32 copied = 0;
  for (const Splice& s : splices) {
    result.insert(result.end(), out.begin() + copied, out.begin() + s.at);
    result.insert(result.end(), s.lowered.begin(), s.lowered.end());
    copied = s.end;
  }
  result.insert(result.end(), out.begin() + copied, out.end());
  out = std::move(result);
}

// A value loaded into a scratch register and immediately copied again can
// be copied directly when the scratch has no other use before it is
// overwritten.
void fold_copy_chain(std::vector<MInst>& out, const BodyLiveness& liveness) {
  for (u32 at = 0; at + 1 < out.size(); ++at) {
    const MInst& first = out[at];
    if ((first.op != MOp::Mov && first.op != MOp::Lea) || first.count != 2 ||
        first.label != MInst::NO_LABEL) {
      continue;
    }
    const Reg* through = std::get_if<Reg>(&first.ops[0]);
    if (through == nullptr) {
      continue;
    }
    const auto* address =
        first.op == MOp::Lea ? std::get_if<Mem>(&first.ops[1]) : nullptr;
    const auto* source =
        address != nullptr ? nullptr : std::get_if<Reg>(&first.ops[1]);
    const auto* source_mem = std::get_if<Mem>(&first.ops[1]);
    if ((source == nullptr && source_mem == nullptr && address == nullptr) ||
        (source != nullptr && *source == *through) ||
        (source_mem != nullptr &&
         ((source_mem->base.has_value() &&
           std::holds_alternative<Reg>(*source_mem->base) &&
           std::get<Reg>(*source_mem->base) == *through) ||
          (source_mem->index.has_value() &&
           std::holds_alternative<Reg>(*source_mem->index) &&
           std::get<Reg>(*source_mem->index) == *through)))) {
      continue;
    }
    MInst& second = out[at + 1];
    if (second.op != MOp::Mov || second.count != 2 ||
        second.label != MInst::NO_LABEL ||
        !std::holds_alternative<Reg>(second.ops[0]) ||
        !std::holds_alternative<Reg>(second.ops[1]) ||
        std::get<Reg>(second.ops[1]) != *through) {
      continue;
    }
    if (!liveness.dead_after(at + 2, *through)) {
      continue;
    }
    if (address != nullptr) {
      second.op = MOp::Lea;
    }
    second.ops[1] = first.ops[1];
    out[at] = make_inst(MOp::Nop, 8);
  }
}

// Replaces an address computed into a scratch with the frame reference it
// names. An alloca's value is rematerialized at every use, so computing
// it into a register only to dereference that register is dead work.
void fold_addressed_memory(std::vector<MInst>& out) {
  for (u32 at = 0; at + 1 < out.size(); ++at) {
    MInst& addr = out[at];
    if (addr.op != MOp::Lea || addr.count != 2) {
      continue;
    }
    const Reg* into = std::get_if<Reg>(&addr.ops[0]);
    const Mem* from = std::get_if<Mem>(&addr.ops[1]);
    if (into == nullptr || from == nullptr || !from->base.has_value() ||
        !std::holds_alternative<Reg>(*from->base) ||
        std::get<Reg>(*from->base) != Reg::Rbp) {
      continue;
    }
    MInst& use = out[at + 1];
    for (u32 k = 0; k < use.count; ++k) {
      Mem* mem = std::get_if<Mem>(&use.ops[k]);
      if (mem == nullptr || !mem->base.has_value() ||
          !std::holds_alternative<Reg>(*mem->base) ||
          std::get<Reg>(*mem->base) != *into) {
        continue;
      }
      if (mem->index.has_value() && std::holds_alternative<Reg>(*mem->index) &&
          std::get<Reg>(*mem->index) == *into) {
        break;
      }
      if (addr.label != MInst::NO_LABEL) {
        if (use.label != MInst::NO_LABEL) {
          continue;
        }
        use.label = addr.label;
      }
      mem->base = Reg::Rbp;
      mem->disp += from->disp;
      // Marked, not erased: an erase shifts the whole tail, and the
      // final pass drops the unlabeled no-op for free.
      out[at] = make_inst(MOp::Nop, 8);
      break;
    }
  }
}

// Forwards a stored register to the load that immediately reads it. A
// slot whose address is never taken and which no later instruction names
// cannot be observed between the two, so the store is dead. The count
// table is never decremented here: a table count of two names exactly
// this store and its load, so a fold consumes the only two references any
// other fold could match.
void fold_store_load(std::vector<MInst>& out,
                     const std::vector<i32>& addressed) {
  const std::unordered_map<MemKey, u32, MemKeyHash> counts =
      mem_reference_counts(out);
  for (u32 at = 0; at + 1 < out.size(); ++at) {
    MInst& store = out[at];
    if (store.op != MOp::Mov || store.count != 2 ||
        store.label != MInst::NO_LABEL) {
      continue;
    }
    const Mem* written = std::get_if<Mem>(&store.ops[0]);
    const Reg* value = std::get_if<Reg>(&store.ops[1]);
    MInst& load = out[at + 1];
    const Mem* read = std::get_if<Mem>(&load.ops[1]);
    if (written == nullptr || value == nullptr || load.op != MOp::Mov ||
        load.count != 2 || load.label != MInst::NO_LABEL ||
        !std::holds_alternative<Reg>(load.ops[0]) || read == nullptr ||
        !same_mem(*written, *read) || written->index.has_value() ||
        !written->base.has_value() ||
        !std::holds_alternative<Reg>(*written->base) ||
        std::get<Reg>(*written->base) != Reg::Rbp ||
        std::find(addressed.begin(), addressed.end(), written->disp) !=
            addressed.end() ||
        reference_count(counts, *written) != 2) {
      continue;
    }
    load.ops[1] = Operand{*value};
    // Marked, not erased: an erase shifts the whole tail.
    out[at] = make_inst(MOp::Nop, 8);
  }
}

// A load that immediately follows a store of the same slot can read the
// stored register directly. The store stays, so other readers of the
// slot still see the value.
void fold_store_copy(std::vector<MInst>& out) {
  for (u32 at = 0; at + 1 < out.size(); ++at) {
    MInst& store = out[at];
    if (store.op != MOp::Mov || store.count != 2 ||
        store.label != MInst::NO_LABEL) {
      continue;
    }
    const Mem* written = std::get_if<Mem>(&store.ops[0]);
    const Reg* value = std::get_if<Reg>(&store.ops[1]);
    MInst& load = out[at + 1];
    const Mem* read = std::get_if<Mem>(&load.ops[1]);
    if (written == nullptr || value == nullptr || read == nullptr ||
        !same_mem(*written, *read) || load.op != MOp::Mov || load.count != 2 ||
        load.label != MInst::NO_LABEL ||
        !std::holds_alternative<Reg>(load.ops[0]) ||
        store.width != load.width) {
      continue;
    }
    load.ops[1] = Operand{*value};
  }
}

// Turns `cmp; setcc; store bool; load bool; test bool; jcc` into a
// conditional branch on the original comparison. The boolean has no
// other use on this path, and the comparison's flags survive until the
// branch once the intervening copies are gone.
void fold_bool_branch(std::vector<MInst>& out) {
  std::unordered_map<MemKey, u32, MemKeyHash> counts =
      mem_reference_counts(out);
  for (u32 at = 0; at + 5 < out.size(); ++at) {
    const MInst& cmp = out[at];
    const MInst& set = out[at + 1];
    const MInst& store = out[at + 2];
    const MInst& load = out[at + 3];
    const MInst& test = out[at + 4];
    MInst& branch = out[at + 5];
    if ((cmp.op != MOp::Cmp && cmp.op != MOp::Test) || cmp.count != 2 ||
        set.op != MOp::Setcc || set.count != 1 ||
        !std::holds_alternative<Reg>(set.ops[0]) || store.op != MOp::Mov ||
        store.count != 2 || !std::holds_alternative<Mem>(store.ops[0]) ||
        !std::holds_alternative<Reg>(store.ops[1]) ||
        std::get<Reg>(store.ops[1]) != std::get<Reg>(set.ops[0]) ||
        (load.op != MOp::Mov && load.op != MOp::Movzx) || load.count != 2 ||
        !std::holds_alternative<Reg>(load.ops[0]) ||
        !std::holds_alternative<Reg>(test.ops[0]) ||
        std::get<Reg>(test.ops[0]) != std::get<Reg>(load.ops[0]) ||
        !std::holds_alternative<Mem>(load.ops[1]) ||
        !same_mem(std::get<Mem>(store.ops[0]), std::get<Mem>(load.ops[1])) ||
        test.op != MOp::Cmp || test.count != 2 ||
        !std::holds_alternative<Imm>(test.ops[1]) ||
        std::get<Imm>(test.ops[1]).value != 0 || branch.op != MOp::Jcc ||
        branch.count != 1 ||
        (branch.cond != Cond::Ne && branch.cond != Cond::E)) {
      continue;
    }
    bool labeled = false;
    for (u32 k = 1; k < 5; ++k) {
      if (out[at + k].label != MInst::NO_LABEL) {
        labeled = true;
      }
    }
    if (labeled || reference_count(counts, std::get<Mem>(store.ops[0])) != 2) {
      continue;
    }
    branch.cond = branch.cond == Cond::Ne ? set.cond : invert(set.cond);
    // The fold consumes exactly the two references this count tracked.
    if (const auto found = counts.find(mem_key(std::get<Mem>(store.ops[0])));
        found != counts.end()) {
      found->second -= 2;
    }
    // Marked, not erased: an erase shifts the whole tail. The four
    // instructions the fold consumed sit behind the branch, which the
    // walk reaches next and reads as no-ops.
    for (u32 k = at + 1; k < at + 5; ++k) {
      out[k] = make_inst(MOp::Nop, 8);
    }
  }
}

}  // namespace

void allocate(Body& body, const Frame& frame) {
  std::vector<MInst> out;
  // The expansion of one IR instruction into its machine form is two
  // or three instructions, and the folds remove a few; a reserve at
  // the IR count grows once the expansion passes it, and every growth
  // copies the whole body.
  out.reserve(body.insts.size() * 8 + 16);

  // The entry sequence. A frame pointer stands on every function so a
  // panic walk reads the chain. The call that entered left rsp at 8 mod
  // 16, and every `call` below needs rsp at 0 mod 16: the frame pointer
  // is one push, so the total number of pushes must be odd. Pushing one
  // more when the count so far is even keeps it odd.
  out.push_back(make_inst(MOp::Push, 8, Operand{Reg::Rbp}));
  out.push_back(make_inst(MOp::Mov, 8, Operand{Reg::Rbp}, Operand{Reg::Rsp}));
  // Save the borrowed registers into the slots the epilogue reads. Pushing
  // them would leave their values above the frame and make the stack
  // misaligned at every call in the body.
  u32 saved = 1;  // the frame pointer pushed above
  for (u32 i = 0; i < std::size(ALLOCATABLE); ++i) {
    if (frame.allocatable_mask & (1u << i)) {
      out.push_back(make_inst(MOp::Push, 8, Operand{ALLOCATABLE[i]}));
      ++saved;
    }
  }
  if (saved % 2 == 0) {
    out.push_back(make_inst(MOp::Push, 8, Operand{Reg::Rax}));
  }
  if (frame.size != 0) {
    out.push_back(
        make_inst(MOp::Sub, 8, Operand{Reg::Rsp}, Operand{Imm{frame.size}}));
  }
  // Spill the callee-saved XMM scratch into the two slots reserved at
  // the bottom of the frame (the last 32 bytes below rbp).
  if (frame.uses_xmm) {
    out.push_back(make_inst(MOp::Movdqu, 16,
                            Operand{make_mem(Reg::Rbp, std::nullopt, 1,
                                             -static_cast<i32>(frame.size))},
                            Operand{Reg::Xmm14}));
    out.push_back(
        make_inst(MOp::Movdqu, 16,
                  Operand{make_mem(Reg::Rbp, std::nullopt, 1,
                                   -static_cast<i32>(frame.size - 16))},
                  Operand{Reg::Xmm15}));
  }

  u32 next_scratch = 0;
  const std::span<const Reg> read_pool = std::span<const Reg>(READ_SCRATCHES);
  // A divide's one read takes `rcx`, the register neither of the two the
  // opcode reads its dividend and its sign out of.
  const std::span<const Reg> divisor_pool =
      std::span<const Reg>(DIVISOR_SCRATCHES);
  // The pool this instruction's reads borrow from, rebound per
  // instruction.
  std::span<const Reg> pool = read_pool;

  // The label the instruction being lowered opens, held until the first
  // byte of its lowering is written. Materialization emits before the
  // opcode it serves, so a block's label belongs on that first byte, not
  // on the opcode that follows it.
  u32 pending_label = MInst::NO_LABEL;
  // The IR instruction being lowered this round, stamped on the
  // first machine instruction its expansion emits so a line table
  // names that byte after allocation.
  u32 current_src = MInst::NO_SRC;
  const auto push_labeled = [&](MInst inst) {
    if (pending_label != MInst::NO_LABEL) {
      inst.label = pending_label;
      pending_label = MInst::NO_LABEL;
    }
    if (inst.src == MInst::NO_SRC) {
      inst.src = current_src;
    }
    out.push_back(inst);
  };

  const auto pointee_of = [&](const VReg vreg) -> std::optional<i32> {
    if (vreg.index < frame.vreg_pointee.size() &&
        frame.vreg_pointee[vreg.index] != Frame::NO_POINTEE) {
      return frame.vreg_pointee[vreg.index];
    }
    return std::nullopt;
  };

  // Brings one vreg's value into a scratch, reading the slot at the
  // width the value holds: a narrower read zero-extends, so the high
  // bytes a wider one would carry are never there to mistake for data.
  const auto load_value = [&](const VReg vreg) -> Reg {
    DCHECK(next_scratch < pool.size());
    const Reg into = pool[next_scratch++];
    if (const std::optional<i32> pointee = pointee_of(vreg);
        pointee.has_value()) {
      push_labeled(
          make_inst(MOp::Lea, 8, Operand{into}, Operand{slot(*pointee)}));
      return into;
    }
    if (vreg.index < body.vreg_reg.size() &&
        body.vreg_reg[vreg.index].has_value()) {
      return *body.vreg_reg[vreg.index];
    }
    DCHECK(vreg.index < frame.vreg_disp.size());
    DCHECK(vreg.index < frame.vreg_size.size());
    // A register holds one word; a wider slot's later words are named
    // by `SlotRef` with an offset, so the first word is all a plain read
    // of the vreg can ask for.
    const u8 width = static_cast<u8>(
        frame.vreg_size[vreg.index] > 8 ? 8 : frame.vreg_size[vreg.index]);
    const Mem from = slot(frame.vreg_disp[vreg.index]);
    if (width == 1 || width == 2) {
      // A narrow value extends itself the way its type reads: signed to
      // its sign, unsigned to zero, so the 32-bit opcodes that follow
      // see the value the source wrote.
      const MOp widen = frame.vreg_signed[vreg.index] ? MOp::Movsx : MOp::Movzx;
      push_labeled(make_inst(widen, width, Operand{into}, Operand{from}));
    } else {
      push_labeled(make_inst(MOp::Mov, width == 3 ? 4 : width, Operand{into},
                             Operand{from}));
    }
    return into;
  };

  // Brings one vreg's *address* into a scratch, which is the only thing
  // a slot wider than a register offers.
  const auto load_address = [&](const VReg vreg) -> Reg {
    DCHECK(next_scratch < pool.size());
    const Reg into = pool[next_scratch++];
    if (const std::optional<i32> pointee = pointee_of(vreg);
        pointee.has_value()) {
      push_labeled(
          make_inst(MOp::Lea, 8, Operand{into}, Operand{slot(*pointee)}));
    } else {
      DCHECK(vreg.index < frame.vreg_disp.size());
      push_labeled(make_inst(MOp::Lea, 8, Operand{into},
                             Operand{slot(frame.vreg_disp[vreg.index])}));
    }
    return into;
  };

  // The frame displacement one vreg's storage starts at, which a slot
  // reference is relative to. A vreg an `alloca` defines names its own
  // storage, so that is the base its fields read from.
  const auto disp_of = [&](const u32 vreg) -> i32 {
    if (vreg < frame.vreg_pointee.size() &&
        frame.vreg_pointee[vreg] != Frame::NO_POINTEE) {
      return frame.vreg_pointee[vreg];
    }
    return frame.vreg_disp[vreg];
  };

  // Rewrites one read operand: a vreg becomes the register it was
  // brought into, a memory operand's vreg base and index theirs, and a
  // slot reference the frame reference it names.
  const auto resolve = [&](const Operand& operand) -> Operand {
    if (const VReg* vreg = std::get_if<VReg>(&operand); vreg != nullptr) {
      return Operand{load_value(*vreg)};
    }
    if (const Mem* mem = std::get_if<Mem>(&operand); mem != nullptr) {
      Mem resolved = *mem;
      if (resolved.base.has_value()) {
        if (const VReg* vreg = std::get_if<VReg>(&*resolved.base);
            vreg != nullptr) {
          resolved.base = load_value(*vreg);
        }
      }
      if (resolved.index.has_value()) {
        if (const VReg* vreg = std::get_if<VReg>(&*resolved.index);
            vreg != nullptr) {
          resolved.index = load_value(*vreg);
        }
      }
      return Operand{resolved};
    }
    if (const SlotRef* ref = std::get_if<SlotRef>(&operand); ref != nullptr) {
      return Operand{slot(static_cast<i32>(disp_of(ref->vreg) + ref->offset))};
    }
    return operand;
  };

  // The bytes one vreg's slot holds, which is what decides a move's
  // shape.
  const auto size_of = [&](const VReg vreg) -> u32 {
    DCHECK(vreg.index < frame.vreg_size.size());
    return frame.vreg_size[vreg.index];
  };

  for (MInst& inst : body.insts) {
    next_scratch = 0;
    current_src = inst.src;
    pending_label = inst.label;
    inst.label = MInst::NO_LABEL;
    if (inst.op == MOp::Ret) {
      // The exit, where the IR ended: restore the borrowed XMM scratch
      // and give the frame back to the caller.
      if (frame.uses_xmm) {
        push_labeled(make_inst(
            MOp::Movdqu, 16, Operand{Reg::Xmm14},
            Operand{make_mem(Reg::Rbp, std::nullopt, 1, frame.xmm_save_disp)}));
        push_labeled(make_inst(MOp::Movdqu, 16, Operand{Reg::Xmm15},
                               Operand{make_mem(Reg::Rbp, std::nullopt, 1,
                                                frame.xmm_save_disp + 16)}));
      }
      // The prologue pushed the saved registers in increasing index
      // order just below `rbp`, before reserving the rest of the frame.
      // Read them back from those slots: popping from `rsp` here would
      // land inside the frame the body used, and `mov rsp, rbp` below
      // means the stack pointer needs no unwinding.
      for (u32 i = std::size(ALLOCATABLE); i-- > 0;) {
        if (frame.allocatable_mask & (1u << i)) {
          // The prologue pushes only the registers the mask names, so
          // register i sits at rbp minus one word per earlier push.
          const u32 earlier = static_cast<u32>(
              std::popcount(frame.allocatable_mask & ((1u << i) - 1u)));
          push_labeled(make_inst(
              MOp::Mov, 8, Operand{ALLOCATABLE[i]},
              Operand{make_mem(Reg::Rbp, std::nullopt, 1,
                               -static_cast<i32>((earlier + 1) * 8))}));
        }
      }
      push_labeled(
          make_inst(MOp::Mov, 8, Operand{Reg::Rsp}, Operand{Reg::Rbp}));
      push_labeled(make_inst(MOp::Pop, 8, Operand{Reg::Rbp}));
      push_labeled(make_inst(MOp::Ret, 8));
      continue;
    }
    pool =
        inst.op == MOp::Idiv || inst.op == MOp::Udiv ? divisor_pool : read_pool;
    const Shape shape = shape_of(inst.op);

    // Floating-point operations read their operands from the frame and
    // write back to it, so the XMM file needs no allocation: two scratch
    // registers carry every binary form. A float constant is named by a
    // symbol whose bytes the read-only section holds; a GPR borrows its
    // address.
    if (is_float_op(inst.op)) {
      const u8 w = inst.width;
      const MOp load_op = w == 4 ? MOp::Movss : MOp::Movsd;
      // Float scratch registers sit above the argument/return XMMs so
      // materialising an operand never clobbers a prepared argument.
      constexpr Reg X = Reg::Xmm14;
      constexpr Reg Y = Reg::Xmm15;
      const auto load_float = [&](const Operand& src, Reg into) {
        if (const VReg* vreg = std::get_if<VReg>(&src); vreg != nullptr) {
          push_labeled(make_inst(load_op, w, Operand{into},
                                 Operand{slot(disp_of(vreg->index))}));
        } else if (const SymbolRef* sym = std::get_if<SymbolRef>(&src);
                   sym != nullptr) {
          DCHECK(next_scratch < pool.size());
          const Reg addr = pool[next_scratch++];
          push_labeled(make_inst(MOp::Mov, 8, Operand{addr}, Operand{*sym}));
          push_labeled(make_inst(load_op, w, Operand{into},
                                 Operand{make_mem(addr, std::nullopt, 1, 0)}));
        } else if (const Mem* mem = std::get_if<Mem>(&src); mem != nullptr) {
          push_labeled(make_inst(load_op, w, Operand{into}, resolve(*mem)));
        } else if (const Reg* from = std::get_if<Reg>(&src); from != nullptr) {
          if (*from != into) {
            push_labeled(make_inst(load_op, w, Operand{into}, Operand{*from}));
          }
        }
      };
      const auto store_float = [&](const Operand& dst, Reg from) {
        if (const VReg* vreg = std::get_if<VReg>(&dst); vreg != nullptr) {
          const u8 dst_w = frame.vreg_size[vreg->index] == 4 ? 4 : 8;
          const MOp store_op = dst_w == 4 ? MOp::Movss : MOp::Movsd;
          push_labeled(make_inst(store_op, dst_w,
                                 Operand{slot(disp_of(vreg->index))},
                                 Operand{from}));
        } else if (const Mem* mem = std::get_if<Mem>(&dst); mem != nullptr) {
          push_labeled(make_inst(load_op, w, resolve(*mem), Operand{from}));
        } else if (const Reg* to = std::get_if<Reg>(&dst); to != nullptr) {
          if (*to != from) {
            push_labeled(make_inst(load_op, w, Operand{*to}, Operand{from}));
          }
        }
      };
      if (inst.op == MOp::Fcom) {
        load_float(inst.ops[0], X);
        load_float(inst.ops[1], Y);
        push_labeled(make_inst(MOp::Fcom, w, Operand{X}, Operand{Y}));
        continue;
      }
      if (inst.op == MOp::CvtI2F) {
        const i64 tagged =
            inst.count > 2 && std::holds_alternative<Imm>(inst.ops[2])
                ? std::get<Imm>(inst.ops[2]).value
                : static_cast<i64>(w);
        const bool uns = tagged < 0;
        const u8 src_bytes = static_cast<u8>(uns ? -tagged : tagged);
        // A constant source has no slot to read; bring it into a scratch
        // register the same way a value loaded from the frame would be.
        Reg from = Reg::Rax;
        if (const Imm* imm = std::get_if<Imm>(&inst.ops[1]); imm != nullptr) {
          DCHECK(next_scratch < pool.size());
          from = pool[next_scratch++];
          push_labeled(make_inst(MOp::Mov, 8, Operand{from}, Operand{*imm}));
        } else {
          from = load_value(std::get<VReg>(inst.ops[1]));
        }
        if (!(uns && src_bytes == 8)) {
          i64 encode_width = src_bytes;
          if (uns && src_bytes < 8) {
            // load_value zero-extended the narrow value; reading it as a
            // signed 64-bit word gives the right magnitude.
            encode_width = 8;
          }
          push_labeled(make_inst(MOp::CvtI2F, w, Operand{X}, Operand{from},
                                 Operand{Imm{encode_width}}));
        } else {
          // A u64 with its sign bit set is a value in [2^63, 2^64). The
          // signed conversion gives a negative float, so add 2^64 to it.
          const u32 small_u64 = body.label_count++;
          push_labeled(make_inst(MOp::Test, 8, Operand{from}, Operand{from}));
          push_labeled(make_jcc(Cond::Ns, Operand{Label{small_u64}}));
          push_labeled(
              make_inst(MOp::Xor, 8, Operand{Reg::R8}, Operand{Reg::R8}));
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm2},
                                 Operand{Reg::R8}, Operand{Imm{8}}));
          push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::R11},
                                 Operand{Imm{INT64_MIN}}));
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm3},
                                 Operand{Reg::R11}, Operand{Imm{8}}));
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm4},
                                 Operand{Reg::R8}, Operand{Imm{8}}));
          push_labeled(
              make_inst(MOp::Fsub, 8, Operand{Reg::Xmm4}, Operand{Reg::Xmm3}));
          push_labeled(
              make_inst(MOp::Fadd, 8, Operand{Reg::Xmm4}, Operand{Reg::Xmm4}));
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{X}, Operand{from},
                                 Operand{Imm{8}}));
          push_labeled(make_inst(MOp::Fadd, 8, Operand{X}, Operand{Reg::Xmm4}));
          const u32 done = body.label_count++;
          push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
          MInst at_small = make_inst(MOp::Nop, 8);
          at_small.label = small_u64;
          push_labeled(at_small);
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{X}, Operand{from},
                                 Operand{Imm{8}}));
          MInst at_done = make_inst(MOp::Nop, 8);
          at_done.label = done;
          push_labeled(at_done);
        }
        store_float(inst.ops[0], X);
        continue;
      }
      if (inst.op == MOp::CvtF2I) {
        load_float(inst.ops[1], X);
        const VReg dst = std::get<VReg>(inst.ops[0]);
        const u8 out_width = static_cast<u8>(
            frame.vreg_size[dst.index] > 8 ? 8 : frame.vreg_size[dst.index]);
        // `w` names the source float width (ss/sd opcode); the third
        // operand names the destination type as a signed byte count,
        // negative when the type is unsigned.
        const i64 tagged = std::get<Imm>(inst.ops[2]).value;
        const bool is_bool = tagged == -16;
        const bool uns = tagged < 0;
        const i64 type_bytes = is_bool ? 1 : (uns ? -tagged : tagged);
        // Do the range work in double precision even for an f32 source:
        // a widening conversion makes the same bound constants usable for
        // both opcode widths.
        u8 cw = w;
        if (w == 4) {
          push_labeled(make_inst(MOp::CvtF2F, 4, Operand{Y}, Operand{X}));
          push_labeled(make_inst(MOp::Movsd, 8, Operand{X}, Operand{Y}));
          cw = 8;
        }
        const u8 cvt_width = uns ? 8 : (out_width < 4 ? 4 : out_width);
        const i64 conv_min = cvt_width == 4 ? INT32_MIN : INT64_MIN;
        const i64 type_min = !uns ? (type_bytes == 1   ? -128
                                     : type_bytes == 2 ? -32768
                                                       : conv_min)
                                  : 0;
        const i64 type_max =
            is_bool ? 1
            : uns   ? (type_bytes == 8   ? -1
                       : type_bytes == 4 ? 4294967295LL
                       : type_bytes == 2 ? 65535
                                         : 255)
                    : (type_bytes == 1 ? 127
                       : type_bytes == 2
                           ? 32767
                           : (cvt_width == 4 ? INT32_MAX : INT64_MAX));

        const u32 done = body.label_count++;

        // NaN: cvtt returns conv_min, but comisd x,x sets PF for a NaN.
        push_labeled(make_inst(MOp::Fcom, cw, Operand{X}, Operand{X}));
        const u32 not_nan = body.label_count++;
        push_labeled(make_jcc(Cond::Np, Operand{Label{not_nan}}));
        push_labeled(make_inst(MOp::Xor, out_width, Operand{Reg::Rax},
                               Operand{Reg::Rax}));
        push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
        MInst at_not_nan = make_inst(MOp::Nop, 8);
        at_not_nan.label = not_nan;
        push_labeled(at_not_nan);

        if (!uns) {
          // Signed: the truncating convert's sentinel marks an overflow.
          push_labeled(make_inst(MOp::CvtF2I, cw, Operand{Reg::Rax}, Operand{X},
                                 Operand{Imm{static_cast<i64>(cvt_width)}}));
          const u32 not_sentinel = body.label_count++;
          push_labeled(make_inst(MOp::Mov, cvt_width, Operand{Reg::R9},
                                 Operand{Imm{conv_min}}));
          push_labeled(make_inst(MOp::Cmp, cvt_width, Operand{Reg::Rax},
                                 Operand{Reg::R9}));
          push_labeled(make_jcc(Cond::Ne, Operand{Label{not_sentinel}}));
          // Compare the source with +0.0 to tell the two apart.
          push_labeled(
              make_inst(MOp::Xor, 8, Operand{Reg::R8}, Operand{Reg::R8}));
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm2},
                                 Operand{Reg::R8}, Operand{Imm{8}}));
          push_labeled(
              make_inst(MOp::Fcom, cw, Operand{X}, Operand{Reg::Xmm2}));
          const u32 positive = body.label_count++;
          push_labeled(make_jcc(Cond::Ae, Operand{Label{positive}}));
          // negative overflow: answer the type minimum.
          push_labeled(make_inst(MOp::Mov, out_width, Operand{Reg::Rax},
                                 Operand{Imm{type_min}}));
          push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
          MInst at_positive = make_inst(MOp::Nop, 8);
          at_positive.label = positive;
          push_labeled(at_positive);
          // positive overflow: answer the type maximum.
          push_labeled(make_inst(MOp::Mov, cvt_width, Operand{Reg::R11},
                                 Operand{Imm{type_max}}));
          push_labeled(make_inst(MOp::Mov, out_width, Operand{Reg::Rax},
                                 Operand{Reg::R11}));
          push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
          MInst at_not_sentinel = make_inst(MOp::Nop, 8);
          at_not_sentinel.label = not_sentinel;
          push_labeled(at_not_sentinel);
          if (type_bytes < cvt_width) {
            const u32 in_range = body.label_count++;
            push_labeled(make_inst(MOp::Cmp, cvt_width, Operand{Reg::Rax},
                                   Operand{Imm{type_max}}));
            push_labeled(make_jcc(Cond::Le, Operand{Label{in_range}}));
            push_labeled(make_inst(MOp::Mov, out_width, Operand{Reg::Rax},
                                   Operand{Imm{type_max}}));
            push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
            MInst at_in = make_inst(MOp::Nop, 8);
            at_in.label = in_range;
            push_labeled(at_in);
            const u32 above_min = body.label_count++;
            push_labeled(make_inst(MOp::Cmp, cvt_width, Operand{Reg::Rax},
                                   Operand{Imm{type_min}}));
            push_labeled(make_jcc(Cond::Ge, Operand{Label{above_min}}));
            push_labeled(make_inst(MOp::Mov, out_width, Operand{Reg::Rax},
                                   Operand{Imm{type_min}}));
            MInst at_min = make_inst(MOp::Nop, 8);
            at_min.label = above_min;
            push_labeled(at_min);
          }
        } else {
          // Unsigned: values below zero saturate to zero, and values at
          // or above the type's limit saturate to its maximum. In between
          // a 64-bit signed convert holds the whole range of every
          // unsigned type but u64.
          push_labeled(
              make_inst(MOp::Xor, 8, Operand{Reg::R8}, Operand{Reg::R8}));
          push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm2},
                                 Operand{Reg::R8}, Operand{Imm{8}}));
          push_labeled(
              make_inst(MOp::Fcom, cw, Operand{X}, Operand{Reg::Xmm2}));
          const u32 nonnegative = body.label_count++;
          push_labeled(make_jcc(Cond::Ae, Operand{Label{nonnegative}}));
          push_labeled(make_inst(MOp::Xor, out_width, Operand{Reg::Rax},
                                 Operand{Reg::Rax}));
          push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
          MInst at_nonnegative = make_inst(MOp::Nop, 8);
          at_nonnegative.label = nonnegative;
          push_labeled(at_nonnegative);

          // The exclusive upper bound 2^limit in Xmm3. A bool's limit is
          // 2, so 1 is its only nonzero answer.
          const i64 limit = is_bool ? 1 : 8 * type_bytes;
          if (type_bytes < 8) {
            push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::R11},
                                   Operand{Imm{static_cast<i64>(1) << limit}}));
            push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm3},
                                   Operand{Reg::R11}, Operand{Imm{8}}));
          } else {
            // 2^64 has no signed 64-bit spelling: build -2^63, negate it
            // by subtracting from zero, then double it.
            push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::R11},
                                   Operand{Imm{INT64_MIN}}));
            push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm3},
                                   Operand{Reg::R11}, Operand{Imm{8}}));
            push_labeled(make_inst(MOp::CvtI2F, 8, Operand{Reg::Xmm4},
                                   Operand{Reg::R8}, Operand{Imm{8}}));
            push_labeled(make_inst(MOp::Fsub, 8, Operand{Reg::Xmm4},
                                   Operand{Reg::Xmm3}));
            push_labeled(make_inst(MOp::Movsd, 8, Operand{Reg::Xmm3},
                                   Operand{Reg::Xmm4}));
            push_labeled(make_inst(MOp::Fadd, 8, Operand{Reg::Xmm3},
                                   Operand{Reg::Xmm3}));
          }
          push_labeled(
              make_inst(MOp::Fcom, cw, Operand{X}, Operand{Reg::Xmm3}));
          const u32 below_upper = body.label_count++;
          push_labeled(make_jcc(Cond::B, Operand{Label{below_upper}}));
          push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::Rax},
                                 Operand{Imm{type_max}}));
          push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
          MInst at_below = make_inst(MOp::Nop, 8);
          at_below.label = below_upper;
          push_labeled(at_below);

          if (type_bytes == 8) {
            // Xmm4 still holds 2^63. Convert the high half with a bias:
            // cvtt(X - 2^63) plus 2^63 as an unsigned bit pattern.
            push_labeled(
                make_inst(MOp::Fcom, cw, Operand{X}, Operand{Reg::Xmm4}));
            const u32 small_u64 = body.label_count++;
            push_labeled(make_jcc(Cond::B, Operand{Label{small_u64}}));
            push_labeled(
                make_inst(MOp::Fsub, 8, Operand{X}, Operand{Reg::Xmm4}));
            push_labeled(make_inst(MOp::CvtF2I, 8, Operand{Reg::Rax},
                                   Operand{X}, Operand{Imm{8}}));
            push_labeled(
                make_inst(MOp::Add, 8, Operand{Reg::Rax}, Operand{Reg::R11}));
            push_labeled(make_inst(MOp::Jmp, 8, Operand{Label{done}}));
            MInst at_small = make_inst(MOp::Nop, 8);
            at_small.label = small_u64;
            push_labeled(at_small);
          }
          push_labeled(make_inst(MOp::CvtF2I, 8, Operand{Reg::Rax}, Operand{X},
                                 Operand{Imm{8}}));
        }

        MInst at_done = make_inst(MOp::Nop, 8);
        at_done.label = done;
        push_labeled(at_done);
        push_labeled(make_inst(MOp::Mov, out_width,
                               Operand{slot(disp_of(dst.index))},
                               Operand{Reg::Rax}));
        continue;
      }
      if (inst.op == MOp::Fneg) {
        load_float(inst.ops[1], X);
        load_float(inst.ops[2], Y);
        push_labeled(make_inst(MOp::Fneg, w, Operand{X}, Operand{Y}));
        store_float(inst.ops[0], X);
        continue;
      }
      if (inst.op == MOp::CvtF2F) {
        load_float(inst.ops[1], X);
        push_labeled(make_inst(MOp::CvtF2F, w, Operand{Y}, Operand{X}));
        store_float(inst.ops[0], Y);
        continue;
      }
      // Operand order from the selector is dst, lhs, rhs.
      if (inst.op == MOp::Movss || inst.op == MOp::Movsd) {
        load_float(inst.ops[1], Y);
        store_float(inst.ops[0], Y);
      } else {
        load_float(inst.ops[1], X);
        load_float(inst.ops[2], Y);
        push_labeled(make_inst(inst.op, w, Operand{X}, Operand{Y}));
        store_float(inst.ops[0], X);
      }
      continue;
    }

    // A move whose width no register holds runs as a byte copy between
    // the two addresses. Every other shape a slot wider than a register
    // could take is an aggregate read the selector spelled some other
    // way.
    const bool wide = inst.op == MOp::Mov && shape.write0 &&
                      std::holds_alternative<VReg>(inst.ops[0]) &&
                      !register_sized(size_of(std::get<VReg>(inst.ops[0])));
    if (wide && size_of(std::get<VReg>(inst.ops[0])) == 0) {
      // Nothing to copy, but a block label may ride on this instruction;
      // keep it so branches still land on the right byte.
      push_labeled(make_inst(MOp::Nop, 8));
      continue;
    }
    if (wide) {
      DCHECK_MSG(inst.op == MOp::Mov,
                 "only a move crosses a slot wider than a register");
      const VReg dst = std::get<VReg>(inst.ops[0]);
      push_labeled(make_inst(MOp::Lea, 8, Operand{Reg::Rdi},
                             Operand{slot(frame.vreg_disp[dst.index])}));
      if (const VReg* src = std::get_if<VReg>(&inst.ops[1]); src != nullptr) {
        // Slot to slot: both sides are addresses.
        const Reg from = load_address(*src);
        if (from != Reg::Rsi) {
          push_labeled(
              make_inst(MOp::Mov, 8, Operand{Reg::Rsi}, Operand{from}));
        }
      } else if (const Mem* src = std::get_if<Mem>(&inst.ops[1]);
                 src != nullptr && src->base.has_value()) {
        if (const VReg* vreg = std::get_if<VReg>(&*src->base);
            vreg != nullptr) {
          // Through a pointer the selector held: its value is the source.
          const Reg from = load_value(*vreg);
          if (from != Reg::Rsi) {
            push_labeled(
                make_inst(MOp::Mov, 8, Operand{Reg::Rsi}, Operand{from}));
          }
        } else {
          // A physical base such as an incoming stack argument: the copy
          // reads the bytes at that address, so the address itself goes
          // into rsi, not the word stored there.
          const Operand resolved = resolve(inst.ops[1]);
          push_labeled(make_inst(MOp::Lea, 8, Operand{Reg::Rsi}, resolved));
        }
      } else if (std::holds_alternative<SlotRef>(inst.ops[1])) {
        // The slot the selector named: its frame reference is the
        // source the copy reads.
        const Operand resolved = resolve(inst.ops[1]);
        const auto& base = std::get<Mem>(resolved).base;
        DCHECK(base.has_value());
        (void)reg_of(*base);
        push_labeled(make_inst(MOp::Lea, 8, Operand{Reg::Rsi}, resolved));
      } else {
        DCHECK_MSG(false, "a wide move reads an address");
      }
      push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::Rcx},
                             Operand{Imm{size_of(dst)}}));
      push_labeled(make_inst(MOp::RepMovsb, 8));
      continue;
    }

    // A move of a value no register holds, into the memory a pointer
    // names: the pointer is the destination, the slot the source, and
    // the bytes cross whole.
    if (inst.op == MOp::Mov && std::holds_alternative<Mem>(inst.ops[0]) &&
        std::holds_alternative<VReg>(inst.ops[1]) &&
        !register_sized(size_of(std::get<VReg>(inst.ops[1])))) {
      const Mem& destination = std::get<Mem>(inst.ops[0]);
      const Reg to = load_value(
          std::get<VReg>(destination.base.value_or(RegRef{Reg::Rdi})));
      push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::Rdi}, Operand{to}));
      const Reg from = load_address(std::get<VReg>(inst.ops[1]));
      if (from != Reg::Rsi) {
        push_labeled(make_inst(MOp::Mov, 8, Operand{Reg::Rsi}, Operand{from}));
      }
      push_labeled(
          make_inst(MOp::Mov, 8, Operand{Reg::Rcx},
                    Operand{Imm{size_of(std::get<VReg>(inst.ops[1]))}}));
      push_labeled(make_inst(MOp::RepMovsb, 8));
      continue;
    }

    // A move into a register the selector named takes its source there
    // directly: the argument registers a call reads are filled this way.
    if (inst.op == MOp::Mov && std::holds_alternative<Reg>(inst.ops[0])) {
      const Reg dst = std::get<Reg>(inst.ops[0]);
      push_labeled(
          make_inst(MOp::Mov, inst.width, Operand{dst}, resolve(inst.ops[1])));
      continue;
    }

    MInst encoded = inst;
    // Reads resolve first, destination first, so a two-operand opcode
    // finds its own value in the register it will write. A write into a
    // memory operand resolves its base the same way.
    // A write into memory resolves the reference it writes through,
    // which a slot reference spells as plainly as a pointer does.
    if (shape.read0 ||
        (shape.write0 && (std::holds_alternative<Mem>(inst.ops[0]) ||
                          std::holds_alternative<SlotRef>(inst.ops[0])))) {
      encoded.ops[0] = resolve(inst.ops[0]);
    }
    if (shape.read1) {
      encoded.ops[1] = resolve(inst.ops[1]);
    }

    // A divide reads its divisor from a register, so a constant takes
    // the one the dividend and its sign are not in.
    if ((encoded.op == MOp::Idiv || encoded.op == MOp::Udiv) &&
        std::holds_alternative<Imm>(encoded.ops[0])) {
      DCHECK(next_scratch < pool.size());
      const Reg into = pool[next_scratch++];
      push_labeled(make_inst(MOp::Mov, 8, Operand{into}, encoded.ops[0]));
      encoded.ops[0] = Operand{into};
    }
    // A store of a symbol address needs the address in a register first:
    // x86 has no memory-to-immediate form that carries a relocation.
    if (encoded.op == MOp::Mov && std::holds_alternative<Mem>(encoded.ops[0]) &&
        std::holds_alternative<SymbolRef>(encoded.ops[1])) {
      DCHECK(next_scratch < pool.size());
      const Reg into = pool[next_scratch++];
      push_labeled(make_inst(MOp::Mov, 8, Operand{into}, encoded.ops[1]));
      encoded.ops[1] = Operand{into};
    }
    // A widening move reads its source from a register or memory; a
    // constant needs a scratch the instruction may clobber.
    if ((encoded.op == MOp::Movsx || encoded.op == MOp::Movzx) &&
        std::holds_alternative<Imm>(encoded.ops[1])) {
      DCHECK(next_scratch < pool.size());
      const Reg into = pool[next_scratch++];
      push_labeled(
          make_inst(MOp::Mov, inst.width, Operand{into}, encoded.ops[1]));
      encoded.ops[1] = Operand{into};
    }
    // An x86 scale field holds only 1, 2, 4 or 8. A wider element needs
    // its index shifted first, then the scaled address uses one byte per
    // step.
    if (encoded.op == MOp::Lea) {
      if (Mem* mem = std::get_if<Mem>(&encoded.ops[1]);
          mem != nullptr && mem->index.has_value() && mem->scale > 8) {
        DCHECK(next_scratch < pool.size());
        const Reg into = pool[next_scratch++];
        const Reg idx = std::get<Reg>(*mem->index);
        push_labeled(make_inst(MOp::Mov, 8, Operand{into}, Operand{idx}));
        if (std::has_single_bit(mem->scale)) {
          const i64 shift = static_cast<i64>(std::countr_zero(mem->scale));
          push_labeled(
              make_inst(MOp::Shl, 8, Operand{into}, Operand{Imm{shift}}));
        } else {
          DCHECK(next_scratch < pool.size());
          const Reg factor = pool[next_scratch++];
          push_labeled(make_inst(MOp::Mov, 8, Operand{factor},
                                 Operand{Imm{static_cast<i64>(mem->scale)}}));
          push_labeled(make_inst(MOp::Imul, 8, Operand{into}, Operand{factor}));
        }
        mem->index = into;
        mem->scale = 1;
      }
    }
    // The compare and ALU forms read their first operand from a register;
    // a constant there needs a scratch the instruction may clobber.
    if ((encoded.op == MOp::Cmp || encoded.op == MOp::Add ||
         encoded.op == MOp::Sub || encoded.op == MOp::And ||
         encoded.op == MOp::Or || encoded.op == MOp::Xor ||
         encoded.op == MOp::Imul || encoded.op == MOp::Shl ||
         encoded.op == MOp::Shr || encoded.op == MOp::Sar ||
         encoded.op == MOp::Not || encoded.op == MOp::Neg) &&
        std::holds_alternative<Imm>(encoded.ops[0])) {
      DCHECK(next_scratch < pool.size());
      const Reg into = pool[next_scratch++];
      push_labeled(
          make_inst(MOp::Mov, inst.width, Operand{into}, encoded.ops[0]));
      encoded.ops[0] = Operand{into};
    }
    std::optional<Reg> result;
    bool result_assigned = false;
    if (shape.write0 && std::holds_alternative<VReg>(inst.ops[0])) {
      const VReg dst = std::get<VReg>(inst.ops[0]);
      if (dst.index < body.vreg_reg.size() &&
          body.vreg_reg[dst.index].has_value()) {
        result = *body.vreg_reg[dst.index];
        result_assigned = true;
        encoded.ops[0] = Operand{*result};
      } else if (const Reg* named = std::get_if<Reg>(&encoded.ops[0]);
                 named != nullptr) {
        // A register the selector chose, or the scratch a read brought
        // the destination into: the opcode writes it as it stands.
        result = *named;
      } else {
        DCHECK(next_scratch < pool.size());
        result = pool[next_scratch++];
        encoded.ops[0] = Operand{*result};
      }
    }
    // A store's immediate carries 32 bits, so a wider constant reaches
    // the slot through a register this instruction is free to spend.
    if (encoded.op == MOp::Mov && std::holds_alternative<Mem>(encoded.ops[0]) &&
        std::holds_alternative<Imm>(encoded.ops[1])) {
      const Imm& value = std::get<Imm>(encoded.ops[1]);
      if (value.value > 0x7fffffffLL || value.value < -0x80000000LL) {
        DCHECK(next_scratch < pool.size());
        const Reg into = pool[next_scratch++];
        push_labeled(make_inst(MOp::Mov, 8, Operand{into}, encoded.ops[1]));
        encoded.ops[1] = Operand{into};
      }
    }
    push_labeled(encoded);

    // The result reaches the slot it came from, in the width the slot
    // holds.
    if (result.has_value() && std::holds_alternative<VReg>(inst.ops[0]) &&
        !result_assigned) {
      const VReg dst = std::get<VReg>(inst.ops[0]);
      DCHECK(dst.index < frame.vreg_disp.size());
      push_labeled(make_inst(MOp::Mov, static_cast<u8>(size_of(dst)),
                             Operand{slot(frame.vreg_disp[dst.index])},
                             Operand{*result}));
    }
  }

  std::vector<i32> addressed;
  for (const MInst& inst : out) {
    if (inst.op == MOp::Lea && inst.count == 2) {
      if (const Mem* mem = std::get_if<Mem>(&inst.ops[1]);
          mem != nullptr && !mem->index.has_value() && mem->base.has_value() &&
          std::holds_alternative<Reg>(*mem->base) &&
          std::get<Reg>(*mem->base) == Reg::Rbp) {
        addressed.push_back(mem->disp);
      }
    }
  }

  lower_parallel_copies(out);
  fold_addressed_memory(out);
  const BodyLiveness liveness(out);
  fold_copy_store(out, liveness);
  fold_copy_chain(out, liveness);
  fold_store_load(out, addressed);
  fold_store_copy(out);
  fold_bool_branch(out);

  // The identity moves and nops drop in place: a separate vector would
  // copy every surviving instruction through memcpy, which a 136-byte
  // MInst pays per push. The write cursor never passes the read one,
  // so the Jmp peephole's read of `at + 1` sees the pre-pass body.
  u32 linked_len = 0;
  for (u32 at = 0; at < out.size(); ++at) {
    MInst& inst = out[at];
    const bool identity =
        inst.op == MOp::Mov && inst.count == 2 &&
        std::holds_alternative<Reg>(inst.ops[0]) &&
        std::holds_alternative<Reg>(inst.ops[1]) &&
        std::get<Reg>(inst.ops[0]) == std::get<Reg>(inst.ops[1]);
    if ((identity || inst.op == MOp::Nop) && inst.label == MInst::NO_LABEL) {
      continue;
    }
    if (inst.op == MOp::Jmp && inst.count == 1 &&
        std::holds_alternative<Label>(inst.ops[0])) {
      // The folds leave nops where consumed instructions stood; the
      // jump's target is the next instruction that will be linked,
      // nops and all.
      usize next = at + 1;
      while (next < out.size() && out[next].op == MOp::Nop &&
             out[next].label == MInst::NO_LABEL) {
        ++next;
      }
      if (next < out.size() &&
          out[next].label == std::get<Label>(inst.ops[0]).id) {
        if (inst.label != MInst::NO_LABEL) {
          if (out[next].label != MInst::NO_LABEL) {
            out[linked_len++] = inst;
            continue;
          }
          out[next].label = inst.label;
        }
        continue;
      }
    }
    out[linked_len++] = inst;
  }
  out.resize(linked_len);
  body.insts = std::move(out);
}

}  // namespace codegen::direct::x86_64
