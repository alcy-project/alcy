// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/runtime.h"

#include <string>
#include <string_view>

#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/isa.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/aarch64/rodata.h"
#include "codegen/direct/runtime_registry.h"
#include "symbol/mangle.h"

namespace codegen::direct::aarch64::runtime {
namespace {

// The generic aarch64 syscall numbers, the same set riscv64 uses; only
// the register that carries the number differs (x8 here).
constexpr i64 SYS_WRITE = 64;
constexpr i64 SYS_READ = 63;
constexpr i64 SYS_EXIT = 93;
constexpr i64 SYS_MUNMAP = 215;
constexpr i64 SYS_MMAP = 222;

constexpr i64 MAP_PRIVATE_ANON = 0x22;
constexpr i64 PROT_READ_WRITE = 3;

// The number rides x8, beside the argument registers.
void svc(Body& body, const i64 number) {
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{Reg::X8},
                                 Operand{Imm{number}}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Svc, 8, Operand{Imm{0}}));
}

void mov_reg(Body& body, const Reg dst, const Reg src) {
  body.insts.push_back(make_inst(MOp::MovReg, 8, Operand{dst}, Operand{src}));
}

void cond_branch(Body& body, const Cond cond, const u32 label) {
  MInst branch = make_inst(MOp::Bcond, 8, Operand{Label{label}});
  branch.cond = cond;
  body.insts.push_back(branch);
}

Body build_alloc(RoData& rodata) {
  Body body;
  // A zero-byte request needs no mapping. Answer with the alignment
  // itself: non-null, aligned, and never dereferenced.
  const u32 zero_case = body.label_count++;
  const u32 failed = body.label_count++;
  const u32 done = body.label_count++;
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{A0}, Operand{Label{zero_case}}));
  // mmap(0, size, PROT_READ|WRITE, MAP_PRIVATE|ANON, -1, 0)
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{T0}, Operand{A0},
                                 Operand{Imm{0}}));  // size
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{0}}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{T0}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{A2},
                                 Operand{Imm{PROT_READ_WRITE}},
                                 Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{A3},
                                 Operand{Imm{MAP_PRIVATE_ANON}},
                                 Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Movn, 8, Operand{A4}, Operand{Imm{0}}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A5}, Operand{Imm{0}}, Operand{Imm{0}}));
  svc(body, SYS_MMAP);
  // A failed Linux mmap returns a negative errno (e.g. -12 for ENOMEM),
  // not libc's MAP_FAILED. Report the runtime's message and end the
  // process; do not hand back a block.
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{A0}, Operand{ZERO}));
  cond_branch(body, Cond::Lt, failed);
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{done}}));
  MInst at_failed = make_inst(MOp::Nop, 8);
  at_failed.label = failed;
  body.insts.push_back(at_failed);
  constexpr std::string_view MESSAGE = "panic: allocation failed\n";
  const u32 message_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back(rodata.name(rodata.intern(MESSAGE)));
  // The backend resolves the Adrp/Addi pair against the message's
  // rodata offset.
  body.insts.push_back(make_inst(MOp::Adrp, 8, Operand{A1}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A1}, Operand{A1},
                                 Operand{SymbolRef{message_id}}));
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{A2},
                                 Operand{Imm{static_cast<i64>(MESSAGE.size())}},
                                 Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{2}}, Operand{Imm{0}}));
  svc(body, SYS_WRITE);
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{1}}, Operand{Imm{0}}));
  svc(body, SYS_EXIT);
  MInst at_zero = make_inst(MOp::Nop, 8);
  at_zero.label = zero_case;
  body.insts.push_back(at_zero);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{A1}, Operand{Imm{0}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

Body build_dealloc() {
  Body body;
  // A zero-byte request answered with a dangling address owns no
  // mapping; its dealloc is a no-op.
  const u32 free_done = body.label_count++;
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{A1}, Operand{Label{free_done}}));
  svc(body, SYS_MUNMAP);
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = free_done;
  body.insts.push_back(at_done);
  return body;
}

// Intern a byte string under a name the runtime body can reference.
SymbolRef text(Body& body, RoData& rodata, const std::string_view bytes) {
  const std::string& symbol = rodata.name(rodata.intern(bytes));
  for (u32 at = 0; at < body.symbols.size(); ++at) {
    if (body.symbols[at] == symbol) {
      return SymbolRef{at};
    }
  }
  body.symbols.push_back(symbol);
  return SymbolRef{static_cast<u32>(body.symbols.size() - 1)};
}

// The backend resolves user bodies' LoadAddr pairs, so a runtime body
// materializes its own rodata address with an Adrp/Addi pair here.
void write_text(Body& body, const SymbolRef symbol, const i64 length) {
  body.insts.push_back(make_inst(MOp::Adrp, 8, Operand{A3}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A3}, Operand{A3}, Operand{symbol}));
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{2}}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{A3}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{A2},
                                 Operand{Imm{length}}, Operand{Imm{0}}));
  svc(body, SYS_WRITE);
}

// Write `length` bytes starting at `ptr` to stderr. The number is set
// here so the write is self-contained; caller state lives in x registers
// the kernel preserves across the call.
void write_register(Body& body, const Reg ptr, const Reg length) {
  mov_reg(body, A1, ptr);
  mov_reg(body, A2, length);
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{2}}, Operand{Imm{0}}));
  svc(body, SYS_WRITE);
}

// Walk the frame chain x29 and print "  at <name>" for each frame whose
// return address falls in a compiled function. Each table entry is
// {start, size, name_length, pad, name_bytes}, 8-byte aligned; the table
// ends with an all-ones start word. Every live value is in a callee-
// saved register so writes and frame advancement cannot clobber one
// another; the walk never returns, so the entry wrapper's pinned
// argument registers are fair game too.
void emit_backtrace_walk(Body& body, RoData& rodata) {
  constexpr Reg BASE = Reg::X28;
  constexpr Reg CURSOR = Reg::X19;
  constexpr Reg TABLE = Reg::X20;
  constexpr Reg PC = Reg::X21;
  constexpr Reg START = Reg::X22;
  constexpr Reg SPAN = Reg::X23;
  constexpr Reg NAME = Reg::X24;
  constexpr Reg LENGTH = Reg::X25;
  constexpr Reg PREVIOUS = Reg::X26;
  constexpr Reg SENTINEL = Reg::X27;

  const u32 table_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back(::symbol::runtime_symbol("backtrace::funcs_array"));
  const u32 base_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back(::symbol::runtime_symbol("backtrace::text_base"));
  body.insts.push_back(make_inst(MOp::Adrp, 8, Operand{BASE}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{BASE}, Operand{BASE},
                                 Operand{SymbolRef{base_id}}));
  const u32 sites_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back(::symbol::runtime_symbol("backtrace::sites_array"));
  const SymbolRef open_text = text(body, rodata, " (");
  const SymbolRef close_text = text(body, rodata, ")");
  const SymbolRef at_text = text(body, rodata, "  at ");
  const SymbolRef newline = text(body, rodata, "\n");
  const u32 frame_loop = body.label_count++;
  const u32 scan = body.label_count++;
  const u32 advance = body.label_count++;
  const u32 next_frame = body.label_count++;
  const u32 site_scan = body.label_count++;
  const u32 site_advance = body.label_count++;
  const u32 print_newline = body.label_count++;
  const u32 skip_print = body.label_count++;
  const u32 no_match = body.label_count++;
  const u32 finish = body.label_count++;
  mov_reg(body, CURSOR, FP);
  body.insts.push_back(make_inst(MOp::Movn, 8, Operand{SENTINEL},
                                 Operand{Imm{0}}, Operand{Imm{0}}));
  MInst at_frame = make_inst(MOp::Nop, 8);
  at_frame.label = frame_loop;
  body.insts.push_back(at_frame);
  body.insts.push_back(
      make_inst(MOp::Adrp, 8, Operand{TABLE}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{SymbolRef{table_id}}));
  body.insts.push_back(
      make_inst(MOp::Ldr, 8, Operand{PC},
                Operand{make_mem(RegRef{CURSOR}, RETURN_ADDR_DISP)}));
  body.insts.push_back(
      make_inst(MOp::Sub, 8, Operand{PC}, Operand{PC}, Operand{BASE}));
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{PC}, Operand{Label{finish}}));
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{NAME}, Operand{Imm{0}}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{LENGTH}, Operand{Imm{0}},
                                 Operand{Imm{0}}));
  MInst at_scan = make_inst(MOp::Nop, 8);
  at_scan.label = scan;
  body.insts.push_back(at_scan);
  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{START},
                                 Operand{make_mem(RegRef{TABLE}, 0)}));
  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{LENGTH},
                                 Operand{make_mem(RegRef{TABLE}, 16)}));
  body.insts.push_back(
      make_inst(MOp::Cmp, 8, Operand{START}, Operand{SENTINEL}));
  cond_branch(body, Cond::Eq, no_match);
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{PC}, Operand{START}));
  cond_branch(body, Cond::Cc, no_match);
  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{SPAN},
                                 Operand{make_mem(RegRef{TABLE}, 8)}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{SPAN}, Operand{START}, Operand{SPAN}));
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{PC}, Operand{SPAN}));
  cond_branch(body, Cond::Cs, advance);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{NAME}, Operand{TABLE}, Operand{Imm{32}}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{next_frame}}));
  MInst at_advance = make_inst(MOp::Nop, 8);
  at_advance.label = advance;
  body.insts.push_back(at_advance);
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{Imm{32}}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{TABLE}, Operand{TABLE}, Operand{LENGTH}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE}, Operand{Imm{7}}));
  body.insts.push_back(make_inst(MOp::Andi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{Imm{-8}}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{scan}}));
  MInst at_next = make_inst(MOp::Nop, 8);
  at_next.label = next_frame;
  body.insts.push_back(at_next);
  write_text(body, at_text, 5);
  write_register(body, NAME, LENGTH);
  // A second lookup with the same return address finds the call site.
  body.insts.push_back(
      make_inst(MOp::Adrp, 8, Operand{TABLE}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{SymbolRef{sites_id}}));
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{NAME}, Operand{Imm{0}}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Movz, 8, Operand{LENGTH}, Operand{Imm{0}},
                                 Operand{Imm{0}}));
  MInst at_site_scan = make_inst(MOp::Nop, 8);
  at_site_scan.label = site_scan;
  body.insts.push_back(at_site_scan);
  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{START},
                                 Operand{make_mem(RegRef{TABLE}, 0)}));
  body.insts.push_back(make_inst(MOp::Ldr, 8, Operand{SPAN},
                                 Operand{make_mem(RegRef{TABLE}, 16)}));
  body.insts.push_back(
      make_inst(MOp::Cmp, 8, Operand{START}, Operand{SENTINEL}));
  cond_branch(body, Cond::Eq, print_newline);
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{PC}, Operand{START}));
  cond_branch(body, Cond::Cc, site_advance);
  mov_reg(body, LENGTH, SPAN);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{NAME}, Operand{TABLE}, Operand{Imm{32}}));
  MInst at_site_advance = make_inst(MOp::Nop, 8);
  at_site_advance.label = site_advance;
  body.insts.push_back(at_site_advance);
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{Imm{32}}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{TABLE}, Operand{TABLE}, Operand{SPAN}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE}, Operand{Imm{7}}));
  body.insts.push_back(make_inst(MOp::Andi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{Imm{-8}}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{site_scan}}));
  MInst at_newline = make_inst(MOp::Nop, 8);
  at_newline.label = print_newline;
  body.insts.push_back(at_newline);
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{LENGTH}, Operand{Label{skip_print}}));
  write_text(body, open_text, 2);
  write_register(body, NAME, LENGTH);
  write_text(body, close_text, 1);
  MInst at_frame_next = make_inst(MOp::Nop, 8);
  at_frame_next.label = skip_print;
  body.insts.push_back(at_frame_next);
  write_text(body, newline, 1);
  MInst at_no_match = make_inst(MOp::Nop, 8);
  at_no_match.label = no_match;
  body.insts.push_back(at_no_match);
  body.insts.push_back(
      make_inst(MOp::Ldr, 8, Operand{PREVIOUS},
                Operand{make_mem(RegRef{CURSOR}, PREV_FP_DISP)}));
  body.insts.push_back(
      make_inst(MOp::Cmp, 8, Operand{CURSOR}, Operand{PREVIOUS}));
  cond_branch(body, Cond::Cs, finish);
  mov_reg(body, CURSOR, PREVIOUS);
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{frame_loop}}));
  MInst at_finish = make_inst(MOp::Nop, 8);
  at_finish.label = finish;
  body.insts.push_back(at_finish);
}

Body build_panic(RoData& rodata, const bool backtrace) {
  Body body;
  // The four arguments are the message pointer/length and the source
  // site pointer/length. Keep them in registers the write syscall does
  // not touch, then print `panic at <site>: <msg>` or `panic: <msg>`.
  mov_reg(body, T0, A0);
  mov_reg(body, T1, A1);
  mov_reg(body, T2, A2);
  mov_reg(body, T3, A3);
  const SymbolRef at_text = text(body, rodata, "panic at ");
  const SymbolRef bare = text(body, rodata, "panic: ");
  const SymbolRef colon = text(body, rodata, ": ");
  const SymbolRef newline = text(body, rodata, "\n");
  const u32 with_site = body.label_count++;
  const u32 after_head = body.label_count++;
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{T3}, Operand{Label{with_site}}));
  write_text(body, at_text, 9);
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{2}}, Operand{Imm{0}}));
  mov_reg(body, A1, T2);
  mov_reg(body, A2, T3);
  svc(body, SYS_WRITE);
  write_text(body, colon, 2);
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{after_head}}));
  MInst at_with = make_inst(MOp::Nop, 8);
  at_with.label = with_site;
  body.insts.push_back(at_with);
  write_text(body, bare, 7);
  MInst at_after = make_inst(MOp::Nop, 8);
  at_after.label = after_head;
  body.insts.push_back(at_after);
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{2}}, Operand{Imm{0}}));
  mov_reg(body, A1, T0);
  mov_reg(body, A2, T1);
  svc(body, SYS_WRITE);
  write_text(body, newline, 1);
  if (backtrace) {
    emit_backtrace_walk(body, rodata);
  }
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{1}}, Operand{Imm{0}}));
  svc(body, SYS_EXIT);
  return body;
}

Body build_syscall(const i64 number) {
  Body body;
  svc(body, number);
  return body;
}

Body build_memcpy() {
  Body body;
  constexpr Reg RESULT = Reg::X19;
  const u32 loop = body.label_count++;
  const u32 done = body.label_count++;
  mov_reg(body, RESULT, A0);
  MInst at_loop = make_inst(MOp::Nop, 8);
  at_loop.label = loop;
  body.insts.push_back(at_loop);
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{A2}, Operand{Label{done}}));
  body.insts.push_back(
      make_inst(MOp::Ldrb, 1, Operand{T0}, Operand{make_mem(RegRef{A1}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Strb, 1, Operand{T0}, Operand{make_mem(RegRef{A0}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{A0}, Operand{Imm{1}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{A1}, Operand{Imm{1}}));
  body.insts.push_back(
      make_inst(MOp::Subi, 8, Operand{A2}, Operand{A2}, Operand{Imm{1}}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{loop}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  mov_reg(body, A0, RESULT);
  return body;
}

// sys::arg_ptr(index: i64) -> *u8 - the `index`th argument's bytes,
// or null past the end. The entry wrapper pinned argc in x21 and argv
// in x22; 0 past the end.
Body build_arg_ptr() {
  Body body;
  const u32 bad = body.label_count++;
  const u32 done = body.label_count++;
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{A0}, Operand{ZERO}));
  cond_branch(body, Cond::Lt, bad);
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{A0}, Operand{Reg::X21}));
  cond_branch(body, Cond::Cs, bad);
  body.insts.push_back(
      make_inst(MOp::LslImm, 8, Operand{T0}, Operand{A0}, Operand{Imm{3}}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{T0}, Operand{Reg::X22}, Operand{T0}));
  body.insts.push_back(
      make_inst(MOp::Ldr, 8, Operand{A0}, Operand{make_mem(RegRef{T0}, 0)}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{done}}));
  MInst at_bad = make_inst(MOp::Nop, 8);
  at_bad.label = bad;
  body.insts.push_back(at_bad);
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{0}}, Operand{Imm{0}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

// sys::environ_entry(index: i64) -> *u8 - the `index`th environment
// entry ("NAME=VALUE", NUL-terminated), or null past the end of the
// table. The table the entry wrapper pinned (argc in x21, argv in x22)
// is followed by NULL and then the environment pointers, so envp is
// argv + argc + 1; nothing in the runtime pins it separately.
Body build_environ_entry() {
  Body body;
  const u32 walk = body.label_count++;
  const u32 have = body.label_count++;
  const u32 none = body.label_count++;
  const u32 done = body.label_count++;
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{A0}, Operand{ZERO}));
  cond_branch(body, Cond::Lt, none);
  // t0 = envp = argv + (argc + 1) * 8
  body.insts.push_back(make_inst(MOp::LslImm, 8, Operand{T0}, Operand{Reg::X21},
                                 Operand{Imm{3}}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{T0}, Operand{T0}, Operand{Reg::X22}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T0}, Operand{T0}, Operand{Imm{8}}));
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{T1}, Operand{Imm{0}}, Operand{Imm{0}}));
  MInst at_walk = make_inst(MOp::Nop, 8);
  at_walk.label = walk;
  body.insts.push_back(at_walk);
  body.insts.push_back(make_inst(MOp::Cmp, 8, Operand{T1}, Operand{A0}));
  cond_branch(body, Cond::Eq, have);
  body.insts.push_back(
      make_inst(MOp::Ldr, 8, Operand{T2}, Operand{make_mem(RegRef{T0}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Cbz, 8, Operand{T2}, Operand{Label{none}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T0}, Operand{T0}, Operand{Imm{8}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T1}, Operand{T1}, Operand{Imm{1}}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{walk}}));
  MInst at_have = make_inst(MOp::Nop, 8);
  at_have.label = have;
  body.insts.push_back(at_have);
  body.insts.push_back(
      make_inst(MOp::Ldr, 8, Operand{A0}, Operand{make_mem(RegRef{T0}, 0)}));
  body.insts.push_back(make_inst(MOp::B, 8, Operand{Label{done}}));
  MInst at_none = make_inst(MOp::Nop, 8);
  at_none.label = none;
  body.insts.push_back(at_none);
  body.insts.push_back(
      make_inst(MOp::Movz, 8, Operand{A0}, Operand{Imm{0}}, Operand{Imm{0}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

Body build_arg_count() {
  Body body;
  mov_reg(body, A0, Reg::X21);
  return body;
}

using RuntimeEntry = direct::RuntimeEntry<Body>;

// One table holds the names this runtime answers and the bodies behind
// them, so `defines` and `build` cannot disagree about what it carries.
constexpr RuntimeEntry RUNTIME[] = {
    {"alloc",
     [](RoData& rodata, const RuntimeOptions&) { return build_alloc(rodata); }},
    {"dealloc", [](RoData&, const RuntimeOptions&) { return build_dealloc(); }},
    {"panic",
     [](RoData& rodata, const RuntimeOptions& options) {
       return build_panic(rodata, options.backtrace);
     }},
    {"sys::arg_count",
     [](RoData&, const RuntimeOptions&) { return build_arg_count(); }},
    {"sys::arg_ptr",
     [](RoData&, const RuntimeOptions&) { return build_arg_ptr(); }},
    {"sys::environ_entry",
     [](RoData&, const RuntimeOptions&) { return build_environ_entry(); }},
    {"sys::write",
     [](RoData&, const RuntimeOptions&) { return build_syscall(SYS_WRITE); }},
    {"sys::read",
     [](RoData&, const RuntimeOptions&) { return build_syscall(SYS_READ); }},
    {"memcpy", [](RoData&, const RuntimeOptions&) { return build_memcpy(); }},
};

}  // namespace

// The registry key for an external symbol: the item a runtime symbol
// spells. The table beside the runtime items holds the plain C names
// the runtime answers on some targets, which only their spelling
// reaches.
std::string item_of(const std::string_view symbol) {
  return ::symbol::runtime_symbol_item(symbol).value_or(std::string(symbol));
}

bool defines(const std::string_view name) {
  return direct::runtime_defines(RUNTIME, item_of(name));
}

Body build(const std::string_view name,
           RoData& rodata,
           const RuntimeOptions& options) {
  return direct::build_runtime_entry(RUNTIME, item_of(name), rodata, options);
}

}  // namespace codegen::direct::aarch64::runtime
