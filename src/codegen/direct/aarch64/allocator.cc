// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/allocator.h"

#include <cstdint>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/materialize.h"
#include "codegen/direct/aarch64/minst.h"

namespace codegen::direct::aarch64 {
namespace {

// The registers allocation borrows to resolve one instruction's
// operands. Values at instruction boundaries live in frame slots, so
// these are free again by the next instruction; the selector keeps its
// own cross-instruction temporaries out of both pools (the riscv64
// backend's pairing, with the AAPCS64 caller-saved ranges).
constexpr Reg INTEGER_SCRATCH[] = {Reg::X9,  Reg::X10, Reg::X11, Reg::X12,
                                   Reg::X13, Reg::X14, Reg::X15};
constexpr Reg FLOAT_SCRATCH[] = {Reg::V16, Reg::V17, Reg::V18, Reg::V19,
                                 Reg::V20, Reg::V21, Reg::V22, Reg::V23};

bool writes_result(const MOp op) {
  return op_traits(op).writes_result;
}

bool is_float_op(const MOp op) {
  return op_traits(op).is_float;
}

bool needs_register_operands(const MOp op) {
  return op_traits(op).needs_register_operands;
}

// Whether this instruction encodes the immediate itself, by the forms
// the encoder carries. Shift amounts and the move-wide family are the
// selector's guarantee and always ride; Svc's syscall number, Adrp's
// page delta and FmovImm's imm8 ride the same way.
bool imm_encodable(const MOp op, const i64 value) {
  switch (op) {
    case MOp::Movz:
    case MOp::Movn:
    case MOp::Movk:
    case MOp::MovImm:
    case MOp::Adrp:
    case MOp::Svc:
    case MOp::FmovImm: return true;
    case MOp::Addi:
    case MOp::Subi:
    case MOp::Cmp: return fits_add_imm(value);
    case MOp::Andi:
    case MOp::Ori:
    case MOp::Eori:
    case MOp::Tst: {
      u32 encoding = 0;
      return encode_logical_imm(static_cast<u64>(value), encoding);
    }
    case MOp::LslImm:
    case MOp::LsrImm:
    case MOp::AsrImm: return true;
    default: return false;
  }
}

// The immediate-encoding ALU forms carry their immediate in the
// last operand; an immediate in an earlier (value) operand must
// materialize into a register instead of riding in that slot.
bool immediate_is_last(const MOp op) {
  switch (op) {
    case MOp::Addi:
    case MOp::Subi:
    case MOp::Andi:
    case MOp::Ori:
    case MOp::Eori:
    case MOp::LslImm:
    case MOp::LsrImm:
    case MOp::AsrImm: return true;
    default: return false;
  }
}

// The bytes one load/store form moves, for the displacement
// encodability check below. Mirrors the encoder's form table.
u32 access_size(const MOp op, const u8 width) {
  switch (op) {
    case MOp::Ldrb:
    case MOp::Ldrsb:
    case MOp::Strb: return 1;
    case MOp::Ldrh:
    case MOp::Ldrsh:
    case MOp::Strh: return 2;
    case MOp::Ldrsw: return 4;
    default: return width;
  }
}

bool mem_encodable(const i64 disp, const u32 access) {
  if (disp >= -256 && disp <= 255) {
    return true;
  }
  return disp >= 0 && disp % static_cast<i64>(access) == 0 &&
         disp / static_cast<i64>(access) < 4096;
}

std::pair<MOp, u8> load_form(const Frame& frame, const VReg vreg) {
  switch (frame.vreg_size[vreg.index]) {
    case 1:
      return frame.vreg_signed[vreg.index] ? std::pair{MOp::Ldrsb, u8{8}}
                                           : std::pair{MOp::Ldrb, u8{1}};
    case 2:
      return frame.vreg_signed[vreg.index] ? std::pair{MOp::Ldrsh, u8{8}}
                                           : std::pair{MOp::Ldrh, u8{2}};
    case 4:
      return frame.vreg_signed[vreg.index] ? std::pair{MOp::Ldrsw, u8{8}}
                                           : std::pair{MOp::Ldr, u8{4}};
    default: return {MOp::Ldr, 8};
  }
}

std::pair<MOp, u8> store_form(const Frame& frame, const VReg vreg) {
  switch (frame.vreg_size[vreg.index]) {
    case 1: return {MOp::Strb, 1};
    case 2: return {MOp::Strh, 2};
    case 4: return {MOp::Str, 4};
    default: return {MOp::Str, 8};
  }
}

}  // namespace

void allocate(Body& body, const Frame& frame) {
  std::vector<MInst> out;
  out.reserve(body.insts.size() + 8);
  u32 current_src = MInst::NO_SRC;
  const auto push = [&](MInst inst) {
    if (inst.src == MInst::NO_SRC) {
      inst.src = current_src;
    }
    out.push_back(inst);
  };
  // A label names the start of an MInst. When an instruction expands to
  // several words, attach it to the first one so a jump cannot skip the
  // materialization prefix.
  u32 pending_label = MInst::NO_LABEL;
  const auto emit = [&](MInst inst) {
    if (pending_label != MInst::NO_LABEL) {
      inst.label = pending_label;
      pending_label = MInst::NO_LABEL;
    }
    push(inst);
  };
  // Places a constant, putting the pending label on its first word.
  const auto emit_materialized = [&](const Reg dst, const i64 value) {
    std::vector<MInst> seq;
    emit_materialize(seq, dst, value);
    emit(seq.front());
    for (u32 i = 1; i < seq.size(); ++i) {
      push(seq[i]);
    }
  };
  // A displacement the encoder cannot spell from sp needs its address
  // materialized into a scratch before the access. IP0 is the
  // platform's own intra-frame scratch, live for exactly one access.
  constexpr Reg ADDR = IP0;
  // sp + disp spelled as one or two immediate adds: register 31 is the
  // stack pointer only in the immediate encodings, so a register-form
  // add off sp would read the zero register instead. The first word
  // carries any pending label when `labeled`.
  const auto emit_sp_add = [&](const Reg dst, const i64 disp,
                               const bool labeled) {
    auto put = [&](MInst inst) {
      if (labeled) {
        emit(inst);
      } else {
        push(inst);
      }
    };
    const bool subtract = disp < 0;
    const u64 mag =
        subtract ? static_cast<u64>(-(disp + 1)) + 1 : static_cast<u64>(disp);
    const u64 hi = mag & ~0xfffull;
    const u64 lo = mag & 0xfffu;
    Reg at = SP;
    if (hi != 0) {
      put(make_inst(subtract ? MOp::Subi : MOp::Addi, 8, Operand{dst},
                    Operand{at}, Operand{Imm{static_cast<i64>(hi)}}));
      at = dst;
    }
    if (lo != 0 || hi == 0) {
      put(make_inst(subtract ? MOp::Subi : MOp::Addi, 8, Operand{dst},
                    Operand{at}, Operand{Imm{static_cast<i64>(lo)}}));
    }
  };
  const auto emit_sp_adjust = [&](const i64 delta) {
    emit_sp_add(SP, delta, false);
  };

  // The form the encoder spells from sp for this access size, or a
  // materialized address when neither form reaches.
  const auto address = [&](const i64 disp, const u32 access) -> Mem {
    if (mem_encodable(disp, access)) {
      return make_mem(RegRef{SP}, static_cast<i32>(disp));
    }
    emit_sp_add(ADDR, disp, true);
    return make_mem(RegRef{ADDR}, 0);
  };
  const auto slot = [&](const VReg vreg, const u32 access) {
    return address(frame.vreg_disp[vreg.index], access);
  };
  // A frame the size immediate cannot spell materializes it into a
  // caller-saved scratch first.
  const bool big_frame = !fits_add_imm(frame.size);
  if (big_frame) {
    emit_sp_adjust(-static_cast<i64>(frame.size));
  } else {
    push(make_inst(MOp::Subi, 8, Operand{SP}, Operand{SP},
                   Operand{Imm{frame.size}}));
  }
  for (u32 i = 0; i < std::size(SAVED_REGS); ++i) {
    if (!frame.save_reg[i]) {
      continue;
    }
    push(make_inst(MOp::Str, 8, Operand{SAVED_REGS[i]},
                   Operand{address(save_disp(frame.size, i), 8)}));
  }
  const i64 fp_disp = save_disp(frame.size, 1);
  emit_sp_add(FP, fp_disp, false);

  for (MInst inst : body.insts) {
    current_src = inst.src;
    pending_label = inst.label;
    inst.label = MInst::NO_LABEL;
    // A register copy between floating-point operands rides the
    // FP register move: the integer form would read the file by
    // number instead of by value. A float vreg or an FPR operand
    // marks the copy; its width follows the float operand.
    if (inst.op == MOp::MovReg && inst.count == 2) {
      bool float_copy = false;
      for (u32 at = 0; at < inst.count; ++at) {
        if (const Reg* reg = std::get_if<Reg>(&inst.ops[at]);
            reg != nullptr && is_fpr(*reg)) {
          float_copy = true;
        }
        if (const VReg* vreg = std::get_if<VReg>(&inst.ops[at]);
            vreg != nullptr && vreg->index < frame.vreg_float.size() &&
            frame.vreg_float[vreg->index]) {
          float_copy = true;
          inst.width = frame.vreg_size[vreg->index] == 4 ? u8{4} : u8{8};
        }
      }
      if (float_copy) {
        inst.op = MOp::FmovReg;
      }
    }
    const bool floats = is_float_op(inst.op);
    const Reg* pool = floats ? FLOAT_SCRATCH : INTEGER_SCRATCH;
    const u32 pool_size = floats ? 8 : 7;
    u32 next = 0;
    const bool write = writes_result(inst.op);
    std::optional<VReg> dest_vreg;

    if (inst.op == MOp::MovImm && inst.count == 2) {
      const Imm* value = std::get_if<Imm>(&inst.ops[1]);
      const VReg* dst_vreg = std::get_if<VReg>(&inst.ops[0]);
      const Reg* dst_reg = std::get_if<Reg>(&inst.ops[0]);
      std::vector<MInst> seq;
      if (dst_vreg != nullptr) {
        const Reg target = pool[next++ % pool_size];
        emit_materialize(seq, target, value->value);
        for (MInst& inst : seq) {
          emit(inst);
        }
        const std::pair<MOp, u8> store = store_form(frame, *dst_vreg);
        emit(make_inst(
            store.first, store.second, Operand{target},
            Operand{slot(*dst_vreg, access_size(store.first, store.second))}));
      } else {
        emit_materialize(seq, dst_reg != nullptr ? *dst_reg : ZERO,
                         value->value);
        for (MInst& inst : seq) {
          emit(inst);
        }
      }
      continue;
    }

    // The address of a frame slot is materialized from sp, not loaded.
    if (inst.op == MOp::Addr && inst.count == 2) {
      const SlotRef* ref = std::get_if<SlotRef>(&inst.ops[1]);
      if (ref == nullptr) {
        continue;
      }
      const i64 disp = frame.vreg_disp[ref->vreg] + ref->offset;
      const Reg into = std::holds_alternative<VReg>(inst.ops[0])
                           ? pool[0]
                           : std::get<Reg>(inst.ops[0]);
      const u32 label = pending_label;
      pending_label = MInst::NO_LABEL;
      if (fits_add_imm(disp)) {
        MInst addr = make_inst(MOp::Addi, 8, Operand{into}, Operand{SP},
                               Operand{Imm{disp}});
        addr.label = label;
        push(addr);
      } else {
        // The chunked form carries the pending label on its first word
        // through emit().
        pending_label = label;
        emit_sp_add(into, disp, true);
      }
      if (std::holds_alternative<VReg>(inst.ops[0])) {
        const VReg& dst = std::get<VReg>(inst.ops[0]);
        push(make_inst(MOp::Str, 8, Operand{into}, Operand{slot(dst, 8)}));
      }
      continue;
    }

    // An immediate the instruction cannot spell materializes into a
    // scratch register before the encoder sees it; a store's value at
    // operand 0 always rides a register.
    u32 immediates_seen = 0;
    const bool all_register = needs_register_operands(inst.op);
    for (u32 at = 0; at < inst.count; ++at) {
      Operand& operand = inst.ops[at];
      if (const Imm* value = std::get_if<Imm>(&operand); value != nullptr) {
        // The move-wide pair counts as one self-contained immediate
        // form: its imm16 and shift are each encodable by definition.
        const bool move_wide = inst.op == MOp::Movz || inst.op == MOp::Movn ||
                               inst.op == MOp::Movk;
        const bool mandatory = at == 0 && inst.op != MOp::Svc;
        const bool misplaced =
            immediate_is_last(inst.op) && at + 1 < inst.count;
        if (!move_wide &&
            (mandatory || misplaced || immediates_seen > 0 || all_register ||
             !imm_encodable(inst.op, value->value))) {
          const Reg into = pool[next++ % pool_size];
          emit_materialized(into, value->value);
          operand = Operand{into};
          // The immediate forms encode an immediate operand only; a
          // materialized one rides the register form instead.
          switch (inst.op) {
            case MOp::Addi: inst.op = MOp::Add; break;
            case MOp::Subi: inst.op = MOp::Sub; break;
            case MOp::Andi: inst.op = MOp::And; break;
            case MOp::Ori: inst.op = MOp::Or; break;
            case MOp::Eori: inst.op = MOp::Eor; break;
            default: break;
          }
        } else {
          ++immediates_seen;
        }
        continue;
      }
      if (const SlotRef* slot_ref = std::get_if<SlotRef>(&operand);
          slot_ref != nullptr) {
        operand = address(frame.vreg_disp[slot_ref->vreg] + slot_ref->offset,
                          access_size(inst.op, inst.width));
        continue;
      }
      if (const VReg* vreg = std::get_if<VReg>(&operand); vreg != nullptr) {
        if (at == 0 && write) {
          dest_vreg = *vreg;
        }
        const Reg reg = pool[next++ % pool_size];
        std::pair<MOp, u8> load = load_form(frame, *vreg);
        if (floats) {
          load = frame.vreg_size[vreg->index] == 4
                     ? std::pair{MOp::LdrF, u8{4}}
                     : std::pair{MOp::LdrF, u8{8}};
        }
        emit(make_inst(
            load.first, load.second, Operand{reg},
            Operand{slot(*vreg, access_size(load.first, load.second))}));
        operand = Operand{reg};
      } else if (Mem* mem = std::get_if<Mem>(&operand); mem != nullptr) {
        if (mem->base.has_value()) {
          if (const VReg* vreg = std::get_if<VReg>(&*mem->base);
              vreg != nullptr) {
            // A memory base is an integer address even in a float op; a
            // float scratch register cannot hold it.
            constexpr u32 INTEGER_COUNT = std::size(INTEGER_SCRATCH);
            const Reg reg = INTEGER_SCRATCH[next++ % INTEGER_COUNT];
            emit(make_inst(MOp::Ldr, 8, Operand{reg}, Operand{slot(*vreg, 8)}));
            mem->base = RegRef{reg};
          }
        }
        // A displacement the access size cannot spell (a projection
        // past the unscaled window) folds into the base first.
        if (mem->base.has_value() && std::holds_alternative<Reg>(*mem->base) &&
            !mem_encodable(mem->disp, access_size(inst.op, inst.width))) {
          const Reg base_reg = std::get<Reg>(*mem->base);
          if (base_reg == SP) {
            emit_sp_add(ADDR, mem->disp, true);
          } else {
            emit_materialized(ADDR, mem->disp);
            emit(make_inst(MOp::Add, 8, Operand{ADDR}, Operand{base_reg},
                           Operand{ADDR}));
          }
          mem->base = RegRef{ADDR};
          mem->disp = 0;
        }
      }
    }

    emit(inst);

    if (write && dest_vreg.has_value()) {
      std::pair<MOp, u8> store = store_form(frame, *dest_vreg);
      if (floats) {
        store = frame.vreg_size[dest_vreg->index] == 4
                    ? std::pair{MOp::StrF, u8{4}}
                    : std::pair{MOp::StrF, u8{8}};
      }
      // Slots are at least a word wide. Clear the whole slot before a
      // narrow store so stale high bytes do not leak into a later wide
      // materialization (e.g. a byte-sized condition read by a branch).
      if (!floats && frame.vreg_size[dest_vreg->index] < 8) {
        emit(make_inst(MOp::Str, 8, Operand{ZERO},
                       Operand{slot(*dest_vreg, 8)}));
      }
      emit(make_inst(
          store.first, store.second, Operand{inst.ops[0]},
          Operand{slot(*dest_vreg, access_size(store.first, store.second))}));
    }
  }

  if (body.uses_sret) {
    u32 sret_slot = 0;
    for (u32 i = 0; i < std::size(SAVED_REGS); ++i) {
      if (SAVED_REGS[i] == SRET_HOLD) {
        sret_slot = i;
      }
    }
    push(make_inst(MOp::Ldr, 8, Operand{SRET_HOLD},
                   Operand{address(save_disp(frame.size, sret_slot), 8)}));
  }
  for (u32 i = 0; i < std::size(SAVED_REGS); ++i) {
    if (!frame.save_reg[i]) {
      continue;
    }
    push(make_inst(MOp::Ldr, 8, Operand{SAVED_REGS[i]},
                   Operand{address(save_disp(frame.size, i), 8)}));
  }
  if (big_frame) {
    emit_sp_adjust(static_cast<i64>(frame.size));
  } else {
    push(make_inst(MOp::Addi, 8, Operand{SP}, Operand{SP},
                   Operand{Imm{frame.size}}));
  }
  push(make_inst(MOp::Ret, 8));
  body.insts = std::move(out);
}

}  // namespace codegen::direct::aarch64
