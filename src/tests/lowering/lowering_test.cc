// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lowering/lowering.h"

#include <deque>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/types.h"
#include "codegen/llvm/common.h"
#include "codegen/llvm/llvm_backend.h"
#include "codegen/llvm/llvm_ir_emitter.h"
#include "codegen/llvm/target.h"
#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "ir/block.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/instruction.h"
#include "ir/opcode.h"
#include "ir/operand.h"
#include "ir/parametric.h"
#include "ir/storage.h"
#include "ir/type.h"
#include "ir/verifier.h"
#include "lowering/diag_code.h"
#include "opt/options.h"
#include "source/source.h"
#include "symbol/mangle.h"
#include "tests/lowering/lowering_fixture.h"

namespace lowering {

namespace {

// The host machine, which is what these cases emit for; the emitter reads
// the module's layout, so the module is configured the way the pipeline
// configures it.
codegen::llvm::Target host_target() {
  return codegen::llvm::Target{codegen::llvm::host_triple(),
                               ir::PointerWidth::W64};
}

}  // namespace

TEST_CASE("Lower evaluates a const item initializer") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "const N: i32 := 1 + 2\n"
                   "const M: i32 := N * 2\n"
                   "\n"
                   "fn main() -> i32 {\n"
                   "  ret M\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.lowered.has_value());
  CHECK(result.ok);
  CHECK(!f.bag.has_errors());
}

TEST_CASE("Lower evaluates a comp fn through a const item") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "comp fn twice(x: i32) -> i32 {\n"
                   "  ret match x {\n"
                   "    v if v > 0 => v * 2,\n"
                   "    _ => 0,\n"
                   "  }\n"
                   "}\n"
                   "const N: i32 := twice(21)\n"
                   // Indexing a one-element array is an oracle for the
                   // fold: any value but 42 is out of bounds and fails.
                   "const CHECK: i32 := [0][N - 42]\n"
                   "\n"
                   "fn main() -> i32 {\n"
                   "  ret CHECK\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.lowered.has_value());
  CHECK(result.ok);
  CHECK(!f.bag.has_errors());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
}

TEST_CASE("Lower reports a const cycle instead of recursing") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "const A: i32 := B\n"
                   "const B: i32 := A\n"
                   "\n"
                   "fn main() -> i32 {\n"
                   "  ret A\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(!result.ok);
  CHECK(f.bag.has_errors());
}

TEST_CASE("Lower straight-line arithmetic") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn add(a: i32, b: i32) -> i32 {\n"
                   "  ret a + b * 2\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := add(1, 2)\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  CHECK(result.lowered->storage->functions().size() == 2);
  CHECK(ir::verify_storage(*result.lowered->storage).is_ok());
}

TEST_CASE("Lowering hands back the checked package it consumed") {
  VirtualDir dir;
  write_all(dir, {{"main.al", "fn main() -> i32 {\n  ret 0\n}\n"}});

  Fixture f;
  CheckCase checked = check_case(dir, "main.al", {"main.al"}, f);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }

  std::optional<analyzer::CheckedPackage> handed_back;
  base::Result<LoweredPackage, diag::Reported> lowered = lower_package(
      std::move(*checked.checked), ir::PointerWidth::W64, "x86_64", f.ast,
      f.strings, f.bag, nullptr, &f.sources, f.fn_budget, &handed_back);
  CHECK(lowered.is_ok());
  CHECK(handed_back.has_value());
  if (!handed_back.has_value()) {
    return;
  }
  // Checked metadata survives even though the type storage moved out.
  CHECK(!handed_back->modules.empty());
  CHECK(!handed_back->tree.modules.empty());
  // The proof moved into lowering, so the handed-back storage is empty.
  CHECK(handed_back->types->state().types.empty());
}

TEST_CASE("Lower structs tuples fields and borrows") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "struct Point { x: i32, y: i32 }\n"
                   "fn get(p: &Point) -> i32 {\n"
                   "  ret p.x + p.y\n"
                   "}\n"
                   "fn main() {\n"
                   "  p := Point { x: 1, y: 2 }\n"
                   "  t := (p.x, true)\n"
                   "  _ := get(&p) + t.0\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  CHECK(ir::verify_storage(*result.lowered->storage).is_ok());
}

TEST_CASE("Lower lowers control flow to verifiable blocks") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn f(b: bool) -> i32 {\n"
                   "  r := match b {\n"
                   "    true => 1,\n"
                   "    false => 0,\n"
                   "  }\n"
                   "  mut i := 0\n"
                   "  while i < r {\n"
                   "    i = i + 1\n"
                   "  }\n"
                   "  loop {\n"
                   "    if i <= 0 {\n"
                   "      break\n"
                   "    }\n"
                   "    i = i - 1\n"
                   "  }\n"
                   "  ret i\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  CHECK(ir::verify_storage(*result.lowered->storage).is_ok());
}

TEST_CASE("Lower lowers enums matches and question propagation") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "enum Shape { Circle(i32), Rect }\n"
                   "fn area(s: Shape) -> i32 {\n"
                   "  r := match s {\n"
                   "    Shape::Circle(x) => x,\n"
                   "    Shape::Rect => 0,\n"
                   "  }\n"
                   "  ret r\n"
                   "}\n"
                   "fn calc(o: Option<i32>) -> Option<i32> {\n"
                   "  v := o?\n"
                   "  ret Some(v + 1)\n"
                   "}\n"
                   "fn main() {\n"
                   "  a := area(Shape::Circle(3))\n"
                   "  o: Option<i32> := Some(7)\n"
                   "  y := o.unwrap()\n"
                   "  _ := a\n"
                   "  _ := y\n"
                   "  _ := calc(o)\n"
                   "}\n"
                   "enum Option<T> { Some(T), None }\n"
                   "impl<T> Option<T> {\n"
                   "  fn unwrap(self: Self) -> T {\n"
                   "    ret match self {\n"
                   "      Option::Some(v) => v,\n"
                   "      Option::None => panic(\"unreachable\"),\n"
                   "    }\n"
                   "  }\n"
                   "}\n"
                   "intrinsic fn panic(msg: str) -> !;\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  CHECK(ir::verify_storage(*result.lowered->storage).is_ok());
}

TEST_CASE("Lower emits verifiable LLVM IR") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn add(a: i32, b: i32) -> i32 {\n"
                   "  ret a + b\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := add(40, 2)\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_emit_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  CHECK(!llvm::verifyModule(*module));
}

TEST_CASE("Lowered panic names the site it was written at") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() {\n"
                   "  panic(\"boom\")\n"
                   "}\n"
                   "intrinsic fn panic(msg: str) -> !;\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_panic_site_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  const std::string text = codegen::llvm::emit_ir(*module);
  CHECK(text.find("main.al:2:3") != std::string::npos);
  CHECK(text.find("boom") != std::string::npos);
}

TEST_CASE("Lowered debug_assert expands under asserts and collapses off") {
  const std::string_view program =
      "fn main() -> i32 {\n"
      "  debug_assert(1 < 2, \"never\")\n"
      "  ret 0\n"
      "}\n"
      "intrinsic fn debug_assert(cond: bool, msg: str);\n";

  VirtualDir dir;
  write_all(dir, {{"main.al", program}});
  Fixture on;
  LowerCase expanded = lower_case(dir, "main.al", {"main.al"}, on);
  CHECK(expanded.ok);
  CHECK(expanded.lowered.has_value());
  if (!expanded.ok || !expanded.lowered.has_value()) {
    return;
  }
  usize expanded_instrs = 0;
  for (const ir::BlockIdx block :
       expanded.lowered->storage->functions()[ir::FunctionIdx(0)].blocks) {
    expanded_instrs += expanded.lowered->storage->blocks()[block].instrs.size();
  }

  VirtualDir off_dir;
  write_all(off_dir, {{"main.al", program}});
  Fixture collapsed;
  LowerCase collapsed_result =
      lower_case(off_dir, "main.al", {"main.al"}, collapsed, {}, false);
  CHECK(collapsed_result.ok);
  CHECK(collapsed_result.lowered.has_value());
  if (!collapsed_result.ok || !collapsed_result.lowered.has_value()) {
    return;
  }
  usize collapsed_instrs = 0;
  for (const ir::BlockIdx block :
       collapsed_result.lowered->storage->functions()[ir::FunctionIdx(0)]
           .blocks) {
    collapsed_instrs +=
        collapsed_result.lowered->storage->blocks()[block].instrs.size();
  }
  CHECK(expanded_instrs > collapsed_instrs);
  CHECK(collapsed_instrs > 0);
}

TEST_CASE("Lowered trap and position intrinsics name their call site") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() -> i32 {\n"
                   "  if line() == 4 {\n"
                   "    trap()\n"
                   "  }\n"
                   "  ret 0\n"
                   "}\n"
                   "intrinsic fn trap() -> !;\n"
                   "intrinsic fn line() -> usize;\n"}});
  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  bool saw_trap = false;
  for (const ir::InstructionIdx idx :
       result.lowered->storage->instrs().idx_range()) {
    if (result.lowered->storage->instrs()[idx].op == ir::Opcode::Unreachable) {
      saw_trap = true;
    }
  }
  CHECK(saw_trap);
}

TEST_CASE("Lower emits verifiable LLVM IR for print") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() {\n"
                   "  print(\"hi\")\n"
                   "}\n"},
                  {"io.al",
                   "pub intrinsic fn panic(msg: str) -> !;\n"
                   "\n"
                   "pub fn print(comp fmt: str, args: ..) {\n"
                   "  panic(\"must expand\")\n"
                   "}\n"}});

  Fixture f;
  LowerCase result =
      lower_case(dir, "main.al", {"main.al"}, f, {{"io", "io.al"}});
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_emit_print_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  CHECK(!llvm::verifyModule(*module));

  std::string ir_str;
  llvm::raw_string_ostream os(ir_str);
  module->print(os, nullptr);
}

#if !BUILD_FLAG(IS_OS_ASMJS)
TEST_CASE("Lower emits relocatable objects") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn add(a: i32, b: i32) -> i32 {\n"
                   "  ret a + b\n"
                   "}\n"
                   "fn main() {\n"
                   "  print(\"hi\")\n"
                   "  _ := add(40, 2)\n"
                   "}\n"},
                  {"io.al",
                   "pub intrinsic fn panic(msg: str) -> !;\n"
                   "\n"
                   "pub fn print(comp fmt: str, args: ..) {\n"
                   "  panic(\"must expand\")\n"
                   "}\n"}});

  Fixture f;
  LowerCase result =
      lower_case(dir, "main.al", {"main.al"}, f, {{"io", "io.al"}});
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_emit_object_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  CHECK(!llvm::verifyModule(*module));

  base::Result<std::vector<u8>, codegen::llvm::ObjectEmitError> emitted =
      codegen::llvm::emit_object(*module, host_target(),
                                 /*profiler=*/nullptr, opt::OptLevel::O3);
  CHECK(emitted.is_ok());
  if (emitted.is_err()) {
    return;
  }
  std::vector<u8> object = std::move(emitted).unwrap();
  CHECK(object.size() > 0);

  // Emission is target-independent, so non-host triples are covered here.
  const std::pair<std::string_view, std::string_view> triples[] = {
      {"x86_64-unknown-linux-gnu", "main_x64.o"},
      {"aarch64-unknown-linux-gnu", "main_a64.o"},
      {"riscv64-unknown-linux-gnu", "main_r64.o"},
  };
  for (const auto& [triple, name] : triples) {
    base::Result<std::vector<u8>, codegen::llvm::ObjectEmitError>
        triple_emitted = codegen::llvm::emit_object(
            *module,
            codegen::llvm::Target{std::string(triple), ir::PointerWidth::W64},
            /*profiler=*/nullptr, opt::OptLevel::O3);
    CHECK(triple_emitted.is_ok());
    if (triple_emitted.is_err()) {
      continue;
    }
    const std::vector<u8>& buf = std::move(triple_emitted).unwrap();
    CHECK(buf.size() > 0);
  }
}

TEST_CASE("Optimization promotes stack allocas") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() -> i32 {\n"
                   "  x := 40\n"
                   "  ret x + 2\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_optimize_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  CHECK(!llvm::verifyModule(*module));

  // The emitter spills every local; mem2reg in the optimized pipeline
  // is what promotes this one, so its absence says the pipeline ran.
  base::Result<void, codegen::llvm::ObjectEmitError> optimized =
      codegen::llvm::optimize_module(*module, host_target(), nullptr,
                                     opt::OptLevel::O2);
  CHECK(optimized.is_ok());
  CHECK(!llvm::verifyModule(*module));
  CHECK(codegen::llvm::emit_ir(*module).find("alloca") == std::string::npos);

  // Unknown triples fail the same way emission does.
  CHECK(codegen::llvm::optimize_module(
            *module,
            codegen::llvm::Target{"no-such-triple", ir::PointerWidth::W64},
            nullptr, opt::OptLevel::O2)
            .is_err());
}

TEST_CASE("Optimization records its passes when profiled") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() -> i32 {\n"
                   "  x := 40\n"
                   "  ret x + 2\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_optimize_profile_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();

  debug::Profiler profiler;
  profiler.start();
  CHECK(codegen::llvm::optimize_module(*module, host_target(), &profiler,
                                       opt::OptLevel::O2)
            .is_ok());
  profiler.stop();

  // The timer behind these events has to outlive the callbacks that fill
  // it; a timer scoped to the block that registers them is a dead stack
  // slot by the time a pass runs, which is what ASan catches here.
  bool saw_pass = false;
  for (const debug::ProfileEvent& event : profiler.copy_events()) {
    if (profiler.name(event.category) == "llvm-pass") {
      saw_pass = true;
      CHECK(!profiler.name(event.name).empty());
    }
  }
  CHECK(saw_pass);
}
#endif

TEST_CASE("Lower wraps all main forms in a C entry") {
  const std::string_view cases[] = {
      "fn main() {\n"
      "  print(\"hi\")\n"
      "}\n",
      "fn main() -> i32 {\n"
      "  ret 3\n"
      "}\n",
      "enum Result<T, E> { Ok(T), Err(E) }\n"
      "fn main() -> Result<(), i32> {\n"
      "  ret Result::Ok(if true {\n"
      "  } else {\n"
      "  })\n"
      "}\n",
  };
  for (const std::string_view source : cases) {
    VirtualDir dir;
    write_all(dir, {{"main.al", source},
                    {"io.al",
                     "pub intrinsic fn panic(msg: str) -> !;\n"
                     "\n"
                     "pub fn print(comp fmt: str, args: ..) {\n"
                     "  panic(\"must expand\")\n"
                     "}\n"}});

    Fixture f;
    LowerCase result =
        lower_case(dir, "main.al", {"main.al"}, f, {{"io", "io.al"}});
    CHECK(result.ok);
    CHECK(result.lowered.has_value());
    if (!result.ok || !result.lowered.has_value()) {
      continue;
    }
    llvm::LLVMContext context;
    std::unique_ptr<llvm::Module> module =
        std::make_unique<llvm::Module>("lower_entry_test", context);
    CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
    codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                         std::move(result.lowered->storage),
                                         &f.strings, host_target(), true);
    std::move(emitter).emit();
    CHECK(!llvm::verifyModule(*module));

    std::string ir_str;
    llvm::raw_string_ostream os(ir_str);
    module->print(os, nullptr);

    // The user entry is renamed; a C-ABI `main` adapts its return. A
    // Windows target has no C library to hand the entry its arguments,
    // so the wrapper is the kernel entry the runtime's command-line
    // parse answers.
    CHECK(ir_str.find(symbol::runtime_symbol("entry")) != std::string::npos);
    if (host_target().is_windows()) {
      CHECK(ir_str.find("void @_start()") != std::string::npos);
      CHECK(ir_str.find(symbol::runtime_symbol("sys::init_args")) !=
            std::string::npos);
    } else {
      CHECK(ir_str.find("define i32 @main(i32") != std::string::npos);
    }
  }
}

TEST_CASE("Lower warns on unreachable statements") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() {\n"
                   "  ret\n"
                   "  _ := 2\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(f.bag.warning_count() > 0);
}

TEST_CASE("Lower emits verifiable LLVM IR for control flow") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn f(b: bool) -> i32 {\n"
                   "  r := match b {\n"
                   "    true => 1,\n"
                   "    false => 0,\n"
                   "  }\n"
                   "  mut i := 0\n"
                   "  while i < r {\n"
                   "    i = i + 1\n"
                   "  }\n"
                   "  loop {\n"
                   "    if i <= 0 {\n"
                   "      break\n"
                   "    }\n"
                   "    i = i - 1\n"
                   "  }\n"
                   "  ret i\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_emit_control_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  CHECK(!llvm::verifyModule(*module));
}

TEST_CASE("Lower emits verifiable LLVM IR for enums and calls") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "enum Shape { Circle(i32), Rect }\n"
                   "fn area(s: Shape) -> i32 {\n"
                   "  r := match s {\n"
                   "    Shape::Circle(x) => x,\n"
                   "    Shape::Rect => 0,\n"
                   "  }\n"
                   "  ret r\n"
                   "}\n"
                   "fn calc(o: Option<i32>) -> Option<i32> {\n"
                   "  v := o?\n"
                   "  ret Some(v + 1)\n"
                   "}\n"
                   "fn main() {\n"
                   "  a := area(Shape::Circle(3))\n"
                   "  o: Option<i32> := Some(7)\n"
                   "  y := o.unwrap()\n"
                   "  _ := a\n"
                   "  _ := y\n"
                   "  _ := calc(o)\n"
                   "}\n"
                   "enum Option<T> { Some(T), None }\n"
                   "impl<T> Option<T> {\n"
                   "  fn unwrap(self: Self) -> T {\n"
                   "    ret match self {\n"
                   "      Option::Some(v) => v,\n"
                   "      Option::None => panic(\"unreachable\"),\n"
                   "    }\n"
                   "  }\n"
                   "}\n"
                   "intrinsic fn panic(msg: str) -> !;\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> module =
      std::make_unique<llvm::Module>("lower_emit_enum_test", context);
  CHECK(codegen::llvm::configure_target(*module, host_target()).is_ok());
  codegen::llvm::LlvmIrEmitter emitter(module.get(),
                                       std::move(result.lowered->storage),
                                       &f.strings, host_target(), true);
  std::move(emitter).emit();
  CHECK(!llvm::verifyModule(*module));
}

// A `match` or `if` whose every arm ends the path produces no value, so
// there is no join and no arm ever stored into the result slot. Reading
// that slot anyway emitted an instruction after the `ret` or
// `Unreachable` the last arm left behind, which is two terminators in one
// block and fails verification.
TEST_CASE("Lower answers an all-terminated match or if with never") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "enum Opt {\n"
                   "  Some(i32),\n"
                   "  None,\n"
                   "}\n"
                   "fn classify(o: Opt) -> i32 {\n"
                   "  match o {\n"
                   "    Opt::Some(v) => { ret v * 2 }\n"
                   "    Opt::None => { ret 0 - 1 }\n"
                   "  }\n"
                   "}\n"
                   "fn pick(x: i32) -> i32 {\n"
                   "  if x > 0 {\n"
                   "    ret 1\n"
                   "  } else {\n"
                   "    ret 0\n"
                   "  }\n"
                   "}\n"
                   "fn pick_let(o: Opt) -> i32 {\n"
                   "  if Opt::Some(v) := o {\n"
                   "    ret v\n"
                   "  } else {\n"
                   "    ret 0\n"
                   "  }\n"
                   "}\n"
                   "fn mixed(o: Opt) -> i32 {\n"
                   "  match o {\n"
                   "    Opt::Some(v) => { ret v }\n"
                   "    Opt::None => ret 0\n"
                   "  }\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := classify(Opt::Some(2))\n"
                   "  _ := pick(1)\n"
                   "  _ := pick_let(Opt::Some(3))\n"
                   "  _ := mixed(Opt::Some(4))\n"
                   "}\n"}});

  Fixture f;
  LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  CHECK(ir::verify_storage(*result.lowered->storage).is_ok());
}

// A package whose names outgrow the shared table is refused with a
TEST_CASE("Checked indexing and field access mark addresses inbounds") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "struct Pair {\n"
                   "  a: i32,\n"
                   "  b: i32,\n"
                   "}\n"
                   "fn main() -> i32 {\n"
                   "  arr := [10i32, 20i32, 30i32]\n"
                   "  p := Pair { a: 1, b: 2 }\n"
                   "  mut i := 1\n"
                   "  ret arr[i] + p.b\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(!f.bag.has_errors());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  // The checked index, the array literal's elements, and the field
  // projection each promise the address stays inside its object, which
  // is what the emitter turns into an inbounds GEP.
  usize inbounds = 0;
  for (const ir::Instruction& instr : result.lowered->storage->instrs()) {
    if (instr.op != ir::Opcode::GetElementPtr &&
        instr.op != ir::Opcode::ElemOffset) {
      continue;
    }
    if (instr.flags.inbounds) {
      ++inbounds;
    }
  }
  CHECK(inbounds >= 3);
}

TEST_CASE("A literal index inside the array's bounds needs no check") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn main() -> i32 {\n"
                   "  a := [1i32, 2i32]\n"
                   "  const i := 1\n"
                   "  ret a[1] + a[i]\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(!f.bag.has_errors());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  // Both indexes are compile-time values the array admits, so no
  // compare or panic path is emitted at all.
  usize branches = 0;
  usize inbounds = 0;
  for (const ir::Instruction& instr : result.lowered->storage->instrs()) {
    if (instr.op == ir::Opcode::CondBr) {
      ++branches;
    }
    if (instr.op == ir::Opcode::GetElementPtr && instr.flags.inbounds) {
      ++inbounds;
    }
  }
  CHECK(branches == 0);
  CHECK(inbounds >= 2);
}

// diagnostic: the interner answers with nothing so a caller that can
// report exhaustion does, rather than aborting.
TEST_CASE("Lowering reports a spent name table") {
  VirtualDir dir;
  std::string source = "fn sink(s: str) {}\nfn main() {\n";
  for (u32 i = 0; i < 64; ++i) {
    source += "  sink(\"m" + std::to_string(i) + "\")\n";
  }
  source += "}\n";
  write_all(dir, {{"main.al", source}});

  Fixture f{16};
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(!result.ok);
  CHECK(!result.lowered.has_value());
  CHECK(f.bag.has_errors());
  bool reported = false;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* const diag = f.bag.at(i);
    if (diag != nullptr &&
        diag->code ==
            diag::Code{diag::Stage::Lowering,
                       static_cast<u8>(DiagCode::NameTableExhausted)}) {
      reported = true;
    }
  }
  CHECK(reported);
}

// A package past the lowering's function budget is refused rather than
// left to exhaust memory, and the refusal names the declaration whose slot
// the table could not hold.
TEST_CASE("Lowering refuses a package past its function budget") {
  // Two slots and three declarations, so the table is full when the last
  // one asks for its slot.
  const std::string source =
      "fn g0() -> i32 {\n"
      "  ret 0\n"
      "}\n"
      "fn g1() -> i32 {\n"
      "  ret 1\n"
      "}\n"
      "fn main() {\n"
      "}\n";
  VirtualDir dir;
  write_all(dir, {{"main.al", source}});

  Fixture f{0, 2};
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(!result.ok);
  CHECK(!result.lowered.has_value());
  CHECK(f.bag.has_errors());
  bool reported = false;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* const diag = f.bag.at(i);
    if (diag != nullptr &&
        diag->code ==
            diag::Code{diag::Stage::Lowering,
                       static_cast<u8>(DiagCode::FunctionBudgetExhausted)}) {
      reported = true;
      const std::optional<diag::Span> primary = diag->primary_text_span();
      CHECK(primary.has_value());
      if (!primary.has_value()) {
        return;
      }
      CHECK(primary->offset == source.find("fn main"));
    }
  }
  CHECK(reported);
}

// An IR failure inside an inlined comp fn is reported at the expression
// that emitted the failing instruction, not at the outer call site.
TEST_CASE("Comp failure span points at the failing expression") {
  VirtualDir dir;
  const std::string source =
      "comp fn div(x: i32, y: i32) -> i32 {\n"
      "  ret x / y\n"
      "}\n"
      "fn main() -> i32 {\n"
      "  ret comp { div(10, 0) }\n"
      "}\n";
  write_all(dir, {{"main.al", source}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(!result.ok);
  bool reported = false;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* const diag = f.bag.at(i);
    if (diag != nullptr &&
        diag->code == diag::Code{diag::Stage::Lowering,
                                 static_cast<u8>(DiagCode::CompDivZero)}) {
      reported = true;
      const std::optional<diag::Span> primary = diag->primary_text_span();
      CHECK(primary.has_value());
      if (!primary.has_value()) {
        return;
      }
      CHECK(primary->offset == source.find("x / y"));
      CHECK(primary->length == 5);
    }
  }
  CHECK(reported);
}

// A compound reassign inside a comp block overflows the field's type:
// the diagnostic names the reassign, not the enclosing initializer.
TEST_CASE("Compound reassign overflow keeps its code and span") {
  VirtualDir dir;
  const std::string source =
      "struct S { x: u8 }\n"
      "comp fn bump() -> u8 {\n"
      "  ret comp {\n"
      "    mut s := S { x: 250u8 }\n"
      "    s.x += 10u8\n"
      "    s.x\n"
      "  }\n"
      "}\n"
      "fn main() {\n"
      "  const c := bump()\n"
      "  _ := c\n"
      "}\n";
  write_all(dir, {{"main.al", source}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(!result.ok);
  bool reported = false;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* const diag = f.bag.at(i);
    if (diag != nullptr &&
        diag->code == diag::Code{diag::Stage::Lowering,
                                 static_cast<u8>(DiagCode::CompOverflow)}) {
      reported = true;
      const std::optional<diag::Span> primary = diag->primary_text_span();
      CHECK(primary.has_value());
      if (!primary.has_value()) {
        return;
      }
      CHECK(primary->offset == source.find("s.x += 10u8"));
      CHECK(primary->length == 11);
    }
  }
  CHECK(reported);
}

// A constant expression the compiler evaluates overflows its type: the
// program is refused with the check's own code rather than a
// not-supported report.
TEST_CASE("Lowering reports an overflow in a constant") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "const N: i32 := 2147483647 + 1\n"
                   "fn main() -> i32 {\n"
                   "  ret N\n"
                   "}\n"}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(!result.ok);
  CHECK(f.bag.has_errors());
  bool reported = false;
  for (u32 i = 0; i < f.bag.size(); ++i) {
    const diag::Diagnostic* const diag = f.bag.at(i);
    if (diag != nullptr &&
        diag->code == diag::Code{diag::Stage::Lowering,
                                 static_cast<u8>(DiagCode::CompOverflow)}) {
      reported = true;
    }
  }
  CHECK(reported);
}

// A value of the never type ends the path where it stands. The
// constructs that consume it (`ret`, a binding, an argument, a
// condition) must not emit after the terminator, and the reserved
// blocks a divergent condition leaves behind still need terminators of
// their own.
TEST_CASE("Lowering ends a path at a diverging value") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "pub intrinsic fn panic(msg: str) -> !;\n"
                   "fn boom() -> ! {\n"
                   "  panic(\"b\")\n"
                   "}\n"
                   "fn take(x: i32) -> i32 {\n"
                   "  ret x\n"
                   "}\n"
                   "fn ret_case() -> i32 {\n"
                   "  ret boom()\n"
                   "}\n"
                   "fn bind_case() -> i32 {\n"
                   "  v := boom()\n"
                   "  ret v\n"
                   "}\n"
                   "fn arg_case() -> i32 {\n"
                   "  ret take(boom())\n"
                   "}\n"
                   "fn if_case(c: bool) -> i32 {\n"
                   "  if boom() {\n"
                   "    ret 1\n"
                   "  } else {\n"
                   "    ret 2\n"
                   "  }\n"
                   "}\n"
                   "fn while_case() -> i32 {\n"
                   "  while boom() {\n"
                   "  }\n"
                   "  ret 0\n"
                   "}\n"
                   "fn main() {\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  CHECK(ir::verify_storage(*result.lowered->storage).is_ok());
}

TEST_CASE("A generic body lowers once in its parametric form") {
  // The definition-site check's body is emitted once with `Param`
  // types and listed, while concrete instantiations keep their own
  // lowering. A call inside it to another generic item is
  // recorded, not resolved.
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn id<T>(x: T) -> T {\n"
                   "  ret x\n"
                   "}\n"
                   "fn twice<T>(x: T) -> T {\n"
                   "  ret id(x)\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := twice(1)\n"
                   "}\n"}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *result.lowered->storage;
  CHECK(ir::verify_storage(storage).is_ok());
  CHECK(storage.parametric_functions().size() == 2);

  bool saw_generic_call = false;
  for (const ir::FunctionIdx idx : storage.parametric_functions()) {
    const ir::FunctionMeta& meta = storage.functions()[idx].meta;
    bool mentions = storage.types()[meta.return_type].tag == ir::TypeTag::Param;
    for (const ir::TypeIdx param : meta.param_types) {
      mentions = mentions || storage.types()[param].tag == ir::TypeTag::Param;
    }
    CHECK(mentions);
    const ir::Function& body = storage.functions()[idx];
    for (const ir::BlockIdx block : body.blocks) {
      for (const ir::InstructionIdx iidx : storage.blocks()[block].instrs) {
        const ir::Instruction& instr = storage.instrs()[iidx];
        if (instr.op != ir::Opcode::Call || instr.operands.empty()) {
          continue;
        }
        const ir::Operand& head = storage.operands()[instr.operands.head()];
        if (!head.is<ir::ParametricCalleeIdx>()) {
          continue;
        }
        saw_generic_call = true;
        const ir::ParametricCallee& callee =
            storage.parametric_callees()[head.as_parametric_callee()];
        CHECK(callee.kind == ir::ParametricCalleeKind::Generic);
        CHECK(callee.args.size() == 1);
        CHECK(storage.types()[callee.args.head()].tag == ir::TypeTag::Param);
      }
    }
  }
  CHECK(saw_generic_call);
}

TEST_CASE("A generic item called per argument has one specialization each") {
  // The pass clones the definition-site body under the type arguments a
  // call resolved and points the call at the clone, memoized by
  // (item, arguments).
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn id<T>(x: T) -> T {\n"
                   "  ret x\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := id(1u8)\n"
                   "  _ := id(1u64)\n"
                   "}\n"}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *result.lowered->storage;
  CHECK(ir::verify_storage(storage).is_ok());
  // The definition-site body stays listed; the clones are the functions
  // the calls reach.
  CHECK(storage.parametric_functions().size() == 1);
  u32 clones = 0;
  bool saw_u8 = false;
  bool saw_u64 = false;
  for (const ir::FunctionIdx idx : storage.functions().idx_range()) {
    const ir::FunctionMeta& meta = storage.functions()[idx].meta;
    if (f.strings.get(meta.name) != "id" || meta.param_types.size() != 1) {
      continue;
    }
    const ir::TypeTag tag = storage.types()[meta.param_types[0]].tag;
    if (tag == ir::TypeTag::Param) {
      continue;
    }
    ++clones;
    saw_u8 = saw_u8 || tag == ir::TypeTag::U8;
    saw_u64 = saw_u64 || tag == ir::TypeTag::U64;
  }
  CHECK(clones == 2);
  CHECK(saw_u8);
  CHECK(saw_u64);
}

TEST_CASE("Specialization instructions record their instantiation path") {
  // Every instruction of a clone points at the chain the clone shares,
  // and every source instruction carries no trace. The chain holds the
  // call site that produced the clone; a clone's source is always the
  // parametric body, so the chain is one entry deep through this path
  // today, and the parent lookup exists for a future source that is
  // itself a clone.
  constexpr std::string_view BYTES =
      "fn id<T>(x: T) -> T {\n"
      "  ret x\n"
      "}\n"
      "fn main() {\n"
      "  _ := id(1u8)\n"
      "  _ := id(1u8)\n"
      "  _ := id(1u64)\n"
      "}\n";
  VirtualDir dir;
  write_all(dir, {{"main.al", BYTES}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const LoweredPackage& pkg = *result.lowered;
  const ir::Storage& storage = *pkg.storage;
  CHECK(ir::verify_storage(storage).is_ok());
  // The two u8 calls share one memoized clone; the u64 call owns
  // another. Source lowering pushed one trace row per instruction, so
  // the table is parallel with the spans.
  CHECK(pkg.instr_traces.size() == storage.instrs().size());
  CHECK(pkg.instr_spans.size() == pkg.instr_traces.size());
  CHECK(pkg.specialization_traces.size() == 2);

  const auto clone_of = [&](ir::TypeTag tag) -> ir::FunctionIdx {
    for (const ir::FunctionIdx idx : storage.functions().idx_range()) {
      const ir::FunctionMeta& meta = storage.functions()[idx].meta;
      if (f.strings.get(meta.name) != "id" || meta.param_types.size() != 1) {
        continue;
      }
      if (storage.types()[meta.param_types[0]].tag == tag) {
        return idx;
      }
    }
    return ir::FunctionIdx::invalid();
  };
  const ir::FunctionIdx u8_clone = clone_of(ir::TypeTag::U8);
  const ir::FunctionIdx u64_clone = clone_of(ir::TypeTag::U64);
  CHECK(u8_clone.is_valid());
  CHECK(u64_clone.is_valid());
  if (!u8_clone.is_valid() || !u64_clone.is_valid()) {
    return;
  }

  // Each clone's instructions name one shared chain, and the chain
  // spells the call site that produced it. The two u8 calls sit at
  // different spans; the memoized clone keeps the first.
  std::optional<u32> u8_trace;
  for (const ir::BlockIdx block : storage.functions()[u8_clone].blocks) {
    for (const ir::InstructionIdx iidx : storage.blocks()[block].instrs) {
      const u32 trace = pkg.instr_traces[iidx.idx];
      CHECK(trace != LoweredPackage::NO_SPECIALIZATION_TRACE);
      if (trace == LoweredPackage::NO_SPECIALIZATION_TRACE) {
        continue;
      }
      if (!u8_trace.has_value()) {
        u8_trace = trace;
      }
      CHECK(trace == *u8_trace);
    }
  }
  CHECK(u8_trace.has_value());
  if (u8_trace.has_value()) {
    const std::vector<diag::Span>& chain = pkg.specialization_traces[*u8_trace];
    CHECK(chain.size() == 1);
    if (chain.size() == 1) {
      // The chain names the first call's span, whatever id the source
      // manager gave the file: the bytes under it read the call.
      const std::optional<std::string_view> bytes =
          f.sources.bytes(chain[0].file);
      CHECK(bytes.has_value());
      if (bytes.has_value()) {
        CHECK(chain[0].offset + chain[0].length <= bytes->size());
        const std::string_view text =
            bytes->substr(chain[0].offset, chain[0].length);
        CHECK(text.find("id(1u8)") != std::string_view::npos);
        CHECK(chain[0].offset < BYTES.find("id(1u64)"));
      }
    }
  }

  std::optional<u32> u64_trace;
  for (const ir::BlockIdx block : storage.functions()[u64_clone].blocks) {
    for (const ir::InstructionIdx iidx : storage.blocks()[block].instrs) {
      const u32 trace = pkg.instr_traces[iidx.idx];
      CHECK(trace != LoweredPackage::NO_SPECIALIZATION_TRACE);
      if (u64_trace.has_value()) {
        CHECK(trace == *u64_trace);
      } else {
        u64_trace = trace;
      }
    }
  }
  CHECK(u64_trace.has_value());
  if (u8_trace.has_value() && u64_trace.has_value()) {
    CHECK(*u8_trace != *u64_trace);
  }

  // `main`'s own instructions lowered from source: no trace row.
  for (const ir::FunctionIdx idx : storage.functions().idx_range()) {
    const ir::FunctionMeta& meta = storage.functions()[idx].meta;
    if (f.strings.get(meta.name) != "main") {
      continue;
    }
    for (const ir::BlockIdx block : storage.functions()[idx].blocks) {
      for (const ir::InstructionIdx iidx : storage.blocks()[block].instrs) {
        CHECK(pkg.instr_traces[iidx.idx] ==
              LoweredPackage::NO_SPECIALIZATION_TRACE);
      }
    }
  }
}

TEST_CASE("A parametric body records the dispatch it waits on") {
  // A method a parameter's bound declares: the body cannot name the
  // implementation, so it records the spec and the method by their
  // names, and the specialization resolves them for the concrete type
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "spec Mark {\n"
                   "  fn mark(self: &Self) -> i32;\n"
                   "}\n"
                   "struct Point {\n"
                   "  x: i32,\n"
                   "}\n"
                   "impl Mark for Point {\n"
                   "  fn mark(self: &Self) -> i32 {\n"
                   "    ret self.x\n"
                   "  }\n"
                   "}\n"
                   "fn marked<T: Mark>(x: T) -> i32 {\n"
                   "  ret x.mark()\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := marked(Point { x: 1 })\n"
                   "}\n"}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *result.lowered->storage;
  CHECK(ir::verify_storage(storage).is_ok());
  CHECK(storage.parametric_functions().size() == 1);
  if (storage.parametric_functions().size() != 1) {
    return;
  }
  bool saw_dispatch = false;
  const ir::Function& body =
      storage.functions()[storage.parametric_functions().front()];
  for (const ir::BlockIdx block : body.blocks) {
    for (const ir::InstructionIdx iidx : storage.blocks()[block].instrs) {
      const ir::Instruction& instr = storage.instrs()[iidx];
      if (instr.op != ir::Opcode::Call || instr.operands.empty()) {
        continue;
      }
      const ir::Operand& head = storage.operands()[instr.operands.head()];
      if (!head.is<ir::ParametricCalleeIdx>()) {
        continue;
      }
      const ir::ParametricCallee& callee =
          storage.parametric_callees()[head.as_parametric_callee()];
      CHECK(callee.kind == ir::ParametricCalleeKind::Dispatch);
      CHECK(callee.spec != str::INVALID_STRING_POOL_ID);
      CHECK(callee.method != str::INVALID_STRING_POOL_ID);
      // The receiver is the dispatch's one argument.
      CHECK(callee.args.size() == 1);
      CHECK(storage.types()[callee.args.head()].tag == ir::TypeTag::Param);
      saw_dispatch = true;
    }
  }
  CHECK(saw_dispatch);
}

TEST_CASE("The specialization resolves a dispatch to a generic impl") {
  // A generic impl registers no row until a call names it, and its
  // method was checked once: the pass reaches the declaration through
  // the checked-impl table and clones the method under the receiver's
  // arguments.
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "spec Mark {\n"
                   "  fn mark(self: &Self) -> i32;\n"
                   "}\n"
                   "struct Wrap<T> {\n"
                   "  v: T,\n"
                   "}\n"
                   "impl<T: Mark> Mark for Wrap<T> {\n"
                   "  fn mark(self: &Self) -> i32 {\n"
                   "    ret self.v.mark()\n"
                   "  }\n"
                   "}\n"
                   "struct Point {\n"
                   "  x: i32,\n"
                   "}\n"
                   "impl Mark for Point {\n"
                   "  fn mark(self: &Self) -> i32 {\n"
                   "    ret self.x\n"
                   "  }\n"
                   "}\n"
                   "fn call_mark<T: Mark>(x: T) -> i32 {\n"
                   "  ret x.mark()\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := call_mark(Wrap::<Point> { v: Point { x: 1 } })\n"
                   "}\n"}});

  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *result.lowered->storage;
  CHECK(ir::verify_storage(storage).is_ok());
  // The receiver's clone reaches the declaration's method item as a
  // concrete function.
  bool saw_concrete = false;
  for (const ir::FunctionIdx idx : storage.functions().idx_range()) {
    const ir::FunctionMeta& meta = storage.functions()[idx].meta;
    if (f.strings.get(meta.name) != "mark") {
      continue;
    }
    bool mentions = storage.types()[meta.return_type].tag == ir::TypeTag::Param;
    for (const ir::TypeIdx param : meta.param_types) {
      mentions = mentions || storage.types()[param].tag == ir::TypeTag::Param;
    }
    saw_concrete = saw_concrete || !mentions;
  }
  CHECK(saw_concrete);
}

TEST_CASE("Lower records named locals and function declarations") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "fn add(a: i32, b: i32) -> i32 {\n"
                   "  x := a + b\n"
                   "  ret x\n"
                   "}\n"
                   "fn main() -> i32 {\n"
                   "  ret add(40, 2)\n"
                   "}\n"}});
  Fixture f;
  const LowerCase result = lower_case(dir, "main.al", {"main.al"}, f);
  CHECK(result.ok);
  CHECK(result.lowered.has_value());
  if (!result.ok || !result.lowered.has_value()) {
    return;
  }
  const LoweredPackage& lowered = *result.lowered;
  bool saw_param = false;
  bool saw_local = false;
  for (const LoweredPackage::DebugVar& var : lowered.debug_vars) {
    CHECK(var.decl.file != source::UNKNOWN_FILE);
    CHECK(var.addr.is_valid());
    if (var.name == "a" || var.name == "b") {
      saw_param = saw_param || var.is_param;
    }
    if (var.name == "x") {
      saw_local = !var.is_param;
    }
  }
  CHECK(saw_param);
  CHECK(saw_local);
  const ir::Storage& storage = *lowered.storage;
  bool saw_decl = false;
  for (const ir::FunctionIdx idx : storage.functions().idx_range()) {
    if (f.strings.get(storage.functions()[idx].meta.name) != "add") {
      continue;
    }
    if (idx.idx < lowered.func_spans.size()) {
      saw_decl = lowered.func_spans[idx.idx].file != source::UNKNOWN_FILE;
    }
  }
  CHECK(saw_decl);
}

}  // namespace lowering
