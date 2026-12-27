// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/llvm/runtime_ir.h"

#include <string>
#include <string_view>

#include "codegen/llvm/common.h"
#include "codegen/llvm/target.h"
#include "doctest/doctest.h"
#include "ir/type.h"
#include "symbol/mangle.h"

namespace codegen::llvm {

// The runtime keys its libc bindings on the target's OS and its
// pointer-sized types on the width; a case varies the width. The triple
// is pinned rather than the host's, so every host asserts the same
// hosted (libc) definitions; the Windows kernel shape has its own pinned
// cases below.
codegen::llvm::Target target_of(ir::PointerWidth width) {
  return codegen::llvm::Target{"x86_64-unknown-linux-gnu", width};
}

namespace {

::llvm::PointerType* opaque_pointer(::llvm::LLVMContext& context) {
  return ::llvm::PointerType::get(context, 0);
}

::llvm::FunctionType* signature(::llvm::Type* return_type,
                                ::llvm::ArrayRef<::llvm::Type*> params) {
  return ::llvm::FunctionType::get(return_type, params, false);
}

// Checks one entry point is defined with the expected signature. The
// call sites the program emitted hold the declaration, so a mismatch
// here would only surface as a verifier error much later. The linkage is
// part of the contract for the same reason: an object Alcy writes
// carries the whole runtime, so a second object in one image defines
// these again unless each definition is discardable. On COFF the
// comdat is part of that contract too: the format resolves a weak
// external through a per-object default, so a discardable definition
// only dedups when the comdat names it.
void check_definition(::llvm::Module& module,
                      const codegen::llvm::Target& target,
                      std::string_view name,
                      ::llvm::FunctionType* expected) {
  ::llvm::Function* function = module.getFunction(name);
  CHECK(function != nullptr);
  if (function == nullptr) {
    return;
  }
  CHECK(!function->isDeclaration());
  CHECK(function->hasLinkOnceODRLinkage());
  if (::llvm::Triple(target.triple).isOSBinFormatCOFF()) {
    CHECK(function->getComdat() != nullptr);
  }
  CHECK(function->getFunctionType() == expected);
}

// Declares one runtime function the way the emitter does, so the
// runtime has something to fill in instead of create.
::llvm::Function* declare(::llvm::Module& module,
                          std::string_view name,
                          ::llvm::FunctionType* type) {
  return ::llvm::Function::Create(type, ::llvm::GlobalValue::ExternalLinkage,
                                  name, module);
}

std::string module_text(const ::llvm::Module& module) {
  std::string text;
  ::llvm::raw_string_ostream os(text);
  module.print(os, nullptr);
  return text;
}

// Whether a runtime built for this target carries the panic walk: the
// walk reads a frame layout, so the answer follows the machine rather
// than the host the test runs on.
bool builds_panic_walk(const codegen::llvm::Target& target) {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_walk_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  add_runtime_definitions(module, target,
                          /*freestanding=*/false, /*backtrace=*/true);
  return module_text(module).find("llvm.frameaddress") != std::string::npos;
}

}  // namespace

TEST_CASE("A COFF runtime dedups its discardables by comdat") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_comdat_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  const codegen::llvm::Target coff{"x86_64-pc-windows-msvc",
                                   ir::PointerWidth::W64};
  add_runtime_definitions(module, coff);

  // Two objects of one image carry the runtime twice, and COFF resolves
  // a weak external through a `.weak.<name>.default.<tag>` copy whose
  // tag names the object's own first caller, so the definitions dedup
  // only when a comdat names them (LNK1227 otherwise).
  ::llvm::Function* panic = module.getFunction(symbol::runtime_symbol("panic"));
  CHECK(panic != nullptr);
  if (panic != nullptr) {
    CHECK(panic->getComdat() != nullptr);
    CHECK(panic->getComdat()->getName() == symbol::runtime_symbol("panic"));
    CHECK(panic->getComdat()->getSelectionKind() == ::llvm::Comdat::Any);
  }
  ::llvm::GlobalVariable* argc =
      module.getGlobalVariable(symbol::runtime_symbol("sys::argc"));
  CHECK(argc != nullptr);
  if (argc != nullptr) {
    CHECK(argc->getComdat() != nullptr);
    CHECK(argc->getComdat()->getName() == symbol::runtime_symbol("sys::argc"));
  }

  // The other object formats dedup the plain linkage by symbol, and
  // Mach-O rejects comdats outright.
  ::llvm::LLVMContext other_context;
  ::llvm::Module other("runtime_ir_comdat_test", other_context);
  const auto other_usize = ::llvm::Type::getInt64Ty(other_context);
  const auto other_void = ::llvm::Type::getVoidTy(other_context);
  const auto other_pointer = opaque_pointer(other_context);
  declare(other, symbol::runtime_symbol("panic"),
          signature(other_void,
                    {other_pointer, other_usize, other_pointer, other_usize}));
  const codegen::llvm::Target macho{"arm64-apple-macosx",
                                    ir::PointerWidth::W64};
  add_runtime_definitions(other, macho);
  ::llvm::Function* bare = other.getFunction(symbol::runtime_symbol("panic"));
  CHECK(bare != nullptr);
  if (bare != nullptr) {
    CHECK(bare->getComdat() == nullptr);
  }
}

TEST_CASE("Runtime defines every entry point") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto i32 = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  // The program's call sites hold the declarations; the runtime
  // defines only what was declared, so this case declares them all.
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  declare(module, symbol::runtime_symbol("sys::write"),
          signature(usize, {i32, pointer, usize}));
  declare(module, symbol::runtime_symbol("sys::read"),
          signature(usize, {i32, pointer, usize}));
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));
  declare(module, symbol::runtime_symbol("sys::arg_count"),
          signature(usize, {}));
  declare(module, symbol::runtime_symbol("sys::arg_ptr"),
          signature(pointer, {::llvm::Type::getInt64Ty(context)}));
  const codegen::llvm::Target target = target_of(ir::PointerWidth::W64);
  // A Windows target answers the environment through the wide-block
  // pair instead of the unix table walker; the runtime defines only
  // what a target declares, so declare the pair there and the unix
  // accessor elsewhere.
  const bool windows = target.is_windows();
  ::llvm::StructType* env_view =
      windows ? ::llvm::StructType::get(context, {pointer, usize}) : nullptr;
  if (env_view != nullptr) {
    declare(module, symbol::runtime_symbol("sys::environ_exists"),
            signature(i32, {env_view}));
    declare(module, symbol::runtime_symbol("sys::environ_value"),
            signature(env_view, {env_view}));
  } else {
    declare(module, symbol::runtime_symbol("sys::environ_entry"),
            signature(pointer, {::llvm::Type::getInt64Ty(context)}));
  }

  add_runtime_definitions(module, target);

  CHECK(!::llvm::verifyModule(module));

  check_definition(module, target, symbol::runtime_symbol("panic"),
                   signature(void_ty, {pointer, usize, pointer, usize}));
  check_definition(module, target, symbol::runtime_symbol("sys::write"),
                   signature(usize, {i32, pointer, usize}));
  check_definition(module, target, symbol::runtime_symbol("sys::read"),
                   signature(usize, {i32, pointer, usize}));
  check_definition(module, target, symbol::runtime_symbol("sys::arg_ptr"),
                   signature(pointer, {::llvm::Type::getInt64Ty(context)}));
  if (env_view != nullptr) {
    check_definition(module, target,
                     symbol::runtime_symbol("sys::environ_exists"),
                     signature(i32, {env_view}));
    check_definition(module, target,
                     symbol::runtime_symbol("sys::environ_value"),
                     signature(env_view, {env_view}));
  } else {
    check_definition(module, target,
                     symbol::runtime_symbol("sys::environ_entry"),
                     signature(pointer, {::llvm::Type::getInt64Ty(context)}));
  }
  check_definition(module, target, symbol::runtime_symbol("alloc"),
                   signature(pointer, {usize, usize}));
  check_definition(module, target, symbol::runtime_symbol("dealloc"),
                   signature(void_ty, {pointer, usize, usize}));

  ::llvm::Function* write_all =
      module.getFunction(symbol::runtime_symbol("write_all"));
  CHECK(write_all != nullptr);
  if (write_all != nullptr) {
    CHECK(write_all->hasLocalLinkage());
  }
}

TEST_CASE("Runtime defines only what the program declares") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  ::llvm::Function* panic =
      declare(module, symbol::runtime_symbol("panic"),
              signature(void_ty, {pointer, usize, pointer, usize}));
  add_runtime_definitions(module, target_of(ir::PointerWidth::W64));

  CHECK(!panic->isDeclaration());
  // No allocator is declared, so none is defined: a freestanding
  // program that never allocates carries no libc call.
  CHECK(module.getFunction(symbol::runtime_symbol("alloc")) == nullptr);
  CHECK(module.getFunction(symbol::runtime_symbol("dealloc")) == nullptr);
  CHECK(!::llvm::verifyModule(module));
}

TEST_CASE("Runtime fills in the program's declarations") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  ::llvm::Function* alloc = declare(module, symbol::runtime_symbol("alloc"),
                                    signature(pointer, {usize, usize}));
  ::llvm::Function* panic =
      declare(module, symbol::runtime_symbol("panic"),
              signature(void_ty, {pointer, usize, pointer, usize}));

  add_runtime_definitions(module, target_of(ir::PointerWidth::W64));

  // The program's call sites hold these functions, so the definitions
  // must land in place rather than in a second symbol, carrying the
  // linkage the runtime defines everything else with.
  CHECK(module.getFunction(symbol::runtime_symbol("panic")) == panic);
  CHECK(module.getFunction(symbol::runtime_symbol("alloc")) == alloc);
  CHECK(!panic->isDeclaration());
  CHECK(!alloc->isDeclaration());
  CHECK(panic->hasLinkOnceODRLinkage());
  CHECK(alloc->hasLinkOnceODRLinkage());
  CHECK(!::llvm::verifyModule(module));

  const std::string text = module_text(module);
  CHECK(text.find(symbol::runtime_symbol("write_all")) != std::string::npos);
  // A hosted abort is libc's; a Windows target carries none and exits
  // with the status an abort reports, which the pinned Windows cases
  // below assert.
  CHECK(text.find("call void @abort") != std::string::npos);
}

TEST_CASE("Runtime follows the target width") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));

  const codegen::llvm::Target target = target_of(ir::PointerWidth::W32);
  add_runtime_definitions(module, target);

  CHECK(!::llvm::verifyModule(module));

  check_definition(module, target, symbol::runtime_symbol("panic"),
                   signature(void_ty, {pointer, usize, pointer, usize}));
  check_definition(module, target, symbol::runtime_symbol("alloc"),
                   signature(pointer, {usize, usize}));
}

TEST_CASE("A freestanding runtime calls no libc") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  // Every piece a program could use, so the whole runtime is built
  // and any libc reference would show.
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  declare(
      module, symbol::runtime_symbol("sys::write"),
      signature(usize, {::llvm::Type::getInt32Ty(context), pointer, usize}));
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));

  // The syscall sequence belongs to an architecture, and a wasm test
  // build's host is not one of them; the case names the x86-64 Linux
  // one, which needs no target machine to build IR for.
  const codegen::llvm::Target linux_x64{"x86_64-unknown-linux-gnu",
                                        ir::PointerWidth::W64};
  add_runtime_definitions(module, linux_x64, /*freestanding=*/true);

  CHECK(!::llvm::verifyModule(module));
  CHECK(module.getFunction("write") == nullptr);
  CHECK(module.getFunction("posix_memalign") == nullptr);
  CHECK(module.getFunction("free") == nullptr);
  CHECK(module.getFunction("abort") == nullptr);
  // The pieces reach the kernel through the syscall helper instead.
  CHECK(module.getFunction(symbol::runtime_symbol("syscall")) != nullptr);
  const std::string text = module_text(module);
  CHECK(text.find("asm sideeffect") != std::string::npos);
}

TEST_CASE("A freestanding runtime provides the memory primitives") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto i8 = ::llvm::Type::getInt8Ty(context);
  const auto pointer = opaque_pointer(context);

  // Nothing declares these: the code generator reaches them for the
  // copies and fills the program never named, so they exist whether or
  // not a declaration would have asked for them.
  // The syscall sequence belongs to an architecture, so this case
  // names the x86-64 Linux one, as the libc-free case above does;
  // a wasm test build's host is none of the three.
  const codegen::llvm::Target linux_x64{"x86_64-unknown-linux-gnu",
                                        ir::PointerWidth::W64};
  add_runtime_definitions(module, linux_x64, /*freestanding=*/true);

  CHECK(!::llvm::verifyModule(module));
  check_definition(module, linux_x64, "memcpy",
                   signature(pointer, {pointer, pointer, usize}));
  check_definition(module, linux_x64, "memset",
                   signature(pointer, {pointer, i8, usize}));
  // The primitives are discardable like everything else the runtime
  // defines, so a COFF build needs the same comdat the other definitions
  // get; naming a COFF target keeps the format's contract checked on
  // every host.
  ::llvm::Module coff("runtime_ir_test", context);
  const codegen::llvm::Target coff_x64{"x86_64-pc-windows-msvc",
                                       ir::PointerWidth::W64};
  add_runtime_definitions(coff, coff_x64, /*freestanding=*/true);
  CHECK(!::llvm::verifyModule(coff));
  check_definition(coff, coff_x64, "memcpy",
                   signature(pointer, {pointer, pointer, usize}));
  check_definition(coff, coff_x64, "memset",
                   signature(pointer, {pointer, i8, usize}));
  // A hosted build leaves both to the libc it links; the case names a
  // Linux one, as the cases above do, because a Windows host links no
  // libc for the runtime to leave them to.
  ::llvm::Module hosted("runtime_ir_test", context);
  add_runtime_definitions(hosted, linux_x64);
  CHECK(hosted.getFunction("memcpy") == nullptr);
  CHECK(hosted.getFunction("memset") == nullptr);
}

TEST_CASE("A failed allocation panics instead of returning null") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto pointer = opaque_pointer(context);

  // The program asks for the allocator; a failed allocation has to
  // abort, because every caller writes through the pointer it gets back
  // and safe code has no null to check.
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));

  add_runtime_definitions(module, target_of(ir::PointerWidth::W64));

  CHECK(!::llvm::verifyModule(module));

  // Asking for the allocator asks for the panic path it aborts through.
  ::llvm::Function* panic = module.getFunction(symbol::runtime_symbol("panic"));
  CHECK(panic != nullptr);
  if (panic != nullptr) {
    CHECK(!panic->isDeclaration());
  }
  const std::string text = module_text(module);
  CHECK(text.find("allocation failed") != std::string::npos);
  CHECK(text.find(symbol::runtime_symbol("panic")) != std::string::npos);
  // The old failure path returned null, which a safe write followed.
  CHECK(text.find("ret ptr null") == std::string::npos);
}

TEST_CASE("A panic writes the site it was handed") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  add_runtime_definitions(module, target_of(ir::PointerWidth::W64));

  CHECK(!::llvm::verifyModule(module));

  const std::string text = module_text(module);
  // The chrome around the message, and the branch that leaves it out
  // when the caller had no site to name.
  CHECK(text.find("c\"panic\\00\"") != std::string::npos);
  CHECK(text.find("c\" at \\00\"") != std::string::npos);
  CHECK(text.find("c\": \\00\"") != std::string::npos);
  CHECK(text.find("has_where") != std::string::npos);
  // No backtrace asked, so no frame walk is built in.
  CHECK(text.find("c\"  at \\00\"") == std::string::npos);
  CHECK(text.find("llvm.frameaddress") == std::string::npos);
}

TEST_CASE("A panic with backtrace walks the frame chain") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  // The walk reads one frame layout, so the case names its machine
  // rather than the host's: under a wasm test runner the host triple
  // is not a machine with frames to walk.
  const codegen::llvm::Target target{"x86_64-unknown-linux-gnu",
                                     ir::PointerWidth::W64};
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  add_runtime_definitions(module, target,
                          /*freestanding=*/false, /*backtrace=*/true);

  CHECK(!::llvm::verifyModule(module));

  const std::string text = module_text(module);
  // The walk reads the frame chain and prints one line per named frame.
  CHECK(text.find("llvm.frameaddress") != std::string::npos);
  CHECK(text.find("c\"  at \\00\"") != std::string::npos);
  // A frame with a site prints it after the name.
  CHECK(text.find("c\" (\\00\"") != std::string::npos);
  CHECK(text.find("c\")\\00\"") != std::string::npos);
  // The walk starts from the panic's own frame, so the panic stays a
  // function of its own rather than folding into its caller.
  ::llvm::Function* panic = module.getFunction(symbol::runtime_symbol("panic"));
  CHECK(panic != nullptr);
  if (panic != nullptr) {
    CHECK(panic->hasFnAttribute(::llvm::Attribute::NoInline));
  }

  // AArch64's frame layout is the pair the walk reads, on Apple too,
  // which spells the machine `arm64`.
  CHECK(builds_panic_walk({"arm64-apple-darwin", ir::PointerWidth::W64}));
}

TEST_CASE("A panic without walkable frames carries no walk") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  // The walk reads the x86-64 and AArch64 frame layout; anywhere else
  // backtrace on still means the message and its site only.
  const codegen::llvm::Target target{"wasm32-unknown-emscripten",
                                     ir::PointerWidth::W32};
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  add_runtime_definitions(module, target,
                          /*freestanding=*/false, /*backtrace=*/true);

  CHECK(!::llvm::verifyModule(module));

  const std::string text = module_text(module);
  CHECK(text.find("llvm.frameaddress") == std::string::npos);
  CHECK(text.find("c\"  at \\00\"") == std::string::npos);

  // Windows x64 is an x86-64 machine whose frame pointer is an
  // RSP-relative point in the fixed frame by design, so the layout the
  // walk reads is not there and its panic carries the message and its
  // site only.
  CHECK_FALSE(
      builds_panic_walk({"x86_64-pc-windows-msvc", ir::PointerWidth::W64}));
}

TEST_CASE("Runtime reaches libc the way the platform expects") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  // The allocator, the free path, and the panic path are the pieces
  // that reach libc, so all of them are declared here.
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));

  const codegen::llvm::Target target = target_of(ir::PointerWidth::W64);
  add_runtime_definitions(module, target);

  CHECK(!::llvm::verifyModule(module));

  // The expectation follows the target the runtime was built for, not
  // the host this test suite runs on: a Windows target reaches the kernel
  // alone, through the console handles and the page allocator.
  if (target.is_windows()) {
    CHECK(module.getFunction("GetStdHandle") != nullptr);
    CHECK(module.getFunction("VirtualAlloc") != nullptr);
    CHECK(module.getFunction("VirtualFree") != nullptr);
  } else {
    CHECK(module.getFunction("write") != nullptr);
    CHECK(module.getFunction("posix_memalign") != nullptr);
    CHECK(module.getFunction("free") != nullptr);
  }
}

TEST_CASE("A Windows COFF runtime carries the kernel and nothing else") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_windows_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto i32 = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);
  const auto view = ::llvm::StructType::get(context, {pointer, usize});

  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  declare(module, symbol::runtime_symbol("sys::write"),
          signature(usize, {i32, pointer, usize}));
  declare(module, symbol::runtime_symbol("sys::read"),
          signature(usize, {i32, pointer, usize}));
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));
  declare(module, symbol::runtime_symbol("sys::arg_count"),
          signature(usize, {}));
  declare(module, symbol::runtime_symbol("sys::arg_ptr"),
          signature(pointer, {::llvm::Type::getInt64Ty(context)}));
  declare(module, symbol::runtime_symbol("sys::environ_exists"),
          signature(i32, {view}));
  declare(module, symbol::runtime_symbol("sys::environ_value"),
          signature(view, {view}));

  const codegen::llvm::Target windows{"x86_64-pc-windows-msvc",
                                      ir::PointerWidth::W64};
  add_runtime_definitions(module, windows);

  CHECK(!::llvm::verifyModule(module, &::llvm::errs()));
  const std::string text = module_text(module);
  const std::string needles[] = {"GetStdHandle",
                                 "WriteFile",
                                 "ReadFile",
                                 "VirtualAlloc",
                                 "VirtualFree",
                                 "ExitProcess",
                                 "GetLastError",
                                 "SetLastError",
                                 "GetCommandLineW",
                                 "WideCharToMultiByte",
                                 "MultiByteToWideChar",
                                 "GetEnvironmentStringsW",
                                 symbol::runtime_symbol("sys::environ_exists"),
                                 symbol::runtime_symbol("sys::environ_value"),
                                 "__chkstk",
                                 "_fltused",
                                 symbol::runtime_symbol("sys::init_args")};
  for (const std::string& needle : needles) {
    CHECK(text.find(needle) != std::string::npos);
  }
  // Nothing from the C runtime, and nothing from the Linux syscall ABI
  // either; the check names whole symbols, not substrings.
  const std::string forbiddens[] = {
      "fopen",
      "fclose",
      "fseek",
      "ftell",
      "fwrite",
      "fread",
      "posix_memalign",
      "_aligned_malloc",
      "_aligned_free",
      "free",
      "_write",
      "_read",
      "_setmode",
      "_set_thread_local_invalid_parameter_handler",
      symbol::runtime_symbol("syscall")};
  for (const std::string& forbidden : forbiddens) {
    CHECK(module.getFunction(forbidden) == nullptr);
  }
  // The ELF entry is never built for a Windows target.
  CHECK(module.getFunction("_start") == nullptr);

  // A second object of one image defines the runtime again, so every
  // discardable definition answers through a comdat: the format
  // resolves a weak definition without one into a conflicting pair the
  // linker refuses.
  for (const std::string& name : {symbol::runtime_symbol("sys::env_buf"),
                                  symbol::runtime_symbol("sys::env_name"),
                                  symbol::runtime_symbol("sys::args_arena"),
                                  symbol::runtime_symbol("sys::args_table"),
                                  symbol::runtime_symbol("sys::args_temp")}) {
    const ::llvm::GlobalVariable* global = module.getNamedGlobal(name);
    CHECK(global != nullptr);
    if (global != nullptr) {
      CHECK(global->hasComdat());
    }
  }
  CHECK(module.getFunction("__chkstk") != nullptr);
  if (const ::llvm::Function* chkstk = module.getFunction("__chkstk")) {
    CHECK(chkstk->hasComdat());
  }
  // -O turns the command-line scan into this call, and a Windows image
  // has no C runtime to answer it.
  CHECK(module.getFunction("wcslen") != nullptr);
  if (const ::llvm::Function* wide_len = module.getFunction("wcslen")) {
    CHECK(!wide_len->isDeclaration());
    CHECK(wide_len->hasComdat());
    // LTO makes the call after the compile-time dead-code pass, so a
    // discardable definition would already be gone by then.
    CHECK(wide_len->getLinkage() == ::llvm::GlobalValue::ExternalLinkage);
  }
}

TEST_CASE("A 32-bit Windows runtime carries the same kernel set") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_windows_w32_test", context);
  const auto usize = ::llvm::Type::getInt32Ty(context);
  const auto i64 = ::llvm::Type::getInt64Ty(context);
  const auto i32 = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);
  const auto view = ::llvm::StructType::get(context, {pointer, usize});

  // The same declarations the 64-bit case makes, with the shapes the
  // helpers keep on a 32-bit target: the io answers stay i64 and the
  // argument index is an i64 on both widths.
  declare(module, symbol::runtime_symbol("panic"),
          signature(void_ty, {pointer, usize, pointer, usize}));
  declare(module, symbol::runtime_symbol("sys::write"),
          signature(i64, {i32, pointer, usize}));
  declare(module, symbol::runtime_symbol("sys::read"),
          signature(i64, {i32, pointer, usize}));
  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));
  declare(module, symbol::runtime_symbol("sys::arg_count"), signature(i64, {}));
  declare(module, symbol::runtime_symbol("sys::arg_ptr"),
          signature(pointer, {i64}));
  declare(module, symbol::runtime_symbol("sys::environ_exists"),
          signature(i32, {view}));
  declare(module, symbol::runtime_symbol("sys::environ_value"),
          signature(view, {view}));

  const codegen::llvm::Target windows{"x86_64-pc-windows-msvc",
                                      ir::PointerWidth::W32};
  add_runtime_definitions(module, windows);

  CHECK(!::llvm::verifyModule(module, &::llvm::errs()));
  const std::string text = module_text(module);
  const std::string needles[] = {"GetStdHandle",
                                 "WriteFile",
                                 "ReadFile",
                                 "VirtualAlloc",
                                 "VirtualFree",
                                 "ExitProcess",
                                 "GetCommandLineW",
                                 "WideCharToMultiByte",
                                 "MultiByteToWideChar",
                                 "GetEnvironmentStringsW",
                                 "__chkstk",
                                 "_fltused",
                                 symbol::runtime_symbol("sys::init_args")};
  for (const std::string& needle : needles) {
    CHECK(text.find(needle) != std::string::npos);
  }
  const std::string forbiddens[] = {
      "fopen",          "fwrite",          "fread",
      "posix_memalign", "_aligned_malloc", "free",
      "_write",         "_read",           symbol::runtime_symbol("syscall")};
  for (const std::string& forbidden : forbiddens) {
    CHECK(module.getFunction(forbidden) == nullptr);
  }
}

TEST_CASE("A Windows target with freestanding still carries kernel32") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_windows_freestanding_test", context);
  const auto usize = ::llvm::Type::getInt64Ty(context);
  const auto i32 = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));
  declare(module, symbol::runtime_symbol("sys::write"),
          signature(usize, {i32, pointer, usize}));

  const codegen::llvm::Target windows{"x86_64-pc-windows-msvc",
                                      ir::PointerWidth::W64};
  // The flag an opted-into-freestanding package sets must not drag in
  // the Linux syscall path on a Windows target.
  add_runtime_definitions(module, windows,
                          /*freestanding=*/true, /*backtrace=*/false);

  CHECK(!::llvm::verifyModule(module, &::llvm::errs()));
  const std::string text = module_text(module);
  CHECK(text.find("VirtualAlloc") != std::string::npos);
  CHECK(text.find("WriteFile") != std::string::npos);
  CHECK(module.getFunction(symbol::runtime_symbol("syscall")) == nullptr);
}

TEST_CASE("An i686 Windows target leaves __chkstk to the CRT") {
  ::llvm::LLVMContext context;
  ::llvm::Module module("runtime_ir_windows_i686_test", context);
  const auto usize = ::llvm::Type::getInt32Ty(context);
  const auto i64 = ::llvm::Type::getInt64Ty(context);
  const auto i32 = ::llvm::Type::getInt32Ty(context);
  const auto void_ty = ::llvm::Type::getVoidTy(context);
  const auto pointer = opaque_pointer(context);

  declare(module, symbol::runtime_symbol("alloc"),
          signature(pointer, {usize, usize}));
  declare(module, symbol::runtime_symbol("dealloc"),
          signature(void_ty, {pointer, usize, usize}));
  // The io answers stay i64 on a 32-bit target, as in the W32 case.
  declare(module, symbol::runtime_symbol("sys::write"),
          signature(i64, {i32, pointer, usize}));

  const codegen::llvm::Target windows{"i686-pc-windows-msvc",
                                      ir::PointerWidth::W32};
  add_runtime_definitions(module, windows);

  // The 32-bit prober is the C runtime's to define, so the runtime
  // emits no __chkstk of its own; what remains must still verify.
  CHECK(!::llvm::verifyModule(module, &::llvm::errs()));
  CHECK(module.getFunction("__chkstk") == nullptr);
  const std::string text = module_text(module);
  CHECK(text.find("VirtualAlloc") != std::string::npos);
}

}  // namespace codegen::llvm
