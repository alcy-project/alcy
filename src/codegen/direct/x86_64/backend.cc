// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/x86_64/backend.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/diag_code.h"
#include "codegen/direct/backtrace_tables.h"
#include "codegen/direct/debug_types.h"
#include "codegen/direct/x86_64/allocator.h"
#include "codegen/direct/x86_64/encoder.h"
#include "codegen/direct/x86_64/frame.h"
#include "codegen/direct/x86_64/isa.h"
#include "codegen/direct/x86_64/minst.h"
#include "codegen/direct/x86_64/printer.h"
#include "codegen/direct/x86_64/rodata.h"
#include "codegen/direct/x86_64/runtime.h"
#include "codegen/direct/x86_64/selector.h"
#include "codegen/function_symbols.h"
#include "codegen/object/dwarf.h"
#include "codegen/object/elf64.h"
#include "codegen/reachability.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "pkg/profile.h"
#include "symbol/mangle.h"

namespace codegen::direct::x86_64 {

bool X8664::supports(const codegen::OutputKind kind,
                     const codegen::Target& target) {
  return codegen::supports(ID, kind, target);
}

base::Result<std::vector<u8>, codegen::EmitError> X8664::emit(
    codegen::EmitRequest request) {
  ir::Storage storage = std::move(request.storage).unwrap();
  const ir::SymbolTable& strings = *request.strings;
  diag::DiagBag& bag = *request.bag;
  RoData rodata;

  // The entry the program starts at, which is also what reachability
  // grows from: a program's object carries what it reaches and nothing
  // else.
  std::optional<ir::FunctionIdx> entry;
  // A freestanding binary whose user wrote `#[mangle(never)] fn
  // _start` owns the ELF entry itself: the compiler synthesizes no
  // wrapper of the same name.
  bool user_start = false;
  if (request.emit_entry) {
    for (const ir::FunctionIdx index : storage.functions().idx_range()) {
      if (is_entry_candidate(storage, strings, storage.functions()[index])) {
        entry = index;
        break;
      }
    }
    if (request.options.freestanding) {
      for (const ir::FunctionIdx index : storage.functions().idx_range()) {
        if (storage.functions()[index.idx].meta.never_mangled &&
            strings.get(storage.functions()[index.idx].meta.name) == "_start") {
          user_start = true;
          break;
        }
      }
    }
    if (!entry.has_value() && !user_start) {
      (void)bag.emit<i18n::Key::CodegenX86Unsupported>(
          codegen::DiagCode::Unsupported, diag::Span{}, "main");
      return base::make_err(codegen::EmitError::Unsupported);
    }
  }

  // A library has no entry to prune from: every free function is a
  // root, narrowed to the surface when visibility reaches the IR.
  std::vector<ir::FunctionIdx> roots;
  if (entry.has_value()) {
    roots.push_back(*entry);
  }
  // A `#[mangle(never)]` definition is linker surface by declaration:
  // assembly or a linker script may name it without any IR reference.
  for (const ir::FunctionIdx index : storage.functions().idx_range()) {
    if (storage.functions()[index.idx].meta.never_mangled &&
        (!entry.has_value() || index != *entry)) {
      roots.push_back(index);
    }
  }
  if (!entry.has_value()) {
    std::vector<bool> parametric(storage.functions().size(), false);
    for (const ir::FunctionIdx index : storage.parametric_functions()) {
      parametric[index.idx] = true;
    }
    for (const ir::FunctionIdx index : storage.functions().idx_range()) {
      if (storage.functions()[index].meta.kind == ir::SymbolKind::Free &&
          !parametric[index.idx]) {
        roots.push_back(index);
      }
    }
  }
  std::vector<bool> reachable;
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                             "reachability", "backend");
    reachable = codegen::reachable_functions(
        storage, std::span(roots.data(), roots.size()));
  }

  // One section for the code, every function at its own offset, and the
  // patches each body's references asked for, moved by that offset.
  object::Section text{.name = ".text",
                       .bytes = {},
                       .align = 16,
                       .exec = true,
                       .alloc = true,
                       .bits = true};
  // The section grows once per body, and each growth of the byte vector
  // ran its allocation and its copy of everything the section held: a
  // floor of one arena page keeps the first bodies from pacing the
  // section through twenty of them.
  text.bytes.reserve(64 << 10);
  object::Object object;

  // The name the platform's startup reads is a wrapper's, not the
  // program's own: a `main` that returns nothing still has to answer 0,
  // and a program that calls `main` itself calls a name of its own.
  const std::string entry_symbol = ::symbol::runtime_symbol("entry");

  // One body's bytes, its symbol, and the patches its references asked
  // for, moved by the offset it landed at.
  struct EmittedBody {
    u64 offset;
    u64 size;
  };
  const bool want_assembly = request.kind == codegen::OutputKind::Assembly;
  const bool want_debug =
      request.options.debug_info != pkg::DebugInfoLevel::Off;
  const bool want_full =
      request.options.debug_info == pkg::DebugInfoLevel::Full;
  std::vector<object::DebugFunction> debug_functions;
  std::vector<object::EhFunction> eh_functions;
  std::vector<object::DebugType> debug_types;
  std::vector<object::DebugVariableInfo> debug_variables;
  if (want_full) {
    debug_types = build_debug_types(
        storage, strings, request.struct_field_names, request.target.width);
  }
  std::vector<PrintedBody> printed;
  const auto emit_body = [&](Body& body, const std::string& symbol,
                             const object::SymbolBind bind,
                             Encoded* captured = nullptr,
                             Frame* frame_capture = nullptr) -> EmittedBody {
    const Frame frame = layout_frame(body, storage, request.target.width);
    if (frame_capture != nullptr) {
      *frame_capture = frame;
    }
    allocate(body, frame);
    Encoded encoded = encode(body);
    if (captured != nullptr) {
      *captured = encoded;
    }
    const u64 at = text.bytes.size();
    text.bytes.insert(text.bytes.end(), encoded.bytes.begin(),
                      encoded.bytes.end());
    if (want_assembly) {
      printed.push_back(
          PrintedBody{symbol, body, bind, {}, at, encoded.bytes.size()});
    }
    object.symbols.push_back(object::Symbol{
        .name = symbol,
        .section = 0,
        .offset = at,
        .size = encoded.bytes.size(),
        .bind = bind,
        .type = object::SymbolType::Func,
    });
    for (Encoded::Patch& patch : encoded.patches) {
      object.relocations.push_back(object::Relocation{
          .section = 0,
          .offset = at + patch.offset,
          .type = patch.type,
          .symbol = std::move(patch.symbol),
          .addend = patch.addend,
      });
    }
    return EmittedBody{at, encoded.bytes.size()};
  };

  // The names a backtrace shows, gathered while bodies are laid out.
  struct BacktraceFunction {
    std::string symbol;
    std::string name;
    u64 size;
  };
  struct BacktraceSite {
    std::string symbol;
    i64 addend;
    std::string site;
  };
  std::vector<BacktraceFunction> backtrace_functions;
  std::vector<BacktraceSite> backtrace_sites;

  // The runtime names the selected bodies reach, which is what this
  // object has to define.
  std::vector<std::string> runtime_names;
  std::unordered_set<std::string> runtime_name_set;

  for (const ir::FunctionIdx index : storage.functions().idx_range()) {
    if (!reachable[index.idx]) {
      continue;
    }
    const ir::Function& function = storage.functions()[index];
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
        request.options.profiler, strings.get(function.meta.name), "emit-fn");
    base::Result<Body, codegen::EmitError> selected = select_function(
        SelectContext{.storage = storage,
                      .strings = strings,
                      .spans = request.instr_spans,
                      .function = function,
                      .bag = bag,
                      .width = request.target.width,
                      .rodata = rodata,
                      .overlay = request.overlay,
                      .instr_site_names = request.instr_site_names,
                      .backtrace = request.options.backtrace,
                      .record_starts = want_debug});
    if (selected.is_err()) {
      return base::make_err(std::move(selected).unwrap_err());
    }
    Body body = std::move(selected).unwrap();
    for (const std::string& name : body.symbols) {
      if (!runtime::defines(name)) {
        continue;
      }
      // A runtime piece this backend has not written yet is a refusal
      // at the construct that reached it, not an object the link
      // refuses over a name nobody carries.
      if (runtime_name_set.insert(name).second) {
        runtime_names.push_back(name);
      }
    }
    const bool exported =
        function.meta.c_export || function.meta.never_mangled ||
        (request.exported_functions.has_value() &&
         std::find(request.exported_functions->begin(),
                   request.exported_functions->end(),
                   index) != request.exported_functions->end());
    // A library's surface is named as the IR spells it: a dependent's
    // object refers to the mangled name, not this backend's private
    // numbering.
    const std::string symbol = index == entry ? entry_symbol
                               : exported
                                   ? linkable_name(function, storage, strings)
                                   : internal_symbol(index);
    Encoded encoded;
    Frame frame;
    const EmittedBody emitted = emit_body(
        body, symbol,
        exported ? object::SymbolBind::Global : object::SymbolBind::Local,
        (request.options.backtrace || want_debug) ? &encoded : nullptr,
        want_full ? &frame : nullptr);
    if (index == entry || exported) {
      // A call or a function value names a function by its IR index,
      // while an entry or an exported surface carries another spelling.
      // Give both names to the same bytes so calls inside the object
      // resolve without depending on the link.
      object.symbols.push_back(object::Symbol{
          .name = internal_symbol(index),
          .section = 0,
          .offset = emitted.offset,
          .size = emitted.size,
          .bind = object::SymbolBind::Local,
          .type = object::SymbolType::Func,
      });
    }
    if (want_assembly && !printed.empty()) {
      printed.back().aliases.push_back(internal_symbol(index));
    }
    if (request.options.backtrace) {
      std::string shown = std::string(strings.get(function.meta.path));
      if (!shown.empty()) {
        shown += "::";
      }
      shown += strings.get(function.meta.name);
      backtrace_functions.push_back(
          BacktraceFunction{symbol, shown, encoded.bytes.size()});
      for (const Body::CallSite& call : body.call_sites) {
        if (call.label < encoded.label_offsets.size()) {
          backtrace_sites.push_back(BacktraceSite{
              symbol,
              static_cast<i64>(encoded.label_offsets[call.label]) +
                  call.call_len,
              call.site});
        }
      }
    }
    if (want_debug) {
      object::DebugFunction record;
      record.symbol = symbol;
      std::string shown = std::string(strings.get(function.meta.path));
      if (!shown.empty()) {
        shown += "::";
      }
      shown += strings.get(function.meta.name);
      record.name = shown;
      record.offset = emitted.offset;
      record.size = emitted.size;
      record.external = exported;
      if (index.idx < request.func_locations.size()) {
        const codegen::SourceLocation& at = request.func_locations[index.idx];
        record.decl_file = at.file;
        record.decl_line = at.line;
      }
      std::unordered_map<u32, u64> first_at;
      for (usize at = 0; at < body.insts.size(); ++at) {
        const u32 src = body.insts[at].src;
        if (src == MInst::NO_SRC || at >= encoded.inst_offsets.size()) {
          continue;
        }
        first_at.emplace(src, encoded.inst_offsets[at]);
      }
      for (const auto& [src, at] : first_at) {
        if (src >= request.instr_locations.size()) {
          continue;
        }
        const codegen::SourceLocation& place = request.instr_locations[src];
        if (place.file == codegen::SourceLocation::NO_FILE || place.line == 0) {
          continue;
        }
        record.rows.push_back(object::DebugLineRow{.offset = at,
                                                   .file = place.file,
                                                   .line = place.line,
                                                   .column = place.column});
      }
      std::sort(record.rows.begin(), record.rows.end(),
                [](const object::DebugLineRow& left,
                   const object::DebugLineRow& right) {
                  return left.offset < right.offset;
                });
      if (!request.debug_scopes.empty()) {
        std::vector<u32> srcs;
        std::vector<u64> offsets;
        srcs.reserve(body.insts.size());
        offsets.reserve(body.insts.size());
        for (usize at = 0;
             at < body.insts.size() && at < encoded.inst_offsets.size(); ++at) {
          srcs.push_back(body.insts[at].src);
          offsets.push_back(encoded.inst_offsets[at]);
        }
        direct::ScopeLayout layout = direct::build_debug_scopes(
            srcs, offsets, record.size, index, request.debug_scopes,
            request.instr_scopes);
        record.blocks = std::move(layout.blocks);
        record.scope_map = std::move(layout.local);
      }
      object::EhFunction eh;
      eh.symbol = record.symbol;
      eh.offset = record.offset;
      eh.size = record.size;
      eh.prologue_end = record.rows.empty() ? 0 : record.rows.front().offset;
      for (usize at = 0; at < body.insts.size(); ++at) {
        if (body.insts[at].op == MOp::Ret && at < encoded.inst_offsets.size()) {
          eh.ret_offsets.push_back(encoded.inst_offsets[at]);
        }
      }
      eh_functions.push_back(std::move(eh));
      if (want_full) {
        record.signature_type = static_cast<u32>(debug_types.size());
        debug_types.push_back(build_debug_subroutine(function.meta));
        const u32 fn_position = static_cast<u32>(debug_functions.size());
        for (const codegen::DebugVariable& var : request.debug_variables) {
          if (var.function != index) {
            continue;
          }
          const auto dense = body.vreg_index.find(var.reg.idx);
          if (dense == body.vreg_index.end() ||
              dense->second >= frame.vreg_disp.size()) {
            continue;
          }
          // An alloca-backed local lives at its pointee displacement;
          // an ordinary value at its own slot's. Both count from
          // rbp; the CFA stands sixteen bytes above it.
          const i32 pointee = frame.vreg_pointee[dense->second];
          const i32 offset =
              (pointee != Frame::NO_POINTEE ? pointee
                                            : frame.vreg_disp[dense->second]) -
              16;
          // A clone's copy of a source binding names the scope the
          // source body opened, which is no block of this function's;
          // such a record reads at the subprogram scope until the
          // inline-frame work gives clones their own.
          const auto scope_found = var.scope == codegen::NO_SCOPE
                                       ? record.scope_map.end()
                                       : record.scope_map.find(var.scope);
          debug_variables.push_back(object::DebugVariableInfo{
              .function = fn_position,
              .name = std::string(strings.get(var.name)),
              .type = var.type.idx,
              .decl_file = var.decl.file,
              .decl_line = var.decl.line,
              .fbreg_offset = offset,
              .is_param = var.is_param,
              .scope = scope_found == record.scope_map.end()
                           ? ~0u
                           : scope_found->second,
          });
        }
      }
      debug_functions.push_back(std::move(record));
    }
  }

  // The runtime, for the names the program reaches. A body is built
  // before the data section is written, because the text it prints is
  // data too.
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler,
                                             "runtime", "backend");
    for (const std::string& name : runtime_names) {
      Body body = runtime::build(name, rodata,
                                 {.freestanding = request.options.freestanding,
                                  .backtrace = request.options.backtrace});
      emit_body(body, name, object::SymbolBind::Local);
    }
  }

  // The wrapper the startup calls. It hands the program's own `main`
  // the call and answers 0 when `main` returned nothing. A user
  // `_start` takes the symbol, so the wrapper has nothing to be.
  if (request.emit_entry && !user_start) {
    Body wrapper;
    wrapper.symbols.push_back(entry_symbol);
    // The C runtime enters `main` with rsp%16==8. A pushed frame pointer
    // restores the SysV alignment the call to the entry below needs;
    // the freestanding _start already enters aligned and never returns.
    if (!request.options.freestanding) {
      wrapper.insts.push_back(make_inst(MOp::Push, 8, Operand{Reg::Rbp}));
    }
    const ir::TypeIdx return_type =
        storage.functions()[*entry].meta.return_type;
    const ir::TypeTag return_tag = storage.types()[return_type.idx].tag;
    const bool returns_enum = return_tag == ir::TypeTag::Enum;
    const bool returns_void = return_tag == ir::TypeTag::Void;

    // The argument runtime reads these globals. A hosted main receives
    // the pair in registers; at the ELF entry the initial stack holds
    // argc and then the argv pointers, so the freestanding wrapper
    // gathers them from there before it touches the stack itself.
    const u32 argc = wrapper.symbols.size();
    wrapper.symbols.push_back(::symbol::runtime_symbol("sys::argc"));
    const u32 argv = wrapper.symbols.size();
    wrapper.symbols.push_back(::symbol::runtime_symbol("sys::argv"));
    const u32 environ_symbol = wrapper.symbols.size();
    wrapper.symbols.push_back(::symbol::runtime_symbol("sys::environ"));
    if (request.options.freestanding) {
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rax},
                    Operand{make_mem(Reg::Rsp, std::nullopt, 1, 0)}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rcx}, Operand{SymbolRef{argc}}));
      wrapper.insts.push_back(make_inst(
          MOp::Mov, 8, Operand{make_mem(Reg::Rcx, std::nullopt, 1, 0)},
          Operand{Reg::Rax}));
      wrapper.insts.push_back(
          make_inst(MOp::Lea, 8, Operand{Reg::Rax},
                    Operand{make_mem(Reg::Rsp, std::nullopt, 1, 8)}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rcx}, Operand{SymbolRef{argv}}));
      wrapper.insts.push_back(make_inst(
          MOp::Mov, 8, Operand{make_mem(Reg::Rcx, std::nullopt, 1, 0)},
          Operand{Reg::Rax}));
      // envp follows argv and its terminating null: rsp + 8 + (argc+1)*8.
      // argc was loaded into rax at the top of this branch and rsp still
      // points at the initial stack.
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rax},
                    Operand{make_mem(Reg::Rsp, std::nullopt, 1, 0)}));
      wrapper.insts.push_back(
          make_inst(MOp::Lea, 8, Operand{Reg::Rax},
                    Operand{make_mem(Reg::Rsp, RegRef{Reg::Rax}, 8, 16)}));
      wrapper.insts.push_back(make_inst(MOp::Mov, 8, Operand{Reg::Rcx},
                                        Operand{SymbolRef{environ_symbol}}));
      wrapper.insts.push_back(make_inst(
          MOp::Mov, 8, Operand{make_mem(Reg::Rcx, std::nullopt, 1, 0)},
          Operand{Reg::Rax}));
    } else {
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rax}, Operand{SymbolRef{argc}}));
      wrapper.insts.push_back(make_inst(
          MOp::Mov, 4, Operand{make_mem(Reg::Rax, std::nullopt, 1, 0)},
          Operand{Reg::Rdi}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rax}, Operand{SymbolRef{argv}}));
      wrapper.insts.push_back(make_inst(
          MOp::Mov, 8, Operand{make_mem(Reg::Rax, std::nullopt, 1, 0)},
          Operand{Reg::Rsi}));
      // A hosted main receives envp as its third argument.
      wrapper.insts.push_back(make_inst(MOp::Mov, 8, Operand{Reg::Rax},
                                        Operand{SymbolRef{environ_symbol}}));
      wrapper.insts.push_back(make_inst(
          MOp::Mov, 8, Operand{make_mem(Reg::Rax, std::nullopt, 1, 0)},
          Operand{Reg::Rdx}));
    }

    // An enum answer arrives in a slot the caller owns. The wrapper
    // reserves it and reads the discriminant back to pick the status.
    i64 sret_bytes = 0;
    if (returns_enum) {
      const ir::TypeLayout layout =
          storage.layout_of(return_type, request.target.width);
      sret_bytes = static_cast<i64>(ir::align_up(layout.size, 16));
      wrapper.insts.push_back(
          make_inst(MOp::Sub, 8, Operand{Reg::Rsp}, Operand{Imm{sret_bytes}}));
    }
    if (returns_enum) {
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rdi}, Operand{Reg::Rsp}));
    }
    wrapper.insts.push_back(make_inst(MOp::Call, 8, Operand{SymbolRef{0}}));

    if (returns_void) {
      wrapper.insts.push_back(
          make_inst(MOp::Xor, 4, Operand{Reg::Rax}, Operand{Reg::Rax}));
    } else if (returns_enum) {
      // A variant past the first is an error: the status is one and
      // the reason goes to stderr, the same as the other backends.
      constexpr std::string_view ERROR = "main returned Err\n";
      const std::string& message = rodata.name(rodata.intern(ERROR));
      const u32 message_id = static_cast<u32>(wrapper.symbols.size());
      wrapper.symbols.push_back(message);
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 4, Operand{Reg::Rax},
                    Operand{make_mem(Reg::Rsp, std::nullopt, 1, 0)}));
      wrapper.insts.push_back(
          make_inst(MOp::Cmp, 4, Operand{Reg::Rax}, Operand{Imm{0}}));
      const u32 is_ok = wrapper.label_count++;
      wrapper.insts.push_back(make_jcc(Cond::E, Operand{Label{is_ok}}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rdx},
                    Operand{Imm{static_cast<i64>(ERROR.size())}}));
      wrapper.insts.push_back(make_inst(MOp::Mov, 8, Operand{Reg::Rsi},
                                        Operand{SymbolRef{message_id}}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 4, Operand{Reg::Rdi}, Operand{Imm{2}}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 4, Operand{Reg::Rax}, Operand{Imm{1}}));
      wrapper.insts.push_back(make_inst(MOp::Syscall, 8));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 4, Operand{Reg::Rax}, Operand{Imm{1}}));
      const u32 join = wrapper.label_count++;
      wrapper.insts.push_back(make_inst(MOp::Jmp, 8, Operand{Label{join}}));
      MInst at_ok = make_inst(MOp::Nop, 8);
      at_ok.label = is_ok;
      wrapper.insts.push_back(at_ok);
      wrapper.insts.push_back(
          make_inst(MOp::Xor, 4, Operand{Reg::Rax}, Operand{Reg::Rax}));
      MInst at_join = make_inst(MOp::Nop, 8);
      at_join.label = join;
      wrapper.insts.push_back(at_join);
      wrapper.insts.push_back(
          make_inst(MOp::Add, 8, Operand{Reg::Rsp}, Operand{Imm{sret_bytes}}));
    }
    if (request.options.freestanding) {
      // `_start` owns the process: the answer from `main` becomes the
      // status of the exit syscall, with no startup object to return to.
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rdi}, Operand{Reg::Rax}));
      wrapper.insts.push_back(
          make_inst(MOp::Mov, 8, Operand{Reg::Rax}, Operand{Imm{60}}));
      wrapper.insts.push_back(make_inst(MOp::Syscall, 8));
    } else {
      wrapper.insts.push_back(make_inst(MOp::Pop, 8, Operand{Reg::Rbp}));
      wrapper.insts.push_back(make_inst(MOp::Ret, 8));
    }
    Encoded encoded = encode(wrapper);
    const u64 at = text.bytes.size();
    text.bytes.insert(text.bytes.end(), encoded.bytes.begin(),
                      encoded.bytes.end());
    if (want_assembly) {
      printed.push_back(
          PrintedBody{request.options.freestanding ? "_start" : "main",
                      wrapper,
                      object::SymbolBind::Global,
                      {},
                      at,
                      encoded.bytes.size()});
    }
    object.symbols.push_back(object::Symbol{
        .name = request.options.freestanding ? "_start" : "main",
        .section = 0,
        .offset = at,
        .size = encoded.bytes.size(),
        .bind = object::SymbolBind::Global,
        .type = object::SymbolType::Func,
    });
    for (Encoded::Patch& patch : encoded.patches) {
      object.relocations.push_back(object::Relocation{
          .section = 0,
          .offset = at + patch.offset,
          .type = patch.type,
          .symbol = std::move(patch.symbol),
          .addend = patch.addend,
      });
    }
  }

  // The tables a panic walk reads. Each is an array of
  // {address, text pointer, text length} with a zero address ending it.
  // They ride at the end of .text so the object's single relocation
  // section names the right segment; the strings themselves stay in
  // rodata.
  const u32 section = 0;
  while (text.bytes.size() % 8 != 0) {
    text.bytes.push_back(0);
  }
  const auto put_u64 = [&](u64 value) {
    for (u32 at = 0; at < 8; ++at) {
      text.bytes.push_back(static_cast<u8>(value >> (at * 8)));
    }
  };
  const auto put_address = [&](const std::string& symbol, i64 addend) {
    object.relocations.push_back(object::Relocation{
        .section = section,
        .offset = text.bytes.size(),
        .type = R_X86_64_64,
        .symbol = symbol,
        .addend = addend,
    });
    put_u64(0);
  };
  const auto put_text = [&](std::string_view text_bytes) {
    const std::string& name = rodata.name(rodata.intern(text_bytes));
    object.relocations.push_back(object::Relocation{
        .section = section,
        .offset = text.bytes.size(),
        .type = R_X86_64_64,
        .symbol = name,
        .addend = 0,
    });
    put_u64(0);
    put_u64(text_bytes.size());
  };

  const u64 functions_at = text.bytes.size();
  for (const BacktraceFunction& function : backtrace_functions) {
    put_address(function.symbol, 0);
    put_text(function.name);
    put_u64(function.size);
  }
  put_u64(0);
  put_u64(0);
  put_u64(0);
  put_u64(0);
  add_backtrace_symbol(object,
                       ::symbol::runtime_symbol("backtrace::funcs_array"),
                       functions_at, text.bytes.size() - functions_at);

  const u64 sites_at = text.bytes.size();
  for (const BacktraceSite& site : backtrace_sites) {
    put_address(site.symbol, site.addend);
    put_text(site.site);
    put_u64(0);  // no size: the site table is not range-checked
  }
  put_u64(0);
  put_u64(0);
  put_u64(0);
  put_u64(0);
  add_backtrace_symbol(object,
                       ::symbol::runtime_symbol("backtrace::sites_array"),
                       sites_at, text.bytes.size() - sites_at);

  object.sections.push_back(std::move(text));

  // The read-only data, after every body and runtime piece has said
  // what it names. It is the second section, which is the index its
  // symbols spell.
  if (!rodata.names().empty()) {
    object::Section data{.name = ".rodata",
                         .bytes = {},
                         .align = 1,
                         .alloc = true,
                         .bits = true};
    for (usize at = 0; at < rodata.names().size(); ++at) {
      const u64 offset = data.bytes.size();
      const std::string& bytes = rodata.bytes()[at];
      data.bytes.insert(data.bytes.end(), bytes.begin(), bytes.end());
      object.symbols.push_back(object::Symbol{
          .name = rodata.names()[at],
          .section = 1,
          .offset = offset,
          .size = bytes.size(),
          .bind = object::SymbolBind::Local,
          .type = object::SymbolType::Object,
      });
    }
    object.sections.push_back(std::move(data));
  }

  // The process arguments the entry wrapper saved, in the third section.
  // Only an object that actually uses the argument runtime carries them,
  // so a library that never asks for args leaves these to the binary.
  const bool uses_args =
      runtime_name_set.contains(::symbol::runtime_symbol("sys::arg_ptr")) ||
      runtime_name_set.contains(::symbol::runtime_symbol("sys::arg_count")) ||
      runtime_name_set.contains(::symbol::runtime_symbol("sys::environ_entry"));
  if (request.emit_entry || uses_args) {
    object::Section globals{.name = ".data",
                            .bytes = std::vector<u8>(24, 0),
                            .align = 8,
                            .write = true,
                            .alloc = true,
                            .bits = true};
    const u32 section = static_cast<u32>(object.sections.size());
    object.symbols.push_back(
        object::Symbol{.name = ::symbol::runtime_symbol("sys::argc"),
                       .section = section,
                       .offset = 0,
                       .size = 8,
                       .bind = object::SymbolBind::Global,
                       .type = object::SymbolType::Object});
    object.symbols.push_back(
        object::Symbol{.name = ::symbol::runtime_symbol("sys::argv"),
                       .section = section,
                       .offset = 8,
                       .size = 8,
                       .bind = object::SymbolBind::Global,
                       .type = object::SymbolType::Object});
    object.symbols.push_back(
        object::Symbol{.name = ::symbol::runtime_symbol("sys::environ"),
                       .section = section,
                       .offset = 16,
                       .size = 8,
                       .bind = object::SymbolBind::Global,
                       .type = object::SymbolType::Object});
    object.sections.push_back(std::move(globals));
  }

  // The names the bodies reach but this object does not carry: the
  // platform's own allocator, and whatever else a runtime body asked
  // for. They ride the symbol table as undefined, and the link resolves
  // them.
  // Own the names: inserting into object.symbols below can reallocate it,
  // invalidating any string_view that points into an existing symbol.
  std::unordered_set<std::string> carried_names;
  carried_names.reserve(object.symbols.size() + object.relocations.size());
  for (const object::Symbol& symbol : object.symbols) {
    carried_names.insert(symbol.name);
  }
  for (const object::Relocation& reloc : object.relocations) {
    if (carried_names.insert(reloc.symbol).second) {
      object.symbols.push_back(object::Symbol{
          .name = reloc.symbol,
          .section = object::Symbol::UNDEFINED,
          .bind = object::SymbolBind::Global,
      });
    }
  }

  if (want_debug) {
    object::DebugInfo info;
    info.abs_reloc_type = R_X86_64_64;
    info.types = std::move(debug_types);
    info.variables = std::move(debug_variables);
    info.files.reserve(request.debug_files.size());
    for (const str::StringPoolId id : request.debug_files) {
      info.files.emplace_back(strings.get(id));
    }
    info.functions = std::move(debug_functions);
    const u32 line_section = static_cast<u32>(object.sections.size());
    object::DebugSections sections =
        object::build_debug_sections(info, 0, line_section, line_section + 2);
    object.sections.push_back(std::move(sections.line));
    object.sections.push_back(std::move(sections.abbrev));
    object.sections.push_back(std::move(sections.info));
    for (object::Relocation& reloc : sections.relocations) {
      object.relocations.push_back(std::move(reloc));
    }
    const u32 eh_section = static_cast<u32>(object.sections.size());
    auto [eh_frame, eh_relocs] = object::build_eh_frame(
        eh_functions,
        object::EhFrameShape{.stack_pointer = 7,
                             .frame_pointer = 6,
                             .return_register = 16,
                             .return_on_stack_at_entry = true},
        R_X86_64_64, eh_section);
    object.sections.push_back(std::move(eh_frame));
    for (object::Relocation& reloc : eh_relocs) {
      object.relocations.push_back(std::move(reloc));
    }
  }

  if (want_assembly) {
    const std::string text =
        print_assembly(object, printed, request.options.asm_syntax);
    return base::make_ok(std::vector<u8>(text.begin(), text.end()));
  }
  PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(request.options.profiler, "elf64",
                                           "backend");
  return base::make_ok(object::write_elf64_x86_64(object));
}

}  // namespace codegen::direct::x86_64
