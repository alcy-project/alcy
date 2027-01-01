// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/emit_mode.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/target.h"
#include "config/build_config.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/render.h"
#include "diag/stage.h"
#include "doctest/doctest.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "ir/type.h"
#include "path/path.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/diag_code.h"
#include "pipeline/link_options.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"
#include "pipeline/std_select.h"
#include "pkg/profile.h"
#include "source/source.h"
#include "tests/util/test_util.h"

namespace pipeline {

namespace {

// The extension each mode's output gets, and the first bytes that say what
// the file is. An object is a relocatable in the platform's format; the IR
// is text starting with LLVM's module id line.
std::string read_file(const std::string& path) {
  const std::optional<std::string> text = io::read_file(path);
  return text.value_or(std::string{});
}

constexpr std::string_view PROGRAM =
    "fn main() -> i32 {\n"
    "  print(\"hi\")\n"
    "  ret 0\n"
    "}\n";

// Every case here measures an output kind only the LLVM backend writes:
// an object, textual IR, or bitcode. The host's default backend -- the
// direct wasm one under Emscripten -- does not write them, so the
// contexts name this instead of taking the default.
constexpr codegen::Backend LLVM_BACKEND = codegen::Backend::Llvm;

}  // namespace

// An object needs a target machine, and the wasm build has none linked in,
// so the object half of these cases is compiled out there. The IR half is
// not: printing a module needs no backend, which is the property that makes
// it the one output available before a target is chosen.
#if !BUILD_FLAG(IS_OS_ASMJS)

// The names the platform's object format gives its DWARF sections: ELF
// and COFF prefix a dot, Mach-O an underscore pair inside the __DWARF
// segment.
#if BUILD_FLAG(IS_OS_APPLE)
constexpr std::string_view DEBUG_LINE_SECTION = "__debug_line";
constexpr std::string_view DEBUG_INFO_SECTION = "__debug_info";
#else
constexpr std::string_view DEBUG_LINE_SECTION = ".debug_line";
constexpr std::string_view DEBUG_INFO_SECTION = ".debug_info";
#endif

TEST_CASE("A build writes an object where it was asked for one") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_object_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));

  // The extension is a default, not a switch: an object called `out.bin` is
  // still what was asked for.
  const std::string object_path = dir.join("out.bin");
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, source, object_path, BuildPlan{},
                          EmitMode::Object, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  const std::string object = read_file(object_path);
  // Object magic: a relocatable, not a script we happened to write.
  CHECK(tests::is_object_bytes(object));
}

TEST_CASE("A debug-info build's object carries line tables") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_debug_line_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  const std::string object_path = dir.join("out.o");
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built = build_single_file(
        ctx, source, object_path,
        BuildPlan{
            .profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Line,
                                    .debug_info_explicit = true},
            .link = LinkOptions{}},
        EmitMode::Object, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  const std::string object = read_file(object_path);
  CHECK(object.find(DEBUG_LINE_SECTION) != std::string::npos);
  CHECK(object.find(DEBUG_INFO_SECTION) != std::string::npos);

  // The same build without the level carries neither section.
  const std::string plain_path = dir.join("plain.o");
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, source, plain_path, BuildPlan{},
                          EmitMode::Object, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  CHECK(read_file(plain_path).find(DEBUG_LINE_SECTION) == std::string::npos);
}

TEST_CASE("A full debug build scopes a binding to its block") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_debug_scope_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al",
                       "fn main() -> i32 {\n"
                       "  mut x := 1\n"
                       "  {\n"
                       "    y := x\n"
                       "    x = 2\n"
                       "  }\n"
                       "  ret x\n"
                       "}\n"));
  const std::string ir_path = dir.join("out.ll");
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built = build_single_file(
        ctx, source, ir_path,
        BuildPlan{
            .profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Full,
                                    .debug_info_explicit = true},
            .link = LinkOptions{}},
        EmitMode::LlvmIr, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  const std::string ir = read_file(ir_path);
  // The inner binding lives in a lexical block hung off the
  // subprogram; the outer one stays at the function scope.
  CHECK(ir.find("distinct !DILexicalBlock(scope: !") != std::string::npos);
  CHECK(ir.find("!DILocalVariable(name: \"y\", scope: !") != std::string::npos);
}

TEST_CASE("A split-dwarf build writes a skeleton CU and a dwo file") {
  io::TempDir dir = io::TempDir::create_unique("alcy_split_dwarf_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  const std::string object_path = dir.join("out.o");
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = LLVM_BACKEND;
  ctx.split_dwarf = true;
  // The side file is the ELF and COFF object formats' own: the case
  // names the format it asks for rather than the host's, so the same
  // skeleton and dwo answer on every machine the suite runs on.
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  base::Result<std::string, diag::Reported> built = build_single_file(
      ctx, source, object_path,
      BuildPlan{.profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Full,
                                        .debug_info_explicit = true},
                .link = LinkOptions{}},
      EmitMode::Object, pipeline::full_std_selection());
  CHECK(built.is_ok());
  const std::string object = read_file(object_path);
  // The skeleton CU names the side file after the artifact.
  CHECK(object.find("out.o.dwo") != std::string::npos);
  const std::string dwo = read_file(object_path + ".dwo");
  CHECK(dwo.find(".debug_info.dwo") != std::string::npos);
}

TEST_CASE("A split-dwarf build a format cannot carry is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_split_dwarf_refused_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = LLVM_BACKEND;
  ctx.split_dwarf = true;
  // A Mach-O object carries its DWARF the dSYM way and has no side
  // file to name: the refusal names the format before the emitter
  // reaches the question.
  ctx.target = codegen::Target{"x86_64-apple-darwin", ir::PointerWidth::W64};
  base::Result<std::string, diag::Reported> refused = build_single_file(
      ctx, source, dir.join("out.o"),
      BuildPlan{.profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Full,
                                        .debug_info_explicit = true},
                .link = LinkOptions{}},
      EmitMode::Object, pipeline::full_std_selection());
  CHECK(refused.is_err());
  CHECK(tests::has_message(
      ctx.bag,
      "--split-dwarf needs the llvm backend, debug-info=full, and an "
      "object format that carries the side file"));
}

TEST_CASE("A direct full debug build scopes a binding to its block") {
  io::TempDir dir = io::TempDir::create_unique("alcy_direct_scope_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al",
                       "fn main() -> i32 {\n"
                       "  mut x := 1\n"
                       "  {\n"
                       "    y := x\n"
                       "    x = 2\n"
                       "  }\n"
                       "  ret x\n"
                       "}\n"));
  const std::string object_path = dir.join("out.o");
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  base::Result<std::string, diag::Reported> built = build_single_file(
      ctx, source, object_path,
      BuildPlan{.profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Full,
                                        .debug_info_explicit = true},
                .link = LinkOptions{}},
      EmitMode::Object, pipeline::full_std_selection());
  CHECK(built.is_ok());
  const std::string object = read_file(object_path);
  // A block DIE opens with the abbreviation code the encoder gives
  // the lexical block, then the DWARF 5 tag byte.
  const bool has_block = object.find("\x14\x0b") != std::string::npos;
  CHECK(has_block);
}

TEST_CASE("A full debug build's IR carries types and variables") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_debug_full_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al",
                       "struct Point { x: i32, y: i32 }\n"
                       "fn main() -> i32 {\n"
                       "  pt := Point { x: 3, y: 4 }\n"
                       "  ret pt.x + pt.y\n"
                       "}\n"));
  const std::string ir_path = dir.join("out.ll");
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built = build_single_file(
        ctx, source, ir_path,
        BuildPlan{
            .profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Full,
                                    .debug_info_explicit = true},
            .link = LinkOptions{}},
        EmitMode::LlvmIr, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  const std::string ir = read_file(ir_path);
  CHECK(
      ir.find("!DICompositeType(tag: DW_TAG_structure_type, name: \"Point\"") !=
      std::string::npos);
  CHECK(ir.find("!DILocalVariable(name: \"pt\"") != std::string::npos);
  CHECK(ir.find("!DILocalVariable(name: \"x\"") == std::string::npos);
}

TEST_CASE("A direct debug-info build's object carries line tables") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_direct_debug_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  const std::string object_path = dir.join("out.o");
  base::Result<std::string, diag::Reported> built = build_single_file(
      ctx, source, object_path,
      BuildPlan{.profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Line,
                                        .debug_info_explicit = true},
                .link = LinkOptions{}},
      EmitMode::Object, pipeline::full_std_selection());
  CHECK(built.is_ok());
  CHECK(read_file(object_path).find(".debug_line") != std::string::npos);
}

TEST_CASE("A sanitized build's object carries the address checks") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_sanitize_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  const std::string object_path = dir.join("out.o");
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = LLVM_BACKEND;
  base::Result<std::string, diag::Reported> built = build_single_file(
      ctx, source, object_path,
      BuildPlan{.profile = BuildProfile{.sanitize = pkg::SanitizeAddress},
                .link = LinkOptions{}},
      EmitMode::Object, pipeline::full_std_selection());
  CHECK(built.is_ok());
  // The instrumented definitions call the checks, and the module
  // constructor registers the globals: either lands as a symbol the
  // object needs resolved at the link.
  const std::string object = read_file(object_path);
  CHECK(object.find("__asan") != std::string::npos);
}

TEST_CASE("A sanitizer the backend cannot carry is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_sanitize_refused_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  // The refusal under test is the sanitizer's, not the target's: the
  // direct backend carries objects for Linux alone, so a host whose
  // own target it does not write would refuse one check earlier.
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  base::Result<std::string, diag::Reported> refused = build_single_file(
      ctx, source, dir.join("out.o"),
      BuildPlan{.profile = BuildProfile{.sanitize = pkg::SanitizeAddress},
                .link = LinkOptions{}},
      EmitMode::Object, pipeline::full_std_selection());
  CHECK(refused.is_err());
  CHECK(tests::has_message(
      ctx.bag,
      "The `direct` backend cannot carry --sanitize; use the llvm "
      "backend on a native target"));
}

TEST_CASE("An explicit debug level a backend cannot carry is refused") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_debug_refused_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  // An assembly output carries no debug sections, so the explicit
  // `full` request is the refusal.
  ctx.target =
      codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64};
  base::Result<std::string, diag::Reported> refused = build_single_file(
      ctx, source, dir.join("out.o"),
      BuildPlan{.profile = BuildProfile{.debug_info = pkg::DebugInfoLevel::Full,
                                        .debug_info_explicit = true},
                .link = LinkOptions{}},
      EmitMode::Asm, pipeline::full_std_selection());
  CHECK(refused.is_err());
  CHECK(tests::has_message(
      ctx.bag,
      "The `direct` backend cannot carry `full` debug information for "
      "this output"));
}
#endif  // !BUILD_FLAG(IS_OS_ASMJS

TEST_CASE("A build writes the module as textual IR") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_ir_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));

  const std::string ir_path = dir.join(path::DEFAULT_OUT_DIR);
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, source, ir_path, BuildPlan{}, EmitMode::LlvmIr,
                          pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  const std::string ir = read_file(ir_path);
  CHECK(!ir.empty());
  // The one property that makes textual IR worth having: it is readable,
  // and it names what the program contains.
  CHECK(ir.find("define") != std::string::npos);
  CHECK(ir.find("hi") != std::string::npos);
  CHECK(ir.find("ModuleID = 'main'") != std::string::npos);
}

TEST_CASE("A build writes the module as bitcode") {
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_bc_test_");
  const std::string source = dir.join("main.al");
  CHECK(dir.write_file("main.al", PROGRAM));

  // A named output keeps its own extension, so the bytes are the only
  // thing left that says what was written.
  const std::string bitcode_path = dir.join("out.bin");
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built = build_single_file(
        ctx, source, bitcode_path, BuildPlan{}, EmitMode::LlvmBitcode,
        pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  CHECK(tests::is_bitcode_bytes(read_file(bitcode_path)));
}

TEST_CASE("The default extension follows the mode") {
  // No output named: the source's extension is replaced by the mode's.
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_suffix_test_");
  CHECK(dir.write_file("main.al", PROGRAM));

  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, dir.join("main.al"), "", BuildPlan{},
                          EmitMode::LlvmIr, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  CHECK(io::is_file(dir.join("main.ll")));
  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built = build_single_file(
        ctx, dir.join("main.al"), "", BuildPlan{}, EmitMode::LlvmBitcode,
        pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  CHECK(io::is_file(dir.join("main.bc")));
#if !BUILD_FLAG(IS_OS_ASMJS)
  CHECK(!io::is_file(dir.join("main.o")));

  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, dir.join("main.al"), "", BuildPlan{},
                          EmitMode::Object, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  CHECK(io::is_file(dir.join("main.o")));
#endif  // !BUILD_FLAG(IS_OS_ASMJS
}

TEST_CASE("A source without an extension still gets an output name") {
  // `compile noext` used to abort: the derivation assumed a dot and there
  // was none to replace. The suffix is appended instead, and a mode with
  // no suffix at all - the executable one on POSIX - reports that it
  // cannot name the artifact rather than writing it over the source at
  // the same path.
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_noext_test_");
  CHECK(dir.write_file("noext", PROGRAM));

  {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, dir.join("noext"), "", BuildPlan{},
                          EmitMode::Object, pipeline::full_std_selection());
    CHECK(built.is_ok());
  }
  CHECK(io::is_file(dir.join("noext.o")));

  // The executable mode has no suffix to append on POSIX, so a target
  // without an extension cannot be named and the build refuses it; where
  // the mode does have one (Windows' `.exe`, a wasm target's `.wasm`),
  // there is nothing to refuse.
  if (path::executable_suffix().empty() && !codegen::host_target().is_wasm()) {
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<std::string, diag::Reported> refused =
        build_single_file(ctx, dir.join("noext"), "", BuildPlan{},
                          EmitMode::Executable, pipeline::full_std_selection());
    CHECK(refused.is_err());
    const diag::Diagnostic* const only = ctx.bag.at(0);
    CHECK(only != nullptr);
    if (only != nullptr) {
      CHECK(only->code == diag::Code{diag::Stage::Pipeline,
                                     static_cast<u8>(DiagCode::NoOutputName)});
    }
  }
  // The source is untouched: the refused case named no output, and the
  // one that only appends never has a reason to write to it.
  CHECK(read_file(dir.join("noext")) == PROGRAM);
}

TEST_CASE("A dot in a directory name is not an extension") {
  // `sub.dir/main.al` must lose `.al` and keep `.dir`, whichever dot
  // comes last in the whole string.
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_dotdir_test_");
  CHECK(dir.write_file("sub.dir/main.al", PROGRAM));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = LLVM_BACKEND;
  base::Result<std::string, diag::Reported> built =
      build_single_file(ctx, dir.join("sub.dir/main.al"), "", BuildPlan{},
                        EmitMode::Object, pipeline::full_std_selection());
  CHECK(built.is_ok());
  CHECK(io::is_file(dir.join("sub.dir/main.o")));
}

TEST_CASE("A package build honours the mode too") {
  // A package puts each mode's artifact in out/<triple>/, named after
  // the mode's suffix.
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_package_test_");
  const bool setup =
      dir.write_file(
          "proj/alcy.toml",
          "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
          "[modules]\ninclude = [\"*\"]\n\n"
          "[dependencies]\n\"alcy/std/*\" = {}\n\n[[bin]]\n"
          "name = \"app\"\npath = \"main.al\"\n") &&
      dir.write_file("proj/main.al", PROGRAM);
  CHECK(setup);
  if (!setup) {
    return;
  }

  struct Case {
    EmitMode mode;
    const char* suffix;
  };
  const Case cases[] = {
      {EmitMode::LlvmIr, "app.ll"},
      {EmitMode::LlvmBitcode, "app.bc"},
#if !BUILD_FLAG(IS_OS_ASMJS)
      {EmitMode::Object, "app.o"},
#endif  // !BUILD_FLAG(IS_OS_ASMJS
  };
  const std::string out_dir =
      "proj/out/" + std::string(codegen::host_triple()) + "/";
  for (const Case& one : cases) {
    INFO("mode " << static_cast<u32>(one.mode));
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<path::Path, path::PathError> root =
        path::Path::from_native(dir.join("proj"));
    CHECK(root.is_ok());
    if (root.is_err()) {
      return;
    }
    const path::Path root_path = std::move(root).unwrap();
    base::Result<source::FileId, source::SourceError> manifest =
        ctx.sources.load(root_path.join("alcy.toml").as_view());
    CHECK(manifest.is_ok());
    if (manifest.is_err()) {
      return;
    }
    base::Result<pipeline::BuildResult, diag::Reported> built =
        build_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                      "", BuildPlan{}, one.mode);
    CHECK(built.is_ok());
    CHECK(io::is_file(dir.join(out_dir + one.suffix)));
    // Every mode lands in the directory the scaffold's own `.gitignore`
    // names, so a build never drops an artifact where git can see it.
    CHECK(!io::is_file(dir.join("proj/app.ll")));
    CHECK(!io::is_file(dir.join("proj/app.bc")));
#if !BUILD_FLAG(IS_OS_ASMJS)
    CHECK(!io::is_file(dir.join("proj/app.o")));
#endif  // !BUILD_FLAG(IS_OS_ASMJS
  }
}

TEST_CASE("A package's module does not depend on how many jobs read it") {
  // Several parsers appending to one node table give each of them a lane of
  // it, and which lane a file lands in depends on which thread took it, so
  // the indices a tree's nodes have are not the same run to run. What must
  // not move is the module: the passes after the parse read the tree in the
  // order the modules and their items were written in, not in the order the
  // nodes happened to land, and this is the test that says so.
  constexpr u32 MODULES = 8;
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_jobs_test_");
  std::string include = "[\"main\"";
  for (u32 i = 0; i < MODULES; ++i) {
    include += fmt::format(", \"m{}\"", i);
  }
  include += ']';
  const bool setup = dir.write_file(
      "proj/alcy.toml", fmt::format("[package]\nname = \"app\"\nversion = "
                                    "\"0.1.0\"\nlicense = \"\"\n\n"
                                    "[dependencies]\n"
                                    "\"alcy/std/*\" = {{}}\n\n[[bin]]\n"
                                    "name = \"app\"\npath = \"main.al\"\n\n"
                                    "[modules]\ninclude = {}\n",
                                    include));
  CHECK(setup);
  if (!setup) {
    return;
  }
  std::string main_source = "fn main() -> i32 {\n  mut total := 0\n";
  for (u32 i = 0; i < MODULES; ++i) {
    CHECK(dir.write_file(fmt::format("proj/m{}.al", i),
                         fmt::format("pub fn f{0}(x: i32) -> i32 {{\n"
                                     "  ret x + {0}\n}}\n",
                                     i)));
    main_source += fmt::format("  total = total + m{0}::f{0}({0})\n", i);
  }
  main_source += "  print(\"hi\")\n  ret total\n}\n";
  CHECK(dir.write_file("proj/main.al", main_source));

  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();

  // Every round is the same input read again, so a difference between two
  // rounds is a difference between two runs of one compiler on one package:
  // the thing a build system caches on. The job counts inside a round are the
  // other half, and both are needed, because a run-to-run difference need not
  // involve a thread at all and a job-count difference need not appear twice.
  std::vector<std::string> seen;
  for (u32 round = 0; round < 3; ++round) {
    for (u32 jobs : {1u, 4u, 8u}) {
      INFO("round " << round << " jobs " << jobs);
      PipelineContext ctx{i18n::Language::EnUs};
      ctx.backend = LLVM_BACKEND;
      ctx.jobs = jobs;
      base::Result<source::FileId, source::SourceError> manifest =
          ctx.sources.load(root_path.join("alcy.toml").as_view());
      CHECK(manifest.is_ok());
      if (manifest.is_err()) {
        return;
      }
      base::Result<pipeline::BuildResult, diag::Reported> built =
          build_package(ctx, root_path, std::move(manifest).unwrap(),
                        "alcy.toml", "", BuildPlan{}, EmitMode::LlvmIr);
      CHECK(built.is_ok());
      if (built.is_err()) {
        // What the build said, because a refusal here is about the machine as
        // much as about the package and CI is the only place some machines
        // are.
        std::string said;
        ctx.bag.for_each([&](const diag::Diagnostic& d) {
          said += d.message;
          said += '\n';
        });
        MESSAGE("the build said: " << said);
        return;
      }
      const std::string ir = read_file(dir.join(
          "proj/out/" + std::string(codegen::host_triple()) + "/app.ll"));
      CHECK(!ir.empty());
      seen.push_back(ir);
      CHECK(ir == seen.front());
    }
  }
  CHECK(seen.size() == 9);
}

TEST_CASE("A package's diagnostics do not depend on how many jobs read it") {
  // What a run reports is read in the order the files were listed in, however
  // many threads found it, because the bags a spread read fills are merged in
  // that order and not in the order the work finished. A phase that forgets
  // this is a phase whose user sees two answers to one question, and which
  // answer they see is whatever the machine was doing.
  constexpr u32 MODULES = 8;
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_jobs_diag_test_");
  std::string include = "[\"main\"";
  for (u32 i = 0; i < MODULES; ++i) {
    include += fmt::format(", \"m{}\"", i);
  }
  include += ']';
  const bool setup = dir.write_file(
      "proj/alcy.toml", fmt::format("[package]\nname = \"app\"\nversion = "
                                    "\"0.1.0\"\nlicense = \"\"\n\n"
                                    "[dependencies]\n"
                                    "\"alcy/std/*\" = {{}}\n\n[[bin]]\n"
                                    "name = \"app\"\npath = \"main.al\"\n\n"
                                    "[modules]\ninclude = {}\n",
                                    include));
  CHECK(setup);
  if (!setup) {
    return;
  }
  std::string main_source = "fn main() -> i32 {\n  ret 0\n}\n";
  for (u32 i = 0; i < MODULES; ++i) {
    // Three of the eight name something that is not there, so what the run
    // reports has an order to get wrong.
    std::string module;
    if (i % 2 == 0) {
      module = fmt::format("pub fn f{0}() -> i32 {{\n  ret nope{0}\n}}\n", i);
    } else {
      module = fmt::format("pub fn f{0}() -> i32 {{\n  ret {0}\n}}\n", i);
    }
    CHECK(dir.write_file(fmt::format("proj/m{}.al", i), module));
  }
  CHECK(dir.write_file("proj/main.al", main_source));

  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();

  // As in the emitted module's case, a round is the same input read again and
  // the counts inside a round are the other half.
  std::vector<std::string> seen;
  for (u32 round = 0; round < 3; ++round) {
    for (u32 jobs : {1u, 4u, 8u}) {
      INFO("round " << round << " jobs " << jobs);
      PipelineContext ctx{i18n::Language::EnUs};
      ctx.backend = LLVM_BACKEND;
      ctx.jobs = jobs;
      base::Result<source::FileId, source::SourceError> manifest =
          ctx.sources.load(root_path.join("alcy.toml").as_view());
      CHECK(manifest.is_ok());
      if (manifest.is_err()) {
        return;
      }
      // The build is expected to fail: the package names three things that
      // are not there. What is compared is what it said about them.
      (void)build_package(ctx, root_path, std::move(manifest).unwrap(),
                          "alcy.toml", "", BuildPlan{}, EmitMode::LlvmIr);
      std::string said;
      ctx.bag.for_each([&](const diag::Diagnostic& d) {
        said += diag::render(d);
        said += '\n';
      });
      CHECK(ctx.bag.has_errors());
      // Three of the eight named something that is not there, so the order is
      // something to get wrong rather than one line that cannot move.
      CHECK(ctx.bag.error_count() >= 3);
      CHECK(!said.empty());
      seen.push_back(said);
      CHECK(said == seen.front());
    }
  }
  CHECK(seen.size() == 9);
}

TEST_CASE("A package build refuses targets sharing one output") {
  // A binary and a library under one default name write one file in
  // every mode but the executable one, and the second silently wins.
  // The build names the collision instead, before compiling either.
  io::TempDir dir = io::TempDir::create_unique("alcy_emit_collide_test_");
  const bool setup =
      dir.write_file(
          "proj/alcy.toml",
          "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
          "[modules]\ninclude = [\"main\", \"lib\"]\n\n"
          "[dependencies]\n\"alcy/std/core\" = {}\n"
          "\"alcy/std/sys\" = {}\n"
          "\"alcy/std/alloc\" = {}\n"
          "\"alcy/std/arch\" = {}\n"
          "\"alcy/std/fmt\" = {}\n"
          "\"alcy/std/io\" = {}\n"
          "\"alcy/std/path\" = {}\n"
          "\"alcy/std/text\" = {}\n"
          "\"alcy/std/unicode\" = {}\n"
          "\"alcy/std/collections\" = {}\n"
          "\"alcy/std/hash\" = {}\n"
          "\"alcy/std/sort\" = {}\n\n"
          "[[bin]]\npath = \"main.al\"\n\n"
          "[lib]\npath = \"lib.al\"\n") &&
      dir.write_file("proj/main.al", PROGRAM) &&
      dir.write_file("proj/lib.al",
                     "pub fn double(x: i32) -> i32 {\n  ret x + x\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("proj"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path root_path = std::move(root).unwrap();

  {
    // The object mode collides: both targets default to out/app.o.
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<source::FileId, source::SourceError> manifest =
        ctx.sources.load(root_path.join("alcy.toml").as_view());
    CHECK(manifest.is_ok());
    if (manifest.is_err()) {
      return;
    }
    base::Result<pipeline::BuildResult, diag::Reported> built =
        build_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                      "", BuildPlan{}, EmitMode::Object);
    CHECK(built.is_err());
    CHECK(ctx.bag.has_errors());
    CHECK(!io::is_file(dir.join(
        "proj/out/" + std::string(codegen::host_triple()) + "/app.o")));
  }

  // The refusal happens before either target compiles, so it needs no
  // backend; the coexistence below links, so it does.
#if !BUILD_FLAG(IS_OS_ASMJS)
  {
    // The executable mode does not collide: the binary links to out/app
    // while the library stays an object beside it.
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    base::Result<source::FileId, source::SourceError> manifest =
        ctx.sources.load(root_path.join("alcy.toml").as_view());
    CHECK(manifest.is_ok());
    if (manifest.is_err()) {
      return;
    }
    base::Result<pipeline::BuildResult, diag::Reported> built =
        build_package(ctx, root_path, std::move(manifest).unwrap(), "alcy.toml",
                      "", BuildPlan{}, EmitMode::Executable);
    CHECK(built.is_ok());
    CHECK(!ctx.bag.has_errors());
    const std::string out_dir =
        "proj/out/" + std::string(codegen::host_triple());
    CHECK(io::is_file(
        dir.join(out_dir + "/app" + std::string(path::executable_suffix()))));
    CHECK(io::is_file(dir.join(out_dir + "/app.o")));
  }
#endif  // !BUILD_FLAG(IS_OS_ASMJS
}

TEST_CASE("A project builds every member into its own out/") {
  io::TempDir dir = io::TempDir::create_unique("alcy_project_build_test_");
  const bool setup =
      dir.write_file("tools/alcy.toml",
                     "[project]\nname = \"tools\"\nowner = \"acme\"\n"
                     "version = \"1.2.3\"\nlicense = \"MIT\"\n"
                     "packages = [\"cli\", \"first-party/other\"]\n") &&
      dir.write_file("tools/cli/alcy.toml",
                     "[package]\nname = \"cli\"\nversion.project = true\n"
                     "license.project = true\n\n"
                     "[modules]\ninclude = [\"*\"]\n\n"
                     "[[bin]]\npath = \"main.al\"\n") &&
      dir.write_file("tools/cli/main.al", "fn main() -> i32 {\n  ret 1\n}\n") &&
      dir.write_file("tools/first-party/other/alcy.toml",
                     "[package]\nname = \"other\"\nversion.project = true\n"
                     "license.project = true\n\n"
                     "[modules]\ninclude = [\"*\"]\n\n"
                     "[[bin]]\npath = \"main.al\"\n") &&
      dir.write_file("tools/first-party/other/main.al",
                     "fn main() -> i32 {\n  ret 2\n}\n");
  CHECK(setup);
  if (!setup) {
    return;
  }
  base::Result<path::Path, path::PathError> root =
      path::Path::from_native(dir.join("tools"));
  CHECK(root.is_ok());
  if (root.is_err()) {
    return;
  }
  const path::Path project_root = std::move(root).unwrap();
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = LLVM_BACKEND;
  base::Result<source::FileId, source::SourceError> manifest =
      ctx.sources.load(project_root.join("alcy.toml").as_view());
  CHECK(manifest.is_ok());
  if (manifest.is_err()) {
    return;
  }
  base::Result<pipeline::BuildResult, diag::Reported> built =
      build_project(ctx, project_root, std::move(manifest).unwrap(),
                    "alcy.toml", "", BuildPlan{}, EmitMode::LlvmIr);
  CHECK(built.is_ok());
  CHECK(!ctx.bag.has_errors());
  // One out/<triple>/ for the project, one directory per member, and the
  // member's path under the project is the directory's.
  const std::string out_dir =
      "tools/out/" + std::string(codegen::host_triple());
  CHECK(io::is_file(dir.join(out_dir + "/cli/cli.ll")));
  CHECK(io::is_file(dir.join(out_dir + "/first-party/other/other.ll")));
  if (built.is_ok()) {
    CHECK(std::move(built).unwrap().output_path == dir.join(out_dir));
  }
}

#if !BUILD_FLAG(IS_OS_ASMJS)
TEST_CASE("A build writes assembly where it was asked for one") {
  // The code section's spelling is the object format's own, so the case
  // pins one target per spelling and runs on every host.
  struct Case {
    codegen::Target target;
    const char* code_section;
  };
  const Case cases[] = {
      {codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64},
       ".text"},
      {codegen::Target{"aarch64-apple-darwin", ir::PointerWidth::W64},
       "__TEXT,__text"},
  };
  for (const Case& test : cases) {
    io::TempDir dir = io::TempDir::create_unique("alcy_emit_asm_test_");
    CHECK(dir.write_file("main.al", PROGRAM));

    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = LLVM_BACKEND;
    ctx.target = test.target;
    const std::string asm_path = dir.join("out.s");
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, dir.join("main.al"), asm_path, BuildPlan{},
                          EmitMode::Asm, pipeline::full_std_selection());
    CHECK(built.is_ok());
    const std::optional<std::string> text = io::read_file(asm_path);
    CHECK(text.has_value());
    if (text.has_value()) {
      CHECK(text->find(test.code_section) != std::string::npos);
      CHECK(text->find("main") != std::string::npos);
    }
  }
}
TEST_CASE("A direct backend writes assembly for its target") {
  struct Case {
    codegen::Backend backend;
    codegen::Target target;
    const char* needle;
  };
  const Case cases[] = {
      {codegen::Backend::Direct,
       codegen::Target{"x86_64-unknown-linux-gnu", ir::PointerWidth::W64},
       ".text"},
      {codegen::Backend::Direct,
       codegen::Target{"riscv64-unknown-linux-gnu", ir::PointerWidth::W64},
       ".option norvc"},
  };
  for (const Case& test : cases) {
    io::TempDir dir = io::TempDir::create_unique("alcy_direct_asm_test_");
    CHECK(dir.write_file("main.al", PROGRAM));
    PipelineContext ctx{i18n::Language::EnUs};
    ctx.backend = test.backend;
    ctx.target = test.target;
    const std::string asm_path = dir.join("out.s");
    base::Result<std::string, diag::Reported> built =
        build_single_file(ctx, dir.join("main.al"), asm_path, BuildPlan{},
                          EmitMode::Asm, pipeline::full_std_selection());
    CHECK(built.is_ok());
    const std::optional<std::string> text = io::read_file(asm_path);
    CHECK(text.has_value());
    if (text.has_value()) {
      CHECK(text->find(test.needle) != std::string::npos);
      CHECK(text->find("main") != std::string::npos);
    }
  }
}
#endif  // !BUILD_FLAG(IS_OS_ASMJS)

TEST_CASE("A wasm target refuses assembly output") {
  io::TempDir dir = io::TempDir::create_unique("alcy_wasm_asm_test_");
  CHECK(dir.write_file("main.al", PROGRAM));

  PipelineContext ctx{i18n::Language::EnUs};
  ctx.backend = codegen::Backend::Direct;
  ctx.target =
      codegen::Target{"wasm32-unknown-emscripten", ir::PointerWidth::W32};
  base::Result<std::string, diag::Reported> refused = build_single_file(
      ctx, dir.join("main.al"), dir.join("out.s"), BuildPlan{}, EmitMode::Asm,
      pipeline::full_std_selection());
  CHECK(refused.is_err());
  const diag::Diagnostic* const only = ctx.bag.at(0);
  CHECK(only != nullptr);
  if (only != nullptr) {
    CHECK(only->code ==
          diag::Code{diag::Stage::Pipeline,
                     static_cast<u8>(DiagCode::UnsupportedOutput)});
  }
}

}  // namespace pipeline

