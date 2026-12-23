// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/entry.h"

#include <string_view>
#include <vector>

#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/aarch64/rodata.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/type.h"

namespace codegen::direct::aarch64 {

EntryBody build_entry(const ir::Function& function,
                      const ir::Storage& storage,
                      const ir::PointerWidth width,
                      RoData& rodata,
                      const bool freestanding) {
  EntryBody entry;
  const ir::TypeIdx result_type = function.meta.return_type;
  const ir::TypeTag result_tag = storage.types()[result_type.idx].tag;
  entry.returns_enum = result_tag == ir::TypeTag::Enum;
  if (entry.returns_enum) {
    const u64 raw = storage.layout_of(result_type, width).size;
    entry.sret_bytes = static_cast<i64>((raw + 15) & ~15ull);
  }
  constexpr std::string_view ERR = "main returned Err\n";
  if (entry.returns_enum) {
    entry.err_index = rodata.intern(ERR);
  }

  std::vector<MInst>& wrapper = entry.insts;
  const auto mov = [&](const Reg dst, const Reg src) {
    wrapper.push_back(make_inst(MOp::MovReg, 8, Operand{dst}, Operand{src}));
  };
  if (freestanding) {
    // At the ELF entry the initial stack holds argc and then the argv
    // pointers. Pin both for the runtime's argument intrinsics, and
    // terminate the backtrace frame chain at the process entry.
    wrapper.push_back(make_inst(MOp::Ldr, 8, Operand{Reg::X21},
                                Operand{make_mem(RegRef{SP}, 0)}));
    wrapper.push_back(make_inst(MOp::Addi, 8, Operand{Reg::X22}, Operand{SP},
                                Operand{Imm{8}}));
    mov(FP, ZERO);
  } else {
    // The C startup calls main(argc, argv, envp) in x0-x2. x21 and x22
    // are callee-saved, so the C runtime's copies go to the stack and
    // come back before the return. x30 carries the C runtime's return
    // address, and the `bl` to the body overwrites it; the epilogue's
    // `ret` reads it back, so it goes to the stack too.
    wrapper.push_back(
        make_inst(MOp::Subi, 8, Operand{SP}, Operand{SP}, Operand{Imm{32}}));
    wrapper.push_back(make_inst(MOp::Str, 8, Operand{Reg::X21},
                                Operand{make_mem(RegRef{SP}, 0)}));
    wrapper.push_back(make_inst(MOp::Str, 8, Operand{Reg::X22},
                                Operand{make_mem(RegRef{SP}, 8)}));
    wrapper.push_back(make_inst(MOp::Str, 8, Operand{Reg::X30},
                                Operand{make_mem(RegRef{SP}, 16)}));
    mov(Reg::X21, Reg::X0);
    mov(Reg::X22, Reg::X1);
  }
  if (entry.sret_bytes > 0) {
    if (fits_add_imm(entry.sret_bytes)) {
      wrapper.push_back(make_inst(MOp::Subi, 8, Operand{SP}, Operand{SP},
                                  Operand{Imm{entry.sret_bytes}}));
    } else {
      // sp moves by immediate chunks: register 31 is the zero
      // register in the register form, not the stack pointer.
      const u64 hi = static_cast<u64>(entry.sret_bytes) & ~0xfffull;
      const u64 lo = static_cast<u64>(entry.sret_bytes) & 0xfffu;
      if (hi != 0) {
        wrapper.push_back(make_inst(MOp::Subi, 8, Operand{SP}, Operand{SP},
                                    Operand{Imm{static_cast<i64>(hi)}}));
      }
      if (lo != 0) {
        wrapper.push_back(make_inst(MOp::Subi, 8, Operand{SP}, Operand{SP},
                                    Operand{Imm{static_cast<i64>(lo)}}));
      }
    }
    // The indirect-result slot is the callee's x8. The copy rides the
    // immediate form: register 31 is the stack pointer there, while a
    // register-form move would read the zero register instead.
    wrapper.push_back(make_inst(MOp::Addi, 8, Operand{SRET_REG}, Operand{SP},
                                Operand{Imm{0}}));
  }
  entry.call_at = static_cast<u32>(wrapper.size());
  // A zero placeholder the backend rewrites to the entry's offset.
  wrapper.push_back(make_inst(MOp::Bl, 8, Operand{Imm{0}}));
  if (entry.returns_enum) {
    const u8 tag_width = ir::enum_tag_width(storage.state(), result_type);
    const MOp load = tag_width == 1   ? MOp::Ldrb
                     : tag_width == 2 ? MOp::Ldrh
                     : tag_width == 4 ? MOp::Ldr
                                      : MOp::Ldr;
    const u8 access = tag_width == 8 ? 8 : tag_width;
    wrapper.push_back(
        make_inst(load, access, Operand{T0}, Operand{make_mem(RegRef{SP}, 0)}));
    const u32 ok = entry.labels++;
    const u32 exit_label = entry.labels++;
    wrapper.push_back(make_inst(MOp::Cbz, 8, Operand{T0}, Operand{Label{ok}}));
    // Err: print the reason to stderr, then exit with status one.
    entry.message_at = static_cast<u32>(wrapper.size());
    wrapper.push_back(make_inst(MOp::Adrp, 8, Operand{A1}, Operand{Imm{0}}));
    wrapper.push_back(
        make_inst(MOp::Addi, 8, Operand{A1}, Operand{A1}, Operand{Imm{0}}));
    wrapper.push_back(
        make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{2}}, Operand{Imm{0}}));
    wrapper.push_back(make_inst(MOp::Movz, 8, Operand{A2},
                                Operand{Imm{static_cast<i64>(ERR.size())}},
                                Operand{Imm{0}}));
    // The write number rides x8; the callee may have left anything
    // there, including the indirect-result pointer it was handed.
    wrapper.push_back(make_inst(MOp::Movz, 8, Operand{Reg::X8},
                                Operand{Imm{64}}, Operand{Imm{0}}));
    wrapper.push_back(make_inst(MOp::Svc, 8, Operand{Imm{0}}));
    wrapper.push_back(
        make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{1}}, Operand{Imm{0}}));
    wrapper.push_back(make_inst(MOp::B, 8, Operand{Label{exit_label}}));
    MInst at_ok = make_inst(MOp::Nop, 8);
    at_ok.label = ok;
    wrapper.push_back(at_ok);
    wrapper.push_back(
        make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{0}}, Operand{Imm{0}}));
    MInst at_exit = make_inst(MOp::Nop, 8);
    at_exit.label = exit_label;
    wrapper.push_back(at_exit);
  }
  if (freestanding) {
    // `_start` owns the process: the answer becomes the exit status.
    wrapper.push_back(make_inst(MOp::Movz, 8, Operand{Reg::X8},
                                Operand{Imm{93}}, Operand{Imm{0}}));
    wrapper.push_back(make_inst(MOp::Svc, 8, Operand{Imm{0}}));
  } else {
    if (entry.sret_bytes > 0) {
      if (fits_add_imm(entry.sret_bytes)) {
        wrapper.push_back(make_inst(MOp::Addi, 8, Operand{SP}, Operand{SP},
                                    Operand{Imm{entry.sret_bytes}}));
      } else {
        const u64 hi = static_cast<u64>(entry.sret_bytes) & ~0xfffull;
        const u64 lo = static_cast<u64>(entry.sret_bytes) & 0xfffu;
        if (hi != 0) {
          wrapper.push_back(make_inst(MOp::Addi, 8, Operand{SP}, Operand{SP},
                                      Operand{Imm{static_cast<i64>(hi)}}));
        }
        if (lo != 0) {
          wrapper.push_back(make_inst(MOp::Addi, 8, Operand{SP}, Operand{SP},
                                      Operand{Imm{static_cast<i64>(lo)}}));
        }
      }
    }
    wrapper.push_back(make_inst(MOp::Ldr, 8, Operand{Reg::X21},
                                Operand{make_mem(RegRef{SP}, 0)}));
    wrapper.push_back(make_inst(MOp::Ldr, 8, Operand{Reg::X22},
                                Operand{make_mem(RegRef{SP}, 8)}));
    wrapper.push_back(make_inst(MOp::Ldr, 8, Operand{Reg::X30},
                                Operand{make_mem(RegRef{SP}, 16)}));
    wrapper.push_back(
        make_inst(MOp::Addi, 8, Operand{SP}, Operand{SP}, Operand{Imm{32}}));
    wrapper.push_back(make_inst(MOp::Ret, 8));
  }
  return entry;
}

}  // namespace codegen::direct::aarch64
