// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/riscv64/runtime.h"

#include <string>
#include <string_view>

#include "codegen/direct/riscv64/frame.h"
#include "codegen/direct/riscv64/isa.h"
#include "codegen/direct/riscv64/minst.h"
#include "codegen/direct/riscv64/rodata.h"
#include "debug/dcheck.h"

namespace codegen::direct::riscv64::runtime {
namespace {

constexpr i64 SYS_WRITE = 64;
constexpr i64 SYS_READ = 63;
constexpr i64 SYS_EXIT = 93;
constexpr i64 SYS_MUNMAP = 215;
constexpr i64 SYS_MMAP = 222;

constexpr i64 MAP_PRIVATE_ANON = 0x22;
constexpr i64 PROT_READ_WRITE = 3;

void ecall(Body& body, const i64 number) {
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A7}, Operand{ZERO},
                                 Operand{Imm{number}}));
  body.insts.push_back(make_inst(MOp::Ecall, 8));
}

// Write a (ptr, len) string to `descriptor`; a0=ptr, a1=len on entry.
Body build_write(const i64 descriptor) {
  Body body;
  // The syscall may consume fewer bytes than asked for. Keep the cursor
  // and the remaining count outside the argument registers it overwrites.
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T0}, Operand{A0}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T1}, Operand{A1}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{T2}, Operand{ZERO},
                                 Operand{Imm{descriptor}}));
  const u32 loop = body.label_count++;
  const u32 done = body.label_count++;
  MInst at_loop = make_inst(MOp::Nop, 8);
  at_loop.label = loop;
  body.insts.push_back(at_loop);
  MInst empty =
      make_inst(MOp::Beq, 8, Operand{T1}, Operand{ZERO}, Operand{Label{done}});
  empty.cond = Cond::Eq;
  body.insts.push_back(empty);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{T2}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{T0}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A2}, Operand{T1}, Operand{Imm{0}}));
  ecall(body, SYS_WRITE);
  MInst failed =
      make_inst(MOp::Blt, 8, Operand{A0}, Operand{ZERO}, Operand{Label{done}});
  failed.cond = Cond::Lt;
  body.insts.push_back(failed);
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{T0}, Operand{T0}, Operand{A0}));
  body.insts.push_back(
      make_inst(MOp::Sub, 8, Operand{T1}, Operand{T1}, Operand{A0}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{loop}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

Body build_alloc(RoData& rodata) {
  Body body;
  // A zero-byte request needs no mapping. Answer with the alignment
  // itself: non-null, aligned, and never dereferenced.
  const u32 zero_case = body.label_count++;
  const u32 failed = body.label_count++;
  const u32 done = body.label_count++;
  body.insts.push_back(make_inst(MOp::Beq, 8, Operand{A0}, Operand{ZERO},
                                 Operand{Label{zero_case}}));
  // mmap(0, size, PROT_READ|WRITE, MAP_PRIVATE|ANON, -1, 0)
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{T0}, Operand{A0},
                                 Operand{Imm{0}}));  // size
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{T0}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A2}, Operand{ZERO},
                                 Operand{Imm{PROT_READ_WRITE}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A3}, Operand{ZERO},
                                 Operand{Imm{MAP_PRIVATE_ANON}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A4}, Operand{ZERO}, Operand{Imm{-1}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A5}, Operand{ZERO}, Operand{Imm{0}}));
  ecall(body, SYS_MMAP);
  // A failed Linux mmap returns a negative errno (e.g. -12 for ENOMEM),
  // not libc's MAP_FAILED. Report the runtime's message and end the
  // process; do not hand back a block.
  MInst refused = make_inst(MOp::Blt, 8, Operand{A0}, Operand{ZERO},
                            Operand{Label{failed}});
  refused.cond = Cond::Lt;
  body.insts.push_back(refused);
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{done}}));
  MInst at_failed = make_inst(MOp::Auipc, 8, Operand{T0}, Operand{Imm{0}});
  at_failed.label = failed;
  body.insts.push_back(at_failed);
  constexpr std::string_view MESSAGE = "panic: allocation failed\n";
  const u32 message_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back(rodata.name(rodata.intern(MESSAGE)));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{T0}, Operand{T0},
                                 Operand{SymbolRef{message_id}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{T0}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A2}, Operand{ZERO},
                Operand{Imm{static_cast<i64>(MESSAGE.size())}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{2}}));
  ecall(body, SYS_WRITE);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{1}}));
  ecall(body, SYS_EXIT);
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
  body.insts.push_back(make_inst(MOp::Beq, 8, Operand{A1}, Operand{ZERO},
                                 Operand{Label{free_done}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A1}, Operand{A1},
                                 Operand{Imm{0}}));  // len already in a1
  ecall(body, SYS_MUNMAP);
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

// The backend expands LoadAddr only for user bodies, so a runtime body
// materializes its own rodata address with an auipc/addi pair.
void write_text(Body& body, const SymbolRef symbol, const i64 length) {
  // A3 was copied into T3 already and is free across the write syscall.
  MInst hi = make_inst(MOp::Auipc, 8, Operand{A3}, Operand{Imm{0}});
  body.insts.push_back(hi);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A3}, Operand{A3}, Operand{symbol}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{2}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{A3}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A2}, Operand{ZERO},
                                 Operand{Imm{length}}));
  ecall(body, SYS_WRITE);
}

// Write `length` bytes starting at `ptr` to stderr. A7 is set here so
// the write is self-contained; caller state lives in S registers.
void write_register(Body& body, Reg ptr, Reg length) {
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{ptr}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A2}, Operand{length}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{2}}));
  ecall(body, SYS_WRITE);
}

// Walk the frame chain s1 and print "  at <name>" for each frame whose
// return address falls in a compiled function. Each table entry is
// {start, size, name_length, pad, name_bytes}, 8-byte aligned; the table
// ends with an all-ones start word. Every live value is in a distinct
// register so writes and frame advancement cannot clobber one another.
void emit_backtrace_walk(Body& body, RoData& rodata) {
  constexpr Reg BASE = S0;
  constexpr Reg CURSOR = Reg::X18;
  constexpr Reg TABLE = Reg::X19;
  constexpr Reg PC = Reg::X20;
  constexpr Reg START = Reg::X21;
  constexpr Reg SPAN = Reg::X22;
  constexpr Reg NAME = Reg::X23;
  constexpr Reg LENGTH = Reg::X24;
  constexpr Reg PREVIOUS = Reg::X25;
  constexpr Reg SENTINEL = Reg::X27;

  const u32 table_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back("alcy_bt_funcs_array");
  const u32 base_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back("alcy_bt_text_base");
  body.insts.push_back(
      make_inst(MOp::Auipc, 8, Operand{BASE}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{BASE}, Operand{BASE},
                                 Operand{SymbolRef{base_id}}));
  const u32 sites_id = static_cast<u32>(body.symbols.size());
  body.symbols.push_back("alcy_bt_sites_array");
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
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{CURSOR}, Operand{S1}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{SENTINEL}, Operand{ZERO},
                                 Operand{Imm{-1}}));
  MInst at_frame = make_inst(MOp::Nop, 8);
  at_frame.label = frame_loop;
  body.insts.push_back(at_frame);
  body.insts.push_back(
      make_inst(MOp::Auipc, 8, Operand{TABLE}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{SymbolRef{table_id}}));
  body.insts.push_back(
      make_inst(MOp::Ld, 8, Operand{PC},
                Operand{make_mem(RegRef{CURSOR}, RETURN_ADDR_DISP)}));
  body.insts.push_back(
      make_inst(MOp::Sub, 8, Operand{PC}, Operand{PC}, Operand{BASE}));
  MInst no_pc = make_inst(MOp::Beq, 8, Operand{PC}, Operand{ZERO},
                          Operand{Label{finish}});
  no_pc.cond = Cond::Eq;
  body.insts.push_back(no_pc);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{NAME}, Operand{ZERO}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{LENGTH}, Operand{ZERO}, Operand{Imm{0}}));
  MInst at_scan = make_inst(MOp::Nop, 8);
  at_scan.label = scan;
  body.insts.push_back(at_scan);
  body.insts.push_back(make_inst(MOp::Ld, 8, Operand{START},
                                 Operand{make_mem(RegRef{TABLE}, 0)}));
  body.insts.push_back(make_inst(MOp::Ld, 8, Operand{LENGTH},
                                 Operand{make_mem(RegRef{TABLE}, 16)}));
  MInst at_end = make_inst(MOp::Beq, 8, Operand{START}, Operand{SENTINEL},
                           Operand{Label{no_match}});
  at_end.cond = Cond::Eq;
  body.insts.push_back(at_end);
  MInst too_high = make_inst(MOp::Bltu, 8, Operand{PC}, Operand{START},
                             Operand{Label{no_match}});
  too_high.cond = Cond::Ltu;
  body.insts.push_back(too_high);
  body.insts.push_back(make_inst(MOp::Ld, 8, Operand{SPAN},
                                 Operand{make_mem(RegRef{TABLE}, 8)}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{SPAN}, Operand{START}, Operand{SPAN}));
  MInst too_low = make_inst(MOp::Bgeu, 8, Operand{PC}, Operand{SPAN},
                            Operand{Label{advance}});
  too_low.cond = Cond::Geu;
  body.insts.push_back(too_low);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{NAME}, Operand{TABLE}, Operand{Imm{32}}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{next_frame}}));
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
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{scan}}));
  MInst at_next = make_inst(MOp::Nop, 8);
  at_next.label = next_frame;
  body.insts.push_back(at_next);
  write_text(body, at_text, 5);
  write_register(body, NAME, LENGTH);
  // A second lookup with the same return address finds the call site.
  body.insts.push_back(
      make_inst(MOp::Auipc, 8, Operand{TABLE}, Operand{Imm{0}}));
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{TABLE}, Operand{TABLE},
                                 Operand{SymbolRef{sites_id}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{NAME}, Operand{ZERO}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{LENGTH}, Operand{ZERO}, Operand{Imm{0}}));
  MInst at_site_scan = make_inst(MOp::Nop, 8);
  at_site_scan.label = site_scan;
  body.insts.push_back(at_site_scan);
  body.insts.push_back(make_inst(MOp::Ld, 8, Operand{START},
                                 Operand{make_mem(RegRef{TABLE}, 0)}));
  body.insts.push_back(make_inst(MOp::Ld, 8, Operand{SPAN},
                                 Operand{make_mem(RegRef{TABLE}, 16)}));
  MInst site_end = make_inst(MOp::Beq, 8, Operand{START}, Operand{SENTINEL},
                             Operand{Label{print_newline}});
  site_end.cond = Cond::Eq;
  body.insts.push_back(site_end);
  MInst site_high = make_inst(MOp::Bltu, 8, Operand{PC}, Operand{START},
                              Operand{Label{site_advance}});
  site_high.cond = Cond::Ltu;
  body.insts.push_back(site_high);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{LENGTH}, Operand{SPAN}, Operand{Imm{0}}));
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
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{site_scan}}));
  MInst at_newline = make_inst(MOp::Nop, 8);
  at_newline.label = print_newline;
  body.insts.push_back(at_newline);
  MInst site_none = make_inst(MOp::Beq, 8, Operand{LENGTH}, Operand{ZERO},
                              Operand{Label{skip_print}});
  site_none.cond = Cond::Eq;
  body.insts.push_back(site_none);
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
      make_inst(MOp::Ld, 8, Operand{PREVIOUS},
                Operand{make_mem(RegRef{CURSOR}, PREV_FP_DISP)}));
  MInst bad_chain = make_inst(MOp::Bgeu, 8, Operand{CURSOR}, Operand{PREVIOUS},
                              Operand{Label{finish}});
  bad_chain.cond = Cond::Geu;
  body.insts.push_back(bad_chain);
  body.insts.push_back(make_inst(MOp::Addi, 8, Operand{CURSOR},
                                 Operand{PREVIOUS}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{frame_loop}}));
  MInst at_finish = make_inst(MOp::Nop, 8);
  at_finish.label = finish;
  body.insts.push_back(at_finish);
}

Body build_panic(RoData& rodata, bool backtrace) {
  Body body;
  // The four arguments are the message pointer/length and the source
  // site pointer/length. Keep them in registers the write syscall does
  // not touch, then print `panic at <site>: <msg>` or `panic: <msg>`.
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T0}, Operand{A0}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T1}, Operand{A1}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T2}, Operand{A2}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T3}, Operand{A3}, Operand{Imm{0}}));
  const SymbolRef at_text = text(body, rodata, "panic at ");
  const SymbolRef bare = text(body, rodata, "panic: ");
  const SymbolRef colon = text(body, rodata, ": ");
  const SymbolRef newline = text(body, rodata, "\n");
  const u32 with_site = body.label_count++;
  const u32 after_head = body.label_count++;
  MInst branch = make_inst(MOp::Beq, 8, Operand{T3}, Operand{ZERO},
                           Operand{Label{with_site}});
  branch.cond = Cond::Eq;
  body.insts.push_back(branch);
  write_text(body, at_text, 9);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{2}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{T2}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A2}, Operand{T3}, Operand{Imm{0}}));
  ecall(body, SYS_WRITE);
  write_text(body, colon, 2);
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{after_head}}));
  MInst at_with = make_inst(MOp::Nop, 8);
  at_with.label = with_site;
  body.insts.push_back(at_with);
  write_text(body, bare, 7);
  MInst at_after = make_inst(MOp::Nop, 8);
  at_after.label = after_head;
  body.insts.push_back(at_after);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{2}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{T0}, Operand{Imm{0}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A2}, Operand{T1}, Operand{Imm{0}}));
  ecall(body, SYS_WRITE);
  write_text(body, newline, 1);
  if (backtrace) {
    emit_backtrace_walk(body, rodata);
  }
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{1}}));
  ecall(body, SYS_EXIT);
  return body;
}

Body build_syscall(const i64 number) {
  Body body;
  ecall(body, number);
  return body;
}

Body build_memcpy() {
  Body body;
  constexpr Reg RESULT = Reg::X25;
  const u32 loop = body.label_count++;
  const u32 done = body.label_count++;
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{RESULT}, Operand{A0}, Operand{Imm{0}}));
  MInst at_loop = make_inst(MOp::Nop, 8);
  at_loop.label = loop;
  body.insts.push_back(at_loop);
  MInst end =
      make_inst(MOp::Beq, 8, Operand{A2}, Operand{ZERO}, Operand{Label{done}});
  end.cond = Cond::Eq;
  body.insts.push_back(end);
  body.insts.push_back(
      make_inst(MOp::Lbu, 1, Operand{T0}, Operand{make_mem(RegRef{A1}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Sb, 1, Operand{T0}, Operand{make_mem(RegRef{A0}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{A0}, Operand{Imm{1}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A1}, Operand{A1}, Operand{Imm{1}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A2}, Operand{A2}, Operand{Imm{-1}}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{loop}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{RESULT}, Operand{Imm{0}}));
  return body;
}

Body build_error_kind() {
  Body body;
  // Linux errno numbers mapped to the portable codes lib/std/sys names.
  constexpr i64 ERR_EINTR = 4;
  constexpr i64 ERR_EAGAIN = 11;
  constexpr i64 ERR_ENOENT = 2;
  constexpr i64 ERR_EACCES = 13;
  constexpr i64 ERR_EPIPE = 32;
  constexpr i64 ERR_EINVAL = 22;
  constexpr i64 INTERRUPTED = 1;
  constexpr i64 WOULD_BLOCK = 2;
  constexpr i64 NOT_FOUND = 3;
  constexpr i64 PERMISSION_DENIED = 4;
  constexpr i64 BROKEN_PIPE = 5;
  constexpr i64 INVALID_INPUT = 6;
  constexpr struct {
    i64 number;
    i64 kind;
  } MAPPINGS[] = {{ERR_EINTR, INTERRUPTED}, {ERR_EAGAIN, WOULD_BLOCK},
                  {ERR_ENOENT, NOT_FOUND},  {ERR_EACCES, PERMISSION_DENIED},
                  {ERR_EPIPE, BROKEN_PIPE}, {ERR_EINVAL, INVALID_INPUT}};
  const u32 done = body.label_count++;
  for (const auto& mapping : MAPPINGS) {
    const u32 next = body.label_count++;
    MInst branch =
        make_inst(MOp::Bne, 8, Operand{A0}, Operand{Imm{mapping.number}},
                  Operand{Label{next}});
    branch.cond = Cond::Ne;
    body.insts.push_back(branch);
    body.insts.push_back(make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO},
                                   Operand{Imm{mapping.kind}}));
    body.insts.push_back(
        make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{done}}));
    MInst at_next = make_inst(MOp::Nop, 8);
    at_next.label = next;
    body.insts.push_back(at_next);
  }
  // An unmapped errno is Other (0), as the portable interface specifies.
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{0}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

// alcy_arg_ptr(index: i64) -> *u8 - the `index`th argument's bytes,
// or null past the end. _start pinned argc in s6 and argv in tp; 0 past
// the end.
Body build_arg_ptr() {
  Body body;
  const u32 bad = body.label_count++;
  const u32 done = body.label_count++;
  MInst neg =
      make_inst(MOp::Blt, 8, Operand{A0}, Operand{ZERO}, Operand{Label{bad}});
  neg.cond = Cond::Lt;
  body.insts.push_back(neg);
  MInst past = make_inst(MOp::Bgeu, 8, Operand{A0}, Operand{Reg::X21},
                         Operand{Label{bad}});
  past.cond = Cond::Geu;
  body.insts.push_back(past);
  body.insts.push_back(
      make_inst(MOp::Slli, 8, Operand{T0}, Operand{A0}, Operand{Imm{3}}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{T0}, Operand{Reg::X4}, Operand{T0}));
  body.insts.push_back(
      make_inst(MOp::Ld, 8, Operand{A0}, Operand{make_mem(RegRef{T0}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{done}}));
  MInst at_bad = make_inst(MOp::Nop, 8);
  at_bad.label = bad;
  body.insts.push_back(at_bad);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{0}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

// alcy_environ_entry(index: i64) -> *u8 - the `index`th environment
// entry ("NAME=VALUE", NUL-terminated), or null past the end of the
// table. The table the entry wrapper pinned (argc in s5, argv in tp)
// is followed by NULL and then the environment pointers, so envp is
// argv + argc + 1; nothing in the runtime pins it separately.
Body build_environ_entry() {
  Body body;
  const u32 walk = body.label_count++;
  const u32 have = body.label_count++;
  const u32 none = body.label_count++;
  const u32 done = body.label_count++;
  MInst neg =
      make_inst(MOp::Blt, 8, Operand{A0}, Operand{ZERO}, Operand{Label{none}});
  neg.cond = Cond::Lt;
  body.insts.push_back(neg);
  // t0 = envp = argv + (argc + 1) * 8
  body.insts.push_back(
      make_inst(MOp::Slli, 8, Operand{T0}, Operand{Reg::X21}, Operand{Imm{3}}));
  body.insts.push_back(
      make_inst(MOp::Add, 8, Operand{T0}, Operand{T0}, Operand{Reg::X4}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T0}, Operand{T0}, Operand{Imm{8}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T1}, Operand{ZERO}, Operand{Imm{0}}));
  MInst at_walk = make_inst(MOp::Nop, 8);
  at_walk.label = walk;
  body.insts.push_back(at_walk);
  MInst at_index =
      make_inst(MOp::Beq, 8, Operand{T1}, Operand{A0}, Operand{Label{have}});
  at_index.cond = Cond::Eq;
  body.insts.push_back(at_index);
  body.insts.push_back(
      make_inst(MOp::Ld, 8, Operand{T2}, Operand{make_mem(RegRef{T0}, 0)}));
  MInst end =
      make_inst(MOp::Beq, 8, Operand{T2}, Operand{ZERO}, Operand{Label{none}});
  end.cond = Cond::Eq;
  body.insts.push_back(end);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T0}, Operand{T0}, Operand{Imm{8}}));
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{T1}, Operand{T1}, Operand{Imm{1}}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{walk}}));
  MInst at_have = make_inst(MOp::Nop, 8);
  at_have.label = have;
  body.insts.push_back(at_have);
  body.insts.push_back(
      make_inst(MOp::Ld, 8, Operand{A0}, Operand{make_mem(RegRef{T0}, 0)}));
  body.insts.push_back(
      make_inst(MOp::Jal, 8, Operand{ZERO}, Operand{Label{done}}));
  MInst at_none = make_inst(MOp::Nop, 8);
  at_none.label = none;
  body.insts.push_back(at_none);
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{ZERO}, Operand{Imm{0}}));
  MInst at_done = make_inst(MOp::Nop, 8);
  at_done.label = done;
  body.insts.push_back(at_done);
  return body;
}

Body build_arg_count() {
  Body body;
  body.insts.push_back(
      make_inst(MOp::Addi, 8, Operand{A0}, Operand{Reg::X21}, Operand{Imm{0}}));
  return body;
}

using Builder = Body (*)(RoData&, bool);

struct RuntimeEntry {
  std::string_view name;
  Builder build;
};

// One table holds the names this runtime answers and the bodies behind
// them, so `defines` and `build` cannot disagree about what it carries.
constexpr RuntimeEntry RUNTIME[] = {
    {"alcy_print", [](RoData&, bool) { return build_write(1); }},
    {"alcy_println", [](RoData&, bool) { return build_write(1); }},
    {"alcy_eprint", [](RoData&, bool) { return build_write(2); }},
    {"alcy_eprintln", [](RoData&, bool) { return build_write(2); }},
    {"alcy_alloc", [](RoData& rodata, bool) { return build_alloc(rodata); }},
    {"alcy_dealloc", [](RoData&, bool) { return build_dealloc(); }},
    {"alcy_panic",
     [](RoData& rodata, bool backtrace) {
       return build_panic(rodata, backtrace);
     }},
    {"alcy_arg_count", [](RoData&, bool) { return build_arg_count(); }},
    {"alcy_arg_ptr", [](RoData&, bool) { return build_arg_ptr(); }},
    {"alcy_environ_entry", [](RoData&, bool) { return build_environ_entry(); }},
    {"alcy_sys_write", [](RoData&, bool) { return build_syscall(SYS_WRITE); }},
    {"alcy_sys_read", [](RoData&, bool) { return build_syscall(SYS_READ); }},
    {"alcy_error_kind", [](RoData&, bool) { return build_error_kind(); }},
    {"memcpy", [](RoData&, bool) { return build_memcpy(); }},
};

const RuntimeEntry* find(const std::string_view name) {
  for (const RuntimeEntry& entry : RUNTIME) {
    if (entry.name == name) {
      return &entry;
    }
  }
  return nullptr;
}

}  // namespace

bool defines(const std::string_view name) {
  return find(name) != nullptr;
}

Body build(const std::string_view name, RoData& rodata, const bool backtrace) {
  const RuntimeEntry* entry = find(name);
  DCHECK_MSG(entry != nullptr,
             "the runtime was asked for a name it does not define");
  if (entry == nullptr) {
    return Body{};
  }
  return entry->build(rodata, backtrace);
}

}  // namespace codegen::direct::riscv64::runtime
