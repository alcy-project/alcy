// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <optional>
#include <span>
#include <string>
#include <utility>

#include "analyzer/resolve.h"
#include "codegen/target.h"
#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "ir/type.h"
#include "opt/options.h"
#include "path/path.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/emit_mode.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pipeline/spawn.h"
#include "pipeline/std_select.h"
#include "pipeline/std_stage.h"
#include "source/source.h"
#include "symbol/mangle.h"

namespace pipeline {

#if !BUILD_FLAG(IS_OS_ASMJS)
TEST_CASE("Pipeline stages the standard library prelude") {
  PipelineContext ctx{i18n::Language::EnUs};
  const std::span<const analyzer::ModuleInput> inputs =
      std_prelude(ctx, pipeline::full_std_selection());
  CHECK(!ctx.bag.has_errors());
  CHECK(!inputs.empty());
  if (inputs.empty()) {
    return;
  }
  // One entry module per package of the `alcy/std` project, named by its
  // path within the project.
  CHECK(inputs[0].name == "core/prelude.al");
  CHECK(inputs[0].id != source::UNKNOWN_FILE);
  for (const analyzer::ModuleInput& input : inputs) {
    CHECK(input.id != source::UNKNOWN_FILE);
  }
}
TEST_CASE("Pipeline build produces object file") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("pipeline_build_object_test_");
  const bool setup =
      dir.write_file("main.al", "fn main() {\n  print(\"hi\")\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }

  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.path());
  CHECK(root.is_ok());
  if (!root.is_ok()) {
    return;
  }

  const std::string obj_path = std::string(dir.path()) + "/main.o";
  auto res = pipeline::build_single_file(
      ctx, dir.join("main.al"), obj_path, BuildPlan{},
      pipeline::EmitMode::Object, pipeline::full_std_selection());
  CHECK(res.is_ok());
}

TEST_CASE("A file built alone reports one finding per problem") {
  // The checker names a place once per instruction that reads it, so one
  // borrow conflict arrives once per reading instruction. A package build
  // and a check collapse those repeats; a single-file build used to hand
  // every one of them to the reader.
  io::TempDir dir = io::TempDir::create_unique("pipeline_build_repeat_test_");
  const bool setup = dir.write_file("main.al",
                                    "fn main() -> i32 {\n"
                                    "  mut v := Vec::<i32>::new()\n"
                                    "  v.push(1)\n"
                                    "  s := v.as_mut_slice()\n"
                                    "  mut k := 0\n"
                                    "  while k < 64 {\n"
                                    "    v.push(2)\n"
                                    "    k = k + 1\n"
                                    "  }\n"
                                    "  s[0] = 9\n"
                                    "  println(\"{}\", v.len())\n"
                                    "  ret 0\n"
                                    "}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }

  PipelineContext ctx{i18n::Language::EnUs};
  const std::string obj_path = std::string(dir.path()) + "/main.o";
  auto res = pipeline::build_single_file(
      ctx, dir.join("main.al"), obj_path, BuildPlan{},
      pipeline::EmitMode::Object, pipeline::full_std_selection());
  CHECK(res.is_err());
  u32 conflicts = 0;
  ctx.bag.for_each([&](const diag::Diagnostic& diagnostic) {
    conflicts += diagnostic.message == "Conflicting borrows of `v`" ? 1 : 0;
  });
  CHECK(conflicts == 1);
}

TEST_CASE("Pipeline build produces executable") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("pipeline_build_exe_test_");
  const bool setup =
      dir.write_file("main.al", "fn main() -> i32 {\n  ret 3\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }

  PipelineContext ctx{i18n::Language::EnUs};
  const std::string exe_path = std::string(dir.path()) + "/main_exe";
  auto res = pipeline::build_single_file(
      ctx, dir.join("main.al"), exe_path, BuildPlan{},
      pipeline::EmitMode::Executable, pipeline::full_std_selection());
  CHECK(res.is_ok());
}

TEST_CASE("Pipeline release build produces a working executable") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("pipeline_build_release_test_");
  const bool setup =
      dir.write_file("main.al", "fn main() -> i32 {\n  ret 3\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }

  PipelineContext ctx{i18n::Language::EnUs};
  const std::string exe_path = std::string(dir.path()) + "/main_exe" +
                               std::string(path::executable_suffix());
  auto res = pipeline::build_single_file(
      ctx, dir.join("main.al"), exe_path,
      BuildPlan{
          .profile = BuildProfile{.opt_level = opt::OptLevel::O2,
                                  .optimizations = opt::default_options(true)},
          .link = LinkOptions{}},

      pipeline::EmitMode::Executable, pipeline::full_std_selection());
  CHECK(res.is_ok());
  if (res.is_err()) {
    return;
  }
  // Release runs the optimized pipeline; the binary must still exit 3.
  base::Result<SpawnOutcome, SpawnError> ran = run_command({exe_path});
  CHECK(ran.is_ok());
  if (ran.is_ok()) {
    CHECK(std::move(ran).unwrap().code == 3);
  }
}

// The emitter spills every local, so an unoptimized module has an alloca
// per one and the optimized pipeline's mem2reg promotes them. That makes the
// program's spills the difference between the flag reaching the IR and
// the flag reaching only the object file, which is how a release build
// once produced byte-identical IR either way. A release build's own
// symbols are internal, so the optimized pipeline also inlines the program into
// the entry and drops what nothing calls.
TEST_CASE("Release optimizes the textual IR, not only the object") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  io::TempDir dir = io::TempDir::create_unique("pipeline_ir_optimize_");
  const std::string source =
      "fn add(a: i32, b: i32) -> i32 {\n  ret a + b\n}\n"
      "fn main() -> i32 {\n  _ := add(1i32, 2i32)\n  ret 0\n}\n";
  const bool setup = dir.write_file("main.al", source);
  CHECK(setup);
  if (!setup) {
    return;
  }

  // The entry shape the pipeline spells is the target's own, so the case
  // pins two of them and runs on every host: a hosted `main` that takes
  // the C arguments and returns to the caller, and a Windows kernel entry
  // that initializes the runtime's argument table and exits through the
  // kernel rather than returning.
  struct Case {
    codegen::Target target;
    const char* plain_entry;
    const char* released_entry;
    // The runtime symbol the kernel entry calls before the body, or empty
    // for a hosted entry that returns to the C caller.
    std::string released_init;
  };
  const Case cases[] = {
      {codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64},
       "define i32 @main",
       "define noundef i32 @main(i32",
       {}},
      {codegen::Target{"x86_64-pc-windows-msvc", ir::PointerWidth::W64},
       "define void @_start()", "define void @_start()",
       symbol::runtime_symbol("sys::init_args")},
  };

  for (const Case& test : cases) {
    io::TempDir outputs = io::TempDir::create_unique("pipeline_ir_out_");
    const std::string plain = outputs.join("plain.ll");
    const std::string released = outputs.join("released.ll");

    for (const auto& [level, path] : {std::pair{opt::OptLevel::O0, plain},
                                      std::pair{opt::OptLevel::O2, released}}) {
      PipelineContext ctx{i18n::Language::EnUs};
      ctx.target = test.target;
      base::Result<std::string, diag::Reported> built = build_single_file(
          ctx, dir.join("main.al"), path,
          BuildPlan{
              .profile = BuildProfile{.opt_level = level,
                                      .optimizations = opt::default_options(
                                          level != opt::OptLevel::O0)},
              .link = LinkOptions{}},

          pipeline::EmitMode::LlvmIr, pipeline::full_std_selection());
      CHECK(built.is_ok());
    }

    const std::string plain_ir = io::read_file(plain);
    const std::string released_ir = io::read_file(released);

    // Plain LLVM-IR should be like:
    // define i32 @_A1f.3add(i32 %0, i32 %1) local_unnamed_addr #1 {
    //   %3 = add i32 %1, %0
    //   ret i32 %3
    // }
    // // or:
    // define i32 @_A1f.3add(i32 %0, i32 %1) {
    //   %3 = alloca i32, align 4
    //   store i32 %0, ptr %3, align 4
    //   %4 = load i32, ptr %3, align 4
    //   %5 = alloca i32, align 4
    //   store i32 %4, ptr %5, align 4
    //   %6 = alloca i32, align 4
    //   store i32 %1, ptr %6, align 4
    //   %7 = load i32, ptr %6, align 4
    //   %8 = alloca i32, align 4
    //   store i32 %7, ptr %8, align 4
    //   %9 = load i32, ptr %5, align 4
    //   %10 = load i32, ptr %8, align 4
    //   %11 = add i32 %9, %10
    //   ret i32 %11
    // }
    //
    // define i32 @main() {
    //   %1 = call i32 @_A1f.3add(i32 1, i32 2)
    //   ret i32 0
    // }

    // Release LLVM-IR should be like:
    // define noundef i32 @main() local_unnamed_addr #0 {
    //   ret i32 0
    // }

    CHECK(!plain_ir.empty());
    CHECK(!released_ir.empty());

    CHECK(plain_ir.find(test.plain_entry) != std::string::npos);
    CHECK(plain_ir.find("ret i32 0") != std::string::npos);
    // A binary's own symbols are internal, so the optimized pipeline inlines
    // the whole program into the entry and drops what nothing calls: one
    // definition remains.
    CHECK(released_ir.find(test.released_entry) != std::string::npos);
    if (test.released_init.empty()) {
      // A hosted entry returns to the C caller with the program's answer.
      CHECK(released_ir.find("ret i32 0") != std::string::npos);
    } else {
      // The kernel entry initializes the runtime's argument table, then
      // exits through the kernel rather than returning.
      CHECK(released_ir.find(test.released_init) != std::string::npos);
    }

    CHECK(plain_ir.find("call i32 @_A1f.3add(") != std::string::npos);
    CHECK(released_ir.find("_A1f.3add") == std::string::npos);
    CHECK(plain_ir.find("i32 1, i32 2") != std::string::npos);

    CHECK(plain_ir != released_ir);
  }
}

TEST_CASE("A build creates the directory its output names") {
#if !ALCY_BACKEND_LLVM
  // The direct backend writes a module, not the object, IR, or
  // executable this case builds; its own project covers what it writes.
  return;
#endif
  // The linker creates no directories of its own, so `build -o out/app`
  // used to fail where the same -o for an object worked. The output's
  // parent is made once, before the mode is acted on.
  io::TempDir dir = io::TempDir::create_unique("pipeline_nested_output_");
  const std::string target = dir.join("a/b/c/app");
  const std::string out = target.substr(0, target.find_last_of('/')) + "/app";
  const bool setup =
      dir.write_file("main.al", "fn main() -> i32 {\n  ret 0\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<std::string, diag::Reported> built = build_single_file(
      ctx, dir.join("main.al"), out, BuildPlan{},
      pipeline::EmitMode::Executable, pipeline::full_std_selection());
  CHECK(built.is_ok());
  CHECK(io::is_file(out));
}

TEST_CASE("Pipeline build reports an unwritable object path") {
  io::TempDir dir = io::TempDir::create_unique("pipeline_build_bad_output_");
  const bool setup = dir.write_file("main.al", "fn main() {\n}\n") &&
                     dir.write_file("blocker", "not a directory\n");
  CHECK(setup);
  if (!setup) {
    return;
  }

  PipelineContext ctx{i18n::Language::EnUs};
  // A regular file blocks directory creation, so neither creating the
  // parent nor writing the object can succeed.
  const std::string bad_path = std::string(dir.path()) + "/blocker/main.o";
  auto res = pipeline::build_single_file(
      ctx, dir.join("main.al"), bad_path, BuildPlan{},
      pipeline::EmitMode::Object, pipeline::full_std_selection());
  CHECK(res.is_err());
  CHECK(ctx.bag.has_errors());
}
#endif

}  // namespace pipeline
