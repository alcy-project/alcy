// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/llvm/llvm_backend.h"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/llvm/common.h"
#include "codegen/llvm/target.h"
#include "config/build_config.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/process_id.h"
#include "fpag/debug/profiler/profile_event.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/thread_id.h"
#include "fpag/debug/time_util.h"
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/OptimizationLevel.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/StandardInstrumentations.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Instrumentation/AddressSanitizer.h"
#include "opt/options.h"
#include "pkg/profile.h"

namespace codegen::llvm {

namespace {

void register_linked_targets() {
#if !BUILD_FLAG(IS_OS_ASMJS)
  ::LLVMInitializeX86TargetInfo();
  ::LLVMInitializeX86Target();
  ::LLVMInitializeX86TargetMC();
  ::LLVMInitializeX86AsmPrinter();
  // A freestanding entry ends through an inline `syscall`, and the
  // streamer needs the target's assembler to lay it down.
  ::LLVMInitializeX86AsmParser();

  ::LLVMInitializeAArch64TargetInfo();
  ::LLVMInitializeAArch64Target();
  ::LLVMInitializeAArch64TargetMC();
  ::LLVMInitializeAArch64AsmPrinter();
  ::LLVMInitializeAArch64AsmParser();

  ::LLVMInitializeRISCVTargetInfo();
  ::LLVMInitializeRISCVTarget();
  ::LLVMInitializeRISCVTargetMC();
  ::LLVMInitializeRISCVAsmPrinter();
  ::LLVMInitializeRISCVAsmParser();

#if ALCY_CODEGEN_HAS_LLVM_ARM
  ::LLVMInitializeARMTargetInfo();
  ::LLVMInitializeARMTarget();
  ::LLVMInitializeARMTargetMC();
  ::LLVMInitializeARMAsmPrinter();
  ::LLVMInitializeARMAsmParser();
#endif
#endif

  ::LLVMInitializeWebAssemblyTargetInfo();
  ::LLVMInitializeWebAssemblyTarget();
  ::LLVMInitializeWebAssemblyTargetMC();
  ::LLVMInitializeWebAssemblyAsmPrinter();

  // TODO: add all targets
  // ::LLVMInitializeAMDGPUTargetInfo();
  // ::LLVMInitializeAMDGPUTarget();
  // ::LLVMInitializeAMDGPUTargetMC();
  // ::LLVMInitializeAMDGPUAsmPrinter();

  // ::LLVMInitializeAVRTargetInfo();
  // ::LLVMInitializeAVRTarget();
  // ::LLVMInitializeAVRTargetMC();
  // ::LLVMInitializeAVRAsmPrinter();

  // ::LLVMInitializeBPFTargetInfo();
  // ::LLVMInitializeBPFTarget();
  // ::LLVMInitializeBPFTargetMC();
  // ::LLVMInitializeBPFAsmPrinter();

  // ::LLVMInitializeHexagonTargetInfo();
  // ::LLVMInitializeHexagonTarget();
  // ::LLVMInitializeHexagonTargetMC();
  // ::LLVMInitializeHexagonAsmPrinter();

  // ::LLVMInitializeLanaiTargetInfo();
  // ::LLVMInitializeLanaiTarget();
  // ::LLVMInitializeLanaiTargetMC();
  // ::LLVMInitializeLanaiAsmPrinter();

  // ::LLVMInitializeLoongArchTargetInfo();
  // ::LLVMInitializeLoongArchTarget();
  // ::LLVMInitializeLoongArchTargetMC();
  // ::LLVMInitializeLoongArchAsmPrinter();

  // ::LLVMInitializeMipsTargetInfo();
  // ::LLVMInitializeMipsTarget();
  // ::LLVMInitializeMipsTargetMC();
  // ::LLVMInitializeMipsAsmPrinter();

  // ::LLVMInitializeNVPTXTargetInfo();
  // ::LLVMInitializeNVPTXTarget();
  // ::LLVMInitializeNVPTXTargetMC();
  // ::LLVMInitializeNVPTXAsmPrinter();

  // ::LLVMInitializePowerPCTargetInfo();
  // ::LLVMInitializePowerPCTarget();
  // ::LLVMInitializePowerPCTargetMC();
  // ::LLVMInitializePowerPCAsmPrinter();

  // ::LLVMInitializeSparcTargetInfo();
  // ::LLVMInitializeSparcTarget();
  // ::LLVMInitializeSparcTargetMC();
  // ::LLVMInitializeSparcAsmPrinter();

  // ::LLVMInitializeSystemZTargetInfo();
  // ::LLVMInitializeSystemZTarget();
  // ::LLVMInitializeSystemZTargetMC();
  // ::LLVMInitializeSystemZAsmPrinter();
}

void init_linked_targets() {
  // Registering a target twice at once is a race inside LLVM, and one emit's
  // partitions are code-generated on several threads: the first caller does
  // the work and the rest wait for it.
  static std::once_flag once;
  std::call_once(once, register_linked_targets);
}

// The dialect an instruction prints in. LLVM's X86 target numbers its two
// assembly writers: 0 is AT&T, 1 is Intel, and the streamer picks its
// printer by this number. Every other target this build links has one
// writer, so only x86 with an explicit Intel ask gets a dialect; leaving
// the variant unset keeps each target's own default.
std::optional<u32> output_dialect_of(const Target& target,
                                     const AsmSyntax syntax) {
  if (syntax != AsmSyntax::Intel || !::llvm::Triple(target.triple).isX86()) {
    return std::nullopt;
  }
  return 1u;
}

// The machine `target` names. Both entry points below need one, and both
// fail the same way.
base::Result<std::unique_ptr<::llvm::TargetMachine>, ObjectEmitError>
target_machine(const Target& target,
               ::llvm::CodeGenOptLevel level,
               std::optional<u32> output_dialect) {
  init_linked_targets();
  const ::llvm::Triple triple(target.triple);
  std::string error;
  const ::llvm::Target* backend =
      ::llvm::TargetRegistry::lookupTarget(triple, error);
  if (backend == nullptr) {
    return base::make_err(ObjectEmitError::UnknownTriple);
  }
  ::llvm::TargetOptions options;
  options.MCOptions.OutputAsmVariant = output_dialect;
  // A call argument's register is the optimizer's to clobber, and a
  // debugger that cannot see past that loses every argument in an
  // optimized frame. The entry-value form records the register's state
  // at the call, which the DWARF 5 module we emit spells.
  options.EnableDebugEntryValues = true;
  // The baseline target is what the host guarantees, not a micro-
  // architecture the binary may not run on. A native-feature request
  // chooses the CPU; a portable build never raises the floor itself.
  std::unique_ptr<::llvm::TargetMachine> machine(
      backend->createTargetMachine(triple, GENERIC_CPU, "", options,
                                   ::llvm::Reloc::PIC_, std::nullopt, level));
  if (machine == nullptr) {
    return base::make_err(ObjectEmitError::NoTargetMachine);
  }
  return base::make_ok(std::move(machine));
}

// The layout a triple lays its values out by, asked of a target machine
// once per triple. A machine carries a subtarget model and schedulers the
// layout question never reads, and one optimized emit asked for the same
// machine several times over - build, optimize, and emit each configured
// the module again. The string is the form bitcode writes the layout in,
// so it survives the round trip through `setDataLayout` unchanged.
base::Result<std::string_view, ObjectEmitError> data_layout_for(
    const Target& target) {
  static std::mutex mutex;
  static std::unordered_map<std::string, std::string> layouts;
  std::lock_guard lock(mutex);
  const auto found = layouts.find(target.triple);
  if (found != layouts.end()) {
    return base::make_ok(std::string_view{found->second});
  }
  base::Result<std::unique_ptr<::llvm::TargetMachine>, ObjectEmitError>
      machine = target_machine(target, ::llvm::CodeGenOptLevel::Default,
                               std::nullopt);
  if (machine.is_err()) {
    return base::make_err(std::move(machine).unwrap_err());
  }
  const std::string layout =
      std::move(machine).unwrap()->createDataLayout().getStringRepresentation();
  return base::make_ok(
      std::string_view{layouts.emplace(target.triple, layout).first->second});
}

}  // namespace

base::Result<void, ObjectEmitError> configure_target(::llvm::Module& module,
                                                     const Target& target) {
  // The layout is all this answer owes; the codegen level is inert here.
  base::Result<std::string_view, ObjectEmitError> layout =
      data_layout_for(target);
  if (layout.is_err()) {
    return base::make_err(std::move(layout).unwrap_err());
  }
  module.setTargetTriple(::llvm::Triple(target.triple));
  module.setDataLayout(std::move(layout).unwrap());
  return base::make_ok();
}

// The pipeline level a requested level names. `o0` never reaches a
// pipeline: callers skip the middle end there.
::llvm::OptimizationLevel pipeline_level(opt::OptLevel level) {
  switch (level) {
    case opt::OptLevel::O0: return ::llvm::OptimizationLevel::O0;
    case opt::OptLevel::O1: return ::llvm::OptimizationLevel::O1;
    case opt::OptLevel::O2: return ::llvm::OptimizationLevel::O2;
    case opt::OptLevel::O3: return ::llvm::OptimizationLevel::O3;
    case opt::OptLevel::Os:
      // The fork's level enum has no size levels: `os` runs the `o2`
      // pipeline and stamps the size intent on every definition
      // (`stamp_size_level`), `oz` the `o1` pipeline likewise.
      return ::llvm::OptimizationLevel::O2;
    case opt::OptLevel::Oz: return ::llvm::OptimizationLevel::O1;
  }
  return ::llvm::OptimizationLevel::O0;
}

// The code-generation level a requested level names: `o1` is `Less`,
// `o2` and the size levels are `Default`, `o3` is `Aggressive` - the
// mapping the clang driver itself uses.
::llvm::CodeGenOptLevel codegen_level(opt::OptLevel level) {
  switch (level) {
    case opt::OptLevel::O0: return ::llvm::CodeGenOptLevel::None;
    case opt::OptLevel::O1: return ::llvm::CodeGenOptLevel::Less;
    case opt::OptLevel::O2: return ::llvm::CodeGenOptLevel::Default;
    case opt::OptLevel::O3: return ::llvm::CodeGenOptLevel::Aggressive;
    case opt::OptLevel::Os: return ::llvm::CodeGenOptLevel::Default;
    case opt::OptLevel::Oz: return ::llvm::CodeGenOptLevel::Default;
  }
  return ::llvm::CodeGenOptLevel::None;
}

// The inliner budget the release levels run with; the other levels
// keep the pipeline builder's own thresholds, which is what makes
// them cheaper to run and, for the size levels, to keep.
// The size levels stamp their intent on every definition, so the
// inliner and the code generator honor it wherever they read the
// level for themselves.
void stamp_size_level(::llvm::Module& module, opt::OptLevel level) {
  if (level != opt::OptLevel::Os && level != opt::OptLevel::Oz) {
    return;
  }
  for (::llvm::Function& function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    function.addFnAttr("optsize");
    if (level == opt::OptLevel::Oz) {
      function.addFnAttr("minsize");
    }
  }
}

void tune_pipeline(::llvm::PipelineTuningOptions& tuning, opt::OptLevel level) {
  if (level == opt::OptLevel::O2 || level == opt::OptLevel::O3) {
    tuning.InlinerThreshold = RELEASE_INLINER_THRESHOLD;
  }
}

base::Result<void, ObjectEmitError> inline_module(::llvm::Module& module,
                                                  const Target& target,
                                                  opt::OptLevel level) {
  // The backtrace call-site table holds BlockAddress constants naming
  // blocks in user functions. Cloning for a split cannot remap them
  // once the inliner has run: the clone asserts on the mismatch. Skip
  // the pre-split pass for such modules; the per-part ThinLTO inliner
  // still sees them, as it does on the unsplit path.
  std::vector<const ::llvm::Value*> work;
  for (const ::llvm::GlobalVariable& global : module.globals()) {
    if (global.hasInitializer()) {
      work.push_back(global.getInitializer());
    }
  }
  for (const ::llvm::Function& fn : module) {
    for (const ::llvm::BasicBlock& block : fn) {
      for (const ::llvm::Instruction& inst : block) {
        for (const ::llvm::Use& use : inst.operands()) {
          work.push_back(use.get());
        }
      }
    }
  }
  while (!work.empty()) {
    const ::llvm::Value* value = work.back();
    work.pop_back();
    if (::llvm::isa<::llvm::BlockAddress>(value)) {
      return base::make_ok();
    }
    if (const auto* constant = ::llvm::dyn_cast<::llvm::Constant>(value)) {
      for (const ::llvm::Use& use : constant->operands()) {
        work.push_back(use.get());
      }
    }
  }
  base::Result<std::unique_ptr<::llvm::TargetMachine>, ObjectEmitError>
      machine = target_machine(target, codegen_level(level), std::nullopt);
  if (machine.is_err()) {
    return base::make_err(std::move(machine).unwrap_err());
  }
  ::llvm::LoopAnalysisManager lam;
  ::llvm::FunctionAnalysisManager fam;
  ::llvm::CGSCCAnalysisManager cgam;
  ::llvm::ModuleAnalysisManager mam;
  ::llvm::PassInstrumentationCallbacks pic;
  ::llvm::StandardInstrumentations si(module.getContext(), false);
  si.registerCallbacks(pic, &mam);
  ::llvm::PipelineTuningOptions tuning;
  tune_pipeline(tuning, level);
  std::unique_ptr<::llvm::TargetMachine> owned = std::move(machine).unwrap();
  ::llvm::PassBuilder pb(owned.get(), tuning, std::nullopt, &pic);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  stamp_size_level(module, level);
  ::llvm::ModulePassManager mpm;
  mpm.addPass(pb.buildModuleInlinerPipeline(pipeline_level(level),
                                            ::llvm::ThinOrFullLTOPhase::None));
  mpm.run(module, mam);
  return base::make_ok();
}

base::Result<void, ObjectEmitError> optimize_module(::llvm::Module& module,
                                                    const Target& target,
                                                    debug::Profiler* profiler,
                                                    opt::OptLevel level,
                                                    bool freestanding) {
  // A target the host links no C library for is one the optimizer
  // may not synthesize calls against: no libc exists to answer them.
  const bool no_libc =
      freestanding || target.triple.find("windows") != std::string_view::npos;
  base::Result<void, ObjectEmitError> configured =
      configure_target(module, target);
  if (configured.is_err()) {
    return base::make_err(std::move(configured).unwrap_err());
  }
  base::Result<std::unique_ptr<::llvm::TargetMachine>, ObjectEmitError>
      machine = target_machine(target, codegen_level(level), std::nullopt);
  if (machine.is_err()) {
    return base::make_err(std::move(machine).unwrap_err());
  }
  ::llvm::LoopAnalysisManager lam;
  ::llvm::FunctionAnalysisManager fam;
  ::llvm::CGSCCAnalysisManager cgam;
  ::llvm::ModuleAnalysisManager mam;
  ::llvm::PassInstrumentationCallbacks pic;
  ::llvm::StandardInstrumentations si(module.getContext(), false);
  si.registerCallbacks(pic, &mam);
  // Each pass run gets its own event under "llvm-pass", named for the
  // pass: an O3 pipeline is hundreds of runs, and the cheapest part of a
  // release build hides there.
  //
  // The callbacks fire on the thread the pass runs on, and the events
  // land there too only because passes run there for now: a pass that
  // moved work elsewhere would show as the pass that moved it. Scopes
  // are not movable, so no stack of them fits in a callback; the stack
  // therefore holds interned names and start times, and each exit builds
  // its event from the entry below.
  //
  // Times come from `debug::current_timestamp_ns`, the clock
  // `ProfileSection` reads: an event recorded against another epoch
  // would nest under nothing and read as a root.
  // A stack of entries, because passes nest: a module pass runs function
  // passes, which run loop passes. One entry per before-callback, popped
  // by the matching after-callback, is what makes the nesting read in a
  // trace viewer.
  struct PassTimer {
    explicit PassTimer(debug::Profiler* profiler) : profiler(profiler) {}
    void push(::llvm::StringRef name) {
      // `runBeforePass` hands the string to the callback, so interning
      // it here keeps the pool the events resolve into under the
      // profiler rather than under the pass.
      stack.push_back({profiler->intern(std::string(name)),
                       ::debug::current_timestamp_ns()});
    }
    void pop() {
      if (stack.empty()) {
        return;
      }
      const Pending pending = stack.back();
      stack.pop_back();
      debug::ProfileEvent event;
      event.name = pending.name;
      event.category = profiler->intern("llvm-pass");
      event.start_time_ns = pending.start_ns;
      event.duration_ns = ::debug::current_timestamp_ns() - pending.start_ns;
      event.thread_id = ::debug::current_thread_id();
      event.process_id = ::debug::current_process_id();
      profiler->record_event(event);
    }
    struct Pending {
      str::StringPoolId name = str::INVALID_STRING_POOL_ID;
      u64 start_ns = 0;
    };
    debug::Profiler* profiler;
    // Nested passes are shallow, so a heap vector holds the whole stack
    // without mattering; passes run rarely enough that one small
    // allocation per optimize is noise against the pipeline itself.
    std::vector<Pending> stack;
  };
  // The timer is declared before the block that registers the callbacks,
  // not in it: the passes it times run in the `mpm.run` below, past the
  // end of that block, and a callback capturing a timer declared there
  // would read a dead stack slot by then. A thread-local was the earlier
  // shape and kept the first profiler it saw, so a later run reported
  // through a stale pointer.
  PassTimer timer{profiler};
  if (profiler != nullptr) {
    pic.registerBeforeNonSkippedPassCallback(
        [&timer](::llvm::StringRef name, const ::llvm::Any&) {
          timer.push(name);
        });
    pic.registerAfterPassCallback(
        [&timer](::llvm::StringRef, const ::llvm::Any&,
                 const ::llvm::PreservedAnalyses&) { timer.pop(); });
  }
  // The machine outlives the builder: unwrap() moves into a temporary,
  // so taking .get() off it would dangle past this statement.
  std::unique_ptr<::llvm::TargetMachine> owned = std::move(machine).unwrap();
  ::llvm::PipelineTuningOptions tuning;
  tune_pipeline(tuning, level);
  ::llvm::PassBuilder pb(owned.get(), tuning, std::nullopt, &pic);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  if (no_libc) {
    // A freestanding program has no libc, so the pipeline may not invent
    // one: an inline byte scan must not turn into a `strlen` call.
    ::llvm::Triple triple(target.triple);
    ::llvm::TargetLibraryInfoImpl no_builtin(triple);
    no_builtin.disableAllFunctions();
    fam.registerPass(
        [no_builtin]() { return ::llvm::TargetLibraryAnalysis(no_builtin); });
  }
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  stamp_size_level(module, level);
  ::llvm::ModulePassManager mpm =
      pb.buildPerModuleDefaultPipeline(pipeline_level(level));
  mpm.run(module, mam);
  return base::make_ok();
}

base::Result<void, ObjectEmitError> sanitize_module(::llvm::Module& module,
                                                    debug::Profiler* profiler,
                                                    u8 sanitize) {
  if (sanitize == pkg::SanitizerNone) {
    return base::make_ok();
  }
  ::llvm::LoopAnalysisManager lam;
  ::llvm::FunctionAnalysisManager fam;
  ::llvm::CGSCCAnalysisManager cgam;
  ::llvm::ModuleAnalysisManager mam;
  ::llvm::PassInstrumentationCallbacks pic;
  ::llvm::StandardInstrumentations si(module.getContext(), false);
  si.registerCallbacks(pic, &mam);
  ::llvm::PassBuilder pb(nullptr, ::llvm::PipelineTuningOptions(), std::nullopt,
                         &pic);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  (void)profiler;
  ::llvm::ModulePassManager mpm;
  if ((sanitize & pkg::SanitizeAddress) != 0) {
    // The instrumenting pass reaches only the definitions the attribute
    // names: one attribute per function is what asks for it. The
    // program's own code and the runtime beside it are all fair game;
    // a naked trampoline is not reachable for stores, and stays bare.
    for (::llvm::Function& function : module.functions()) {
      if (function.isDeclaration() ||
          function.hasFnAttribute(::llvm::Attribute::Naked)) {
        continue;
      }
      function.addFnAttr(::llvm::Attribute::SanitizeAddress);
    }
    // The defaults clang ships: runtime-chosen stack-use-after-return,
    // the module constructor and destructor the runtime's init runs.
    mpm.addPass(
        ::llvm::AddressSanitizerPass(::llvm::AddressSanitizerOptions{}));
  }
  mpm.run(module, mam);
  return base::make_ok();
}

namespace {

// Both the object and the textual assembly come from the same target
// machine and pass pipeline; only the streamer's file type differs.
base::Result<std::vector<u8>, ObjectEmitError> emit_code(
    ::llvm::Module& module,
    const Target& target,
    debug::Profiler* profiler,
    opt::OptLevel opt_level,
    AsmSyntax syntax,
    ::llvm::CodeGenFileType file_type,
    std::string_view split_dwarf_file,
    std::vector<u8>* dwo_out) {
  base::Result<void, ObjectEmitError> configured =
      configure_target(module, target);
  if (configured.is_err()) {
    return base::make_err(std::move(configured).unwrap_err());
  }
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "target-machine",
                                           "backend");
  // A profile without the middle end gets codegen without the middle
  // end's expensive level: unoptimized IR is the largest form, and
  // aggressive selection and allocation on it is the emit phase's
  // dominant cost.
  const ::llvm::CodeGenOptLevel level = codegen_level(opt_level);
  base::Result<std::unique_ptr<::llvm::TargetMachine>, ObjectEmitError>
      machine =
          target_machine(target, level, output_dialect_of(target, syntax));
  if (machine.is_err()) {
    return base::make_err(std::move(machine).unwrap_err());
  }
  // The passes below borrow the machine; it must outlive passes.run.
  std::unique_ptr<::llvm::TargetMachine> owned = std::move(machine).unwrap();
  if (!split_dwarf_file.empty()) {
    // The skeleton CU in the object names this file, so a debugger
    // resolves it relative to the object's own directory.
    owned->Options.MCOptions.SplitDwarfFile = std::string(split_dwarf_file);
  }
  ::llvm::SmallVector<char, 0> buffer_vec;
  ::llvm::raw_svector_ostream output(buffer_vec);
  ::llvm::SmallVector<char, 0> dwo_vec;
  ::llvm::raw_svector_ostream dwo_stream(dwo_vec);
  ::llvm::raw_pwrite_stream* dwo_arg =
      dwo_out != nullptr ? &dwo_stream : nullptr;
  ::llvm::legacy::PassManager passes;
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "add-emit-passes",
                                             "backend");
    if (owned->addPassesToEmitFile(passes, output, dwo_arg, file_type)) {
      return base::make_err(ObjectEmitError::CannotEmit);
    }
  }
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "codegen-passes",
                                             "backend");
    passes.run(module);
  }

  if (dwo_out != nullptr) {
    dwo_out->assign(dwo_vec.begin(), dwo_vec.end());
  }
  std::vector<u8> result(buffer_vec.begin(), buffer_vec.end());
  return base::make_ok(std::move(result));
}

}  // namespace

base::Result<std::vector<u8>, ObjectEmitError> emit_object(
    ::llvm::Module& module,
    const Target& target,
    debug::Profiler* profiler,
    opt::OptLevel level,
    AsmSyntax syntax,
    std::string_view split_dwarf_file,
    std::vector<u8>* dwo_out) {
  return emit_code(module, target, profiler, level, syntax,
                   ::llvm::CodeGenFileType::ObjectFile, split_dwarf_file,
                   dwo_out);
}

base::Result<std::vector<u8>, ObjectEmitError> emit_assembly(
    ::llvm::Module& module,
    const Target& target,
    debug::Profiler* profiler,
    opt::OptLevel level,
    AsmSyntax syntax) {
  return emit_code(module, target, profiler, level, syntax,
                   ::llvm::CodeGenFileType::AssemblyFile, {}, nullptr);
}

std::string emit_ir(::llvm::Module& module) {
  std::string text;
  ::llvm::raw_string_ostream out(text);
  // Not a new pass pipeline: the module is already built, and printing it
  // must not change it. LLVM's own -S does the same.
  module.print(out, nullptr);
  out.flush();
  return text;
}

std::vector<u8> emit_bitcode(::llvm::Module& module) {
  ::llvm::SmallVector<char, 0> buffer;
  ::llvm::raw_svector_ostream out(buffer);
  ::llvm::WriteBitcodeToFile(module, out);
  std::vector<u8> result(buffer.begin(), buffer.end());
  return result;
}

}  // namespace codegen::llvm
