// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/llvm/emit.h"

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/for_each.h"
#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/llvm/common.h"
#include "codegen/llvm/emit_lto.h"
#include "codegen/llvm/llvm_backend.h"
#include "codegen/llvm/llvm_ir_emitter.h"
#include "codegen/llvm/runtime_ir.h"
#include "codegen/target.h"
#include "config/build_config.h"
#include "debug/dlog.h"
#include "debug/fatal.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/SplitModule.h"
#include "opt/options.h"
#include "pkg/profile.h"

namespace codegen::llvm {
namespace {

// The name the module carries: the request's module name, which a
// package build fills with the package's and a single-file build
// fills with the file's.
std::string module_name_of(const codegen::EmitRequest& request) {
  return request.module_name.empty() ? std::string("module")
                                     : request.module_name;
}

// The module a request becomes, and the context it lives in.
//
// The two travel together because a module is invalid once its context
// goes, and the context is neither copyable nor movable, so the caller
// constructs this and has it filled rather than receiving one back.
struct EmittedModule {
  ::llvm::LLVMContext context;
  std::unique_ptr<::llvm::Module> module;
  // Diagnostics can arrive during code generation, after build() returned.
  bool llvm_error = false;
  // Builds the module - the program and, defined in it, the runtime -
  // and, when asked for it, optimizes it. This is the only place that
  // decides: the optimization belongs to the module, not to whichever
  // output kind is written from it, and a caller that skipped it would
  // have every consumer reading unoptimized IR.
  base::Result<void, codegen::EmitError> build(codegen::EmitRequest& request) {
    // LLVM reports pass diagnostics through its own stderr handler. Keep
    // them out of release output: the compiler's user-facing diagnostics
    // belong to `cli`. DLOG keeps the detail in debug builds; an error
    // still fails the build so release cannot ignore it.
    context.setDiagnosticHandlerCallBack(
        [](const ::llvm::DiagnosticInfo* info, void* context) {
          if (info == nullptr) {
            return;
          }
          if (info->getSeverity() == ::llvm::DS_Error) {
            *static_cast<bool*>(context) = true;
          }
          if (info->getSeverity() == ::llvm::DS_Error ||
              info->getSeverity() == ::llvm::DS_Warning) {
            DLOG("llvm diagnostic: severity={} kind={}",
                 static_cast<i32>(info->getSeverity()),
                 static_cast<i32>(info->getKind()));
          }
        },
        &this->llvm_error);
    module = std::make_unique<::llvm::Module>(module_name_of(request), context);
    // Before the emitter, not after: the emitter asks the layout for
    // `TypeSizeOf` and `TypeAlignOf`, and a module that still carries
    // LLVM's default layout answers those for the host rather than for
    // the target.
    if (configure_target(*module, request.target).is_err()) {
      return base::make_err(codegen::EmitError::UnknownTarget);
    }
    // Entry synthesis wraps a `main` for binaries only; a library object
    // carries its items unwrapped, even one named `main`.
    LlvmIrEmitter emitter(
        module.get(), std::move(request.storage), request.strings,
        request.target, request.emit_entry, request.exported_functions,
        request.options.freestanding, request.overlay, request.options.profiler,
        request.options.backtrace, request.instr_spans,
        request.instr_site_names, request.facts, request.options.debug_info,
        request.instr_locations, request.func_locations, request.debug_files,
        request.debug_variables, request.debug_scopes, request.instr_scopes,
        request.struct_field_names);

    EmittedBacktrace named = std::move(emitter).emit();
    // Before the optimizer, so the runtime is inlined and folded like
    // any other code, and after the program, so its definitions land in
    // the declarations the program's call sites already hold.
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                               "runtime", "backend");
      add_runtime_definitions(*module, request.target,
                              request.options.freestanding,
                              request.options.backtrace);
    }
    if (request.options.backtrace) {
      // A panic walk needs a frame chain. The tables that name frames
      // and call sites belong to the walk alone.
      if (request.options.backtrace) {
        define_backtrace_table(*module, named.functions);
        define_callsite_table(*module, named.sites);
      }
      for (::llvm::Function& function : *module) {
        if (!function.isDeclaration()) {
          function.addFnAttr("frame-pointer", "all");
          if (request.options.backtrace) {
            function.addFnAttr("disable-tail-calls", "true");
          }
        }
      }
    }
#if BUILD_FLAG(IS_DEBUG)
    // The emitter checked its own output above; the runtime landed
    // after that check, so the module is rechecked with it in.
    if (::llvm::verifyModule(*module, &::llvm::errs())) [[unlikely]] {
      DLOG("LLVM verify module with runtime failed");
      module->print(::llvm::errs(), nullptr);
      UNREACHABLE();
    }
#endif
    if (this->llvm_error) {
      return base::make_err(codegen::EmitError::CannotOptimize);
    }
    if (request.options.opt_level == opt::OptLevel::O0) {
      return base::make_ok();
    }
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                             "optimize", "backend");
    if (optimize_module(*module, request.target, request.options.profiler,
                        request.options.opt_level, request.options.freestanding)
            .is_err()) {
      return base::make_err(codegen::EmitError::CannotOptimize);
    }
    if (this->llvm_error) {
      return base::make_err(codegen::EmitError::CannotOptimize);
    }
    return base::make_ok();
  }
};

// How many threads a split may use: the request's count, and never none.
u32 workers_of(const codegen::EmitRequest& request) {
  return request.options.workers == 0 ? 1 : request.options.workers;
}

}  // namespace

bool Llvm::supports(codegen::OutputKind kind, const codegen::Target& target) {
  // Whether the linked LLVM has the target's backend is answered when the
  // target machine is resolved; a target it does not know fails emission
  // with UnknownTarget, which is a better message than a silent false.
  return codegen::supports(ID, kind, target);
}

base::Result<std::vector<u8>, codegen::EmitError> Llvm::emit(
    codegen::EmitRequest request) {
  if (!supports(request.kind, request.target)) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  EmittedModule emitted;
  base::Result<void, codegen::EmitError> built = emitted.build(request);
  if (built.is_err()) {
    return base::make_err(std::move(built).unwrap_err());
  }
  // The sanitizers instrument the finished module, after the middle
  // end and before codegen: an optimizer before them would rewrite the
  // registration metadata the passes attach, and an optimizer after
  // them would undo the checks. A split build instruments per part
  // instead, because the metadata does not survive the partition
  // clone.
  if (request.options.sanitize != pkg::SanitizerNone) {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                             "sanitize", "backend");
    if (sanitize_module(*emitted.module, request.options.profiler,
                        request.options.sanitize)
            .is_err()) {
      return base::make_err(codegen::EmitError::CannotOptimize);
    }
  }
  switch (request.kind) {
    case codegen::OutputKind::Object: {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                               "emit-object", "backend");
      base::Result<std::vector<u8>, ObjectEmitError> object =
          emit_object(*emitted.module, request.target, request.options.profiler,
                      request.options.opt_level, request.options.asm_syntax,
                      request.options.split_dwarf ? request.options.dwo_name
                                                  : std::string_view{},
                      request.dwo_bytes);
      if (object.is_err()) {
        return base::make_err(codegen::EmitError::CannotEmit);
      }
      return base::make_ok(std::move(object).unwrap());
    }
    case codegen::OutputKind::Assembly: {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                               "emit-asm", "backend");
      base::Result<std::vector<u8>, ObjectEmitError> assembly = emit_assembly(
          *emitted.module, request.target, request.options.profiler,
          request.options.opt_level, request.options.asm_syntax);
      if (assembly.is_err()) {
        return base::make_err(codegen::EmitError::CannotEmit);
      }
      return base::make_ok(std::move(assembly).unwrap());
    }
    case codegen::OutputKind::Text: {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                               "emit-ir", "backend");
      const std::string ir = emit_ir(*emitted.module);
      return base::make_ok(std::vector<u8>(ir.begin(), ir.end()));
    }
    case codegen::OutputKind::Bitcode: {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                               "emit-bitcode", "backend");
      return base::make_ok(emit_bitcode(*emitted.module));
    }
    case codegen::OutputKind::Module: break;
  }
  return base::make_err(codegen::EmitError::Unsupported);
}

base::Result<std::vector<std::vector<u8>>, codegen::EmitError>
Llvm::emit_artifacts(codegen::EmitRequest request) {
  const u32 parts =
      request.kind == codegen::OutputKind::Object && request.options.parts > 1
          ? request.options.parts
          : 1;
  if (parts <= 1) {
    base::Result<std::vector<u8>, codegen::EmitError> single =
        Llvm::emit(std::move(request));
    if (single.is_err()) {
      return base::make_err(std::move(single).unwrap_err());
    }
    std::vector<std::vector<u8>> artifacts;
    artifacts.push_back(std::move(single).unwrap());
    return base::make_ok(std::move(artifacts));
  }
  if (!supports(request.kind, request.target)) {
    return base::make_err(codegen::EmitError::Unsupported);
  }
  // The module is built whole, then partitioned. With a middle end only
  // cross-function inlining runs before the split; the full middle end
  // runs once per partition in `optimize_in_parts`. Running it twice was
  // the dominant cost of a release build. Without a middle end there is
  // no link step and only code generation is spread over the parts.
  // `SplitModule` writes partitions a linker accepts, which is what lets
  // the caller link them back into one image.
  const opt::OptLevel parts_level = request.options.opt_level;
  const bool optimize_parts = parts_level != opt::OptLevel::O0;
  if (optimize_parts) {
    request.options.opt_level = opt::OptLevel::O0;
  }
  EmittedModule emitted;
  base::Result<void, codegen::EmitError> built = emitted.build(request);
  if (built.is_err()) {
    return base::make_err(std::move(built).unwrap_err());
  }
  if (optimize_parts) {
    if (inline_module(*emitted.module, request.target, parts_level).is_err()) {
      return base::make_err(codegen::EmitError::CannotOptimize);
    }
  }
  std::vector<std::unique_ptr<::llvm::Module>> split;
  split.reserve(parts);
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                             "split-module", "backend");
    ::llvm::SplitModule(*emitted.module, parts,
                        [&split](std::unique_ptr<::llvm::Module> part) {
                          split.push_back(std::move(part));
                        });
  }
  // The sanitizers instrument each partition on its own. The metadata
  // the passes attach does not survive the partition clone, so the
  // instrumentation has to come after it; each part is self-contained
  // from here on.
  if (request.options.sanitize != pkg::SanitizerNone) {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                             "sanitize", "backend");
    for (std::unique_ptr<::llvm::Module>& part : split) {
      if (sanitize_module(*part, request.options.profiler,
                          request.options.sanitize)
              .is_err()) {
        return base::make_err(codegen::EmitError::CannotOptimize);
      }
    }
  }
  // The parts come out of the source module's context, and code generation
  // wants a context per thread. They take the trip LLVM's own parallel code
  // generation takes: written to bitcode where they stand, and read back
  // into a context of their own by the thread that will use it. Carrying IR
  // across contexts by hand is not a path LLVM supports; this is.
  if (optimize_parts) {
    const bool no_libc =
        request.options.freestanding ||
        request.target.triple.find("windows") != std::string::npos;
    return optimize_in_parts(split, workers_of(request), no_libc,
                             request.options.profiler, module_name_of(request),
                             parts_level);
  }
  std::vector<std::vector<u8>> bitcode(split.size());
  std::vector<std::unique_ptr<::llvm::LLVMContext>> contexts(split.size());
  for (usize at = 0; at < split.size(); ++at) {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
        request.options.profiler,
        part_scope_name("write-part-bitcode", at, split.size()), "backend");
    contexts[at] = std::make_unique<::llvm::LLVMContext>();
    ::llvm::SmallVector<char, 0> buffer;
    ::llvm::raw_svector_ostream out(buffer);
    ::llvm::WriteBitcodeToFile(*split[at], out);
    bitcode[at].assign(buffer.begin(), buffer.end());
  }
  std::vector<std::vector<u8>> objects(split.size());
  std::atomic<bool> failed{false};
  const u32 workers = workers_of(request);
  base::for_each(0, bitcode.size(), workers, [&](usize at, usize worker) {
    (void)worker;
    std::unique_ptr<::llvm::Module> parsed_module;
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
          request.options.profiler,
          part_scope_name("parse-bitcode", at, bitcode.size()), "backend");
      const ::llvm::StringRef bytes(
          reinterpret_cast<const char*>(bitcode[at].data()),
          bitcode[at].size());
      ::llvm::Expected<std::unique_ptr<::llvm::Module>> parsed =
          ::llvm::parseBitcodeFile(
              ::llvm::MemoryBufferRef(bytes, module_name_of(request) + ".part"),
              *contexts[at]);
      if (!parsed) {
        ::llvm::consumeError(parsed.takeError());
        failed.store(true);
        return;
      }
      // Held past the parse scope so the object emission measures only
      // the code generation, not the read that prepared it.
      parsed_module = std::move(*parsed);
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
          request.options.profiler,
          part_scope_name("emit-object-part", at, bitcode.size()), "backend");
      base::Result<std::vector<u8>, ObjectEmitError> object =
          emit_object(*parsed_module, request.target, request.options.profiler,
                      request.options.opt_level, request.options.asm_syntax);
      if (object.is_err()) {
        failed.store(true);
        return;
      }
      objects[at] = std::move(object).unwrap();
    }
  });
  if (failed.load()) {
    return base::make_err(codegen::EmitError::CannotEmit);
  }
  return base::make_ok(std::move(objects));
}

}  // namespace codegen::llvm
