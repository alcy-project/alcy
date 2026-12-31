// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/aarch64/backend.h"

#include <algorithm>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "codegen/backend.h"
#include "codegen/capability.h"
#include "codegen/diag_code.h"
#include "codegen/direct/aarch64/allocator.h"
#include "codegen/direct/aarch64/encoder.h"
#include "codegen/direct/aarch64/entry.h"
#include "codegen/direct/aarch64/frame.h"
#include "codegen/direct/aarch64/minst.h"
#include "codegen/direct/aarch64/printer.h"
#include "codegen/direct/aarch64/rodata.h"
#include "codegen/direct/aarch64/runtime.h"
#include "codegen/direct/aarch64/selector.h"
#include "codegen/direct/backtrace_tables.h"
#include "codegen/direct/debug_types.h"
#include "codegen/function_symbols.h"
#include "codegen/object/dwarf.h"
#include "codegen/object/elf64.h"
#include "codegen/reachability.h"
#include "codegen/target.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "pkg/profile.h"
#include "symbol/mangle.h"

namespace codegen::direct::aarch64 {

bool Aarch64::supports(const codegen::OutputKind kind,
                       const codegen::Target& target) {
  return codegen::supports(ID, kind, target);
}

namespace {

// A conditional branch's displacement is 19 bits signed (a little over
// 1 MB); a conditional branch past that becomes the inverse condition
// jumping over an unconditional branch, which reaches 128 MB. Widen to
// a fixed point: each widen inserts instructions, so the layout keeps
// moving until nothing is out of range.
bool widen_far_branches(Body& body) {
  const auto is_branch = [](const MOp op) {
    return op == MOp::Bcond || op == MOp::Cbz || op == MOp::Cbnz;
  };
  const bool has_branch =
      std::any_of(body.insts.begin(), body.insts.end(), [&](const MInst& inst) {
        return is_branch(inst.op) && std::holds_alternative<Label>(inst.at(1));
      });
  if (!has_branch) {
    return true;
  }
  const u32 max_passes = static_cast<u32>(body.insts.size()) + 8;
  for (u32 pass = 0; pass < max_passes; ++pass) {
    u32 max_label = body.label_count;
    for (const MInst& inst : body.insts) {
      if (inst.label != MInst::NO_LABEL) {
        max_label = std::max(max_label, inst.label + 1);
      }
    }
    std::vector<u64> label_at(max_label, 0);
    std::vector<bool> has_label(max_label, false);
    u64 byte_at = 0;
    for (const MInst& inst : body.insts) {
      if (inst.label != MInst::NO_LABEL) {
        label_at[inst.label] = byte_at;
        has_label[inst.label] = true;
      }
      byte_at += 4;
    }
    bool widened = false;
    for (u32 i = 0; i < body.insts.size(); ++i) {
      MInst& inst = body.insts[i];
      if (!is_branch(inst.op)) {
        continue;
      }
      const Label* label = std::get_if<Label>(&inst.at(1));
      if (label == nullptr || label->id >= label_at.size() ||
          !has_label[label->id]) {
        continue;
      }
      const i64 delta =
          static_cast<i64>(label_at[label->id]) - static_cast<i64>(i) * 4;
      if (delta >= -(1 << 20) && delta < (1 << 20)) {
        continue;
      }
      // Jump over an unconditional branch to the target. The inverse of
      // the condition keeps the semantics; the inverse of a zero-test
      // is the other zero-test.
      const u32 skip = body.label_count++;
      MInst skip_nop = make_inst(MOp::Nop, 8);
      skip_nop.label = skip;
      MInst branch = inst;
      if (branch.op == MOp::Bcond) {
        branch.cond = negate(branch.cond);
      } else {
        branch.op = branch.op == MOp::Cbz ? MOp::Cbnz : MOp::Cbz;
      }
      branch.ops[1] = Operand{Label{skip}};
      MInst jump = make_inst(MOp::B, 8, Operand{*label});
      body.insts[i] = branch;
      body.insts.insert(body.insts.begin() + i + 1, jump);
      body.insts.insert(body.insts.begin() + i + 2, skip_nop);
      widened = true;
      break;
    }
    if (!widened) {
      return true;
    }
  }
  return false;
}

// The page delta between a PC-relative address load and its target, in
// pages, for the address operands of an Adrp. Arithmetic shifts on a
// signed value floor toward negative infinity, which is what the page
// math needs for negative displacements.
i64 page_delta(const i64 target, const i64 here) {
  return (target >> 12) - (here >> 12);
}

}  // namespace

base::Result<std::vector<u8>, codegen::EmitError> Aarch64::emit(
    codegen::EmitRequest request) {
  ir::Storage storage = std::move(request.storage).unwrap();
  const bool want_assembly = request.kind == codegen::OutputKind::Assembly;
  const bool want_debug =
      request.options.debug_info != pkg::DebugInfoLevel::Off;
  const bool want_full =
      request.options.debug_info == pkg::DebugInfoLevel::Full;
  std::vector<object::DebugType> debug_types;
  std::vector<object::DebugVariableInfo> debug_variables;
  if (want_full) {
    debug_types =
        build_debug_types(storage, *request.strings, request.struct_field_names,
                          request.target.width);
  }
  std::vector<bool> parametric(storage.functions().size(), false);
  for (const ir::FunctionIdx index : storage.parametric_functions()) {
    parametric[index.idx] = true;
  }

  // A binary roots reachability at its entry; a library roots it at the
  // functions its surface names, or at every free function when no
  // surface was requested.
  std::optional<ir::FunctionIdx> entry_index;
  std::vector<ir::FunctionIdx> roots;
  // A freestanding binary whose user wrote `#[mangle(never)] fn
  // _start` owns the ELF entry itself: the compiler synthesizes no
  // wrapper of the same name.
  bool user_start = false;
  if (request.emit_entry) {
    for (const ir::FunctionIdx index : storage.functions().idx_range()) {
      if (codegen::is_entry_candidate(storage, *request.strings,
                                      storage.functions()[index])) {
        entry_index = index;
        break;
      }
    }
    if (request.options.freestanding) {
      for (const ir::FunctionIdx index : storage.functions().idx_range()) {
        if (storage.functions()[index.idx].meta.never_mangled &&
            request.strings->get(storage.functions()[index.idx].meta.name) ==
                "_start") {
          user_start = true;
          break;
        }
      }
    }
    if (!entry_index.has_value() && !user_start) {
      (void)request.bag->emit<i18n::Key::CodegenAarch64Unsupported>(
          codegen::DiagCode::Unsupported, diag::Span{}, "main");
      return base::make_err(codegen::EmitError::Unsupported);
    }
    roots.push_back(*entry_index);
  }
  // A `#[mangle(never)]` definition is linker surface by declaration:
  // assembly or a linker script may name it without any IR reference.
  for (const ir::FunctionIdx index : storage.functions().idx_range()) {
    if (storage.functions()[index.idx].meta.never_mangled &&
        (!entry_index.has_value() || index != *entry_index)) {
      roots.push_back(index);
    }
  }
  if (!entry_index.has_value()) {
    for (const ir::FunctionIdx index : storage.functions().idx_range()) {
      if (storage.functions()[index].meta.kind == ir::SymbolKind::Free &&
          !parametric[index.idx]) {
        roots.push_back(index);
      }
    }
    if (request.exported_functions.has_value()) {
      const auto& surface = *request.exported_functions;
      roots.erase(
          std::remove_if(
              roots.begin(), roots.end(),
              [&](const ir::FunctionIdx index) {
                return !storage.functions()[index.idx].meta.c_export &&
                       !storage.functions()[index.idx].meta.never_mangled &&
                       std::find(surface.begin(), surface.end(), index) ==
                           surface.end();
              }),
          roots.end());
    }
  }
  const std::vector<bool> reachable = codegen::reachable_functions(
      storage, std::span(roots.data(), roots.size()));

  RoData rodata;

  struct Selected {
    u32 index = 0;
    bool is_runtime = false;
    Body body;
    Frame frame;
  };
  std::vector<Selected> functions;
  BacktraceTables tables;
  tables.enabled = request.options.backtrace;
  for (const ir::FunctionIdx index : storage.functions().idx_range()) {
    if (!reachable[index.idx] || parametric[index.idx]) {
      continue;
    }
    base::Result<Body, codegen::EmitError> selected = select_function(
        SelectContext{.storage = storage,
                      .strings = *request.strings,
                      .spans = request.instr_spans,
                      .function = storage.functions()[index],
                      .bag = *request.bag,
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
    Frame frame = layout_frame(body);
    allocate(body, frame);
    // Expand LoadAddr into an Adrp/Add pair so each half can be
    // resolved once the body's offset is known. The Addi half carries
    // the symbol; the Adrp waits on the page delta.
    std::vector<MInst> expanded;
    for (MInst& inst : body.insts) {
      if (inst.op == MOp::LoadAddr) {
        // The pair halves resolve independently: a symbol this object
        // defines turns both into immediates, and one another object
        // defines leaves a relocation on each half.
        MInst hi = make_inst(MOp::Adrp, 8, inst.ops[0], inst.ops[1]);
        hi.label = inst.label;
        hi.src = inst.src;
        expanded.push_back(hi);
        MInst lo =
            make_inst(MOp::Addi, 8, inst.ops[0], inst.ops[0], inst.ops[1]);
        lo.src = inst.src;
        expanded.push_back(lo);
      } else {
        expanded.push_back(inst);
      }
    }
    body.insts = std::move(expanded);
    if (!widen_far_branches(body)) {
      return base::make_err(codegen::EmitError::Unsupported);
    }
    if (tables.enabled) {
      tables.functions.push_back(BacktraceEntry{
          0, 0,
          std::string(
              request.strings->get(storage.functions()[index].meta.name))});
      for (const Body::CallSite& call : body.call_sites) {
        tables.sites.push_back(BacktraceEntry{0, 0, call.site});
      }
    }
    functions.push_back(Selected{index.idx, false, std::move(body), frame});
  }

  // The runtime bodies a reachable call names. They follow user code in
  // the same text, so their symbols resolve like any internal call.
  std::unordered_set<std::string> runtime_names;
  for (const Selected& selected : functions) {
    for (const std::string& symbol : selected.body.symbols) {
      if (runtime::defines(symbol)) {
        runtime_names.insert(symbol);
      }
    }
  }
  for (const std::string& name : runtime_names) {
    Body body = runtime::build(name, rodata, {.backtrace = tables.enabled});
    Frame frame = layout_frame(body);
    allocate(body, frame);
    functions.push_back(Selected{0, true, std::move(body), frame});
    functions.back().body.symbols.push_back(name);
  }

  // Lay the bodies out in module order and collect each name's address.
  std::unordered_map<std::string, i64> offsets;
  std::vector<i64> base_of(functions.size(), 0);
  i64 at = 0;
  for (u32 f = 0; f < functions.size(); ++f) {
    base_of[f] = at;
    at += static_cast<i64>(functions[f].body.insts.size()) * 4;
    if (!functions[f].is_runtime) {
      offsets[".Lfn." + std::to_string(functions[f].index)] = base_of[f];
    }
    for (const std::string& symbol : functions[f].body.symbols) {
      if (runtime::defines(symbol)) {
        offsets[symbol] = base_of[f];
      }
    }
    if (!functions[f].is_runtime && entry_index.has_value() &&
        functions[f].index == entry_index->idx) {
      offsets["main"] = base_of[f];
    }
  }

  const i64 start_at = at;
  EntryBody entry;
  if (request.emit_entry && !user_start) {
    entry =
        build_entry(storage.functions()[*entry_index], storage,
                    request.target.width, rodata, request.options.freestanding);
  }

  for (u32 f = 0, b = 0; f < functions.size(); ++f) {
    if (functions[f].is_runtime) {
      continue;
    }
    if (b < tables.functions.size()) {
      tables.functions[b].offset = base_of[f];
      tables.functions[b].size =
          static_cast<u64>(functions[f].body.insts.size()) * 4;
      ++b;
    }
  }

  // Now that function offsets are known, resolve the entry's call and
  // message address. The Bl carries a zero placeholder the entry's own
  // resolution fills in; both halves of the message address resolve to
  // immediates.
  if (request.emit_entry && !user_start) {
    const i64 target = offsets.at("main");
    const i64 here = start_at + static_cast<i64>(entry.call_at) * 4;
    entry.insts[entry.call_at].ops[0] = Operand{Imm{target - here}};
  }

  // String literals live at the end of .text so their byte offsets are
  // in the same address space as the code that names them.
  const u64 entry_bytes = static_cast<u64>(entry.insts.size()) * 4;
  const u64 table_start = (static_cast<u64>(at) + entry_bytes + 7) & ~7ull;
  u64 after_table = table_start;
  u64 sites_start = table_start;
  if (tables.enabled) {
    offsets[::symbol::runtime_symbol("backtrace::text_base")] = 0;
    offsets[::symbol::runtime_symbol("backtrace::funcs_array")] =
        static_cast<i64>(table_start);
    after_table += tables.functions_size();
    sites_start = after_table;
    offsets[::symbol::runtime_symbol("backtrace::sites_array")] =
        static_cast<i64>(sites_start);
    after_table += tables.sites_size();
  }
  if (!rodata.names().empty()) {
    u64 rodata_at = tables.enabled
                        ? after_table
                        : (static_cast<u64>(at) + entry_bytes + 7) & ~7ull;
    for (u32 i = 0; i < rodata.names().size(); ++i) {
      offsets[rodata.names()[i]] = static_cast<i64>(rodata_at);
      rodata_at += (rodata.bytes()[i].size() + 7) & ~7ull;
    }
  }

  if (entry.message_at.has_value() && entry.err_index.has_value()) {
    const i64 target = offsets[rodata.names()[*entry.err_index]];
    const i64 here = start_at + static_cast<i64>(*entry.message_at) * 4;
    entry.insts[*entry.message_at].ops[1] =
        Operand{Imm{page_delta(target, here)}};
    auto& addi = entry.insts[*entry.message_at + 1];
    addi.ops[2] = Operand{Imm{target & 0xfff}};
  }

  // A call or an address pair names a symbol in its own body's table.
  // A defined name resolves to an immediate; an external name survives
  // as a relocation the encoder writes at its own site.
  for (u32 f = 0; f < functions.size(); ++f) {
    Body& body = functions[f].body;
    for (u32 i = 0; i < body.insts.size(); ++i) {
      MInst& inst = body.insts[i];
      for (Operand& operand : inst.ops) {
        const SymbolRef* symbol = std::get_if<SymbolRef>(&operand);
        if (symbol == nullptr || symbol->id >= body.symbols.size()) {
          continue;
        }
        const std::string& name = body.symbols[symbol->id];
        auto found = offsets.find(name);
        if (found == offsets.end()) {
          // An external name survives as a relocation; the encoder emits
          // a placeholder the linker fills in. A runtime body is always
          // linked in, so it must already be in the offsets.
          if (runtime::defines(name)) {
            return base::make_err(codegen::EmitError::Unsupported);
          }
          continue;
        }
        const i64 here = base_of[f] + static_cast<i64>(i) * 4;
        const i64 target = found->second;
        if (inst.op == MOp::Bl) {
          operand = Operand{Imm{target - here}};
        } else if (inst.op == MOp::Adrp) {
          operand = Operand{Imm{page_delta(target, here)}};
        } else if (inst.op == MOp::Addi && &operand == &inst.ops[2]) {
          // The low half of an Adrp/Addi address pair: the page part of
          // the displacement was the Adrp's to carry, this word carries
          // the remainder within the page.
          operand = Operand{Imm{target & 0xfff}};
          if (i > 0 && body.insts[i - 1].op == MOp::Adrp) {
            const i64 adrp_at = here - 4;
            body.insts[i - 1].ops[1] =
                Operand{Imm{page_delta(target, adrp_at)}};
          }
        }
      }
    }
  }

  std::vector<u32> function_label_base(functions.size(), 0);
  // Each body's SymbolRef ids index its own table, so the concatenated
  // body needs the same base offsetting the labels get.
  std::vector<u32> function_symbol_base(functions.size(), 0);
  u32 symbol_base = 0;
  for (u32 f = 0; f < functions.size(); ++f) {
    function_symbol_base[f] = symbol_base;
    symbol_base += static_cast<u32>(functions[f].body.symbols.size());
  }
  std::vector<PrintedBody> printed;
  Body whole;
  std::vector<u32> whole_start(functions.size(), 0);
  u32 label_base = 0;
  for (u32 fi = 0; fi < functions.size(); ++fi) {
    Selected& selected = functions[fi];
    function_label_base[fi] = label_base;
    whole_start[fi] = static_cast<u32>(whole.insts.size());
    for (MInst& inst : selected.body.insts) {
      if (inst.label != MInst::NO_LABEL) {
        inst.label += label_base;
      }
      for (Operand& operand : inst.ops) {
        if (Label* label = std::get_if<Label>(&operand); label != nullptr) {
          label->id += label_base;
        }
        if (SymbolRef* symbol = std::get_if<SymbolRef>(&operand);
            symbol != nullptr) {
          symbol->id += function_symbol_base[fi];
        }
      }
    }
    for (const MInst& inst : selected.body.insts) {
      if (inst.label != MInst::NO_LABEL && inst.label >= label_base) {
        label_base = inst.label + 1;
      }
    }
    for (const MInst& inst : selected.body.insts) {
      for (const Operand& operand : inst.ops) {
        if (const Label* label = std::get_if<Label>(&operand);
            label != nullptr && label->id >= label_base) {
          label_base = label->id + 1;
        }
      }
    }
    if (want_assembly) {
      const std::string symbol =
          functions[fi].is_runtime
              ? functions[fi].body.symbols.back()
              : codegen::linkable_name(storage.functions()[functions[fi].index],
                                       storage, *request.strings);
      printed.push_back(
          PrintedBody{symbol, functions[fi].body,
                      functions[fi].is_runtime ? object::SymbolBind::Local
                                               : object::SymbolBind::Global,
                      static_cast<u64>(base_of[fi]),
                      static_cast<u64>(functions[fi].body.insts.size() * 4)});
    }
    // The encoder resolves symbol operands through Body::symbols; carry
    // each function's table into the concatenated body so external names
    // can survive as relocations. Ids were offset above to match.
    whole.symbols.insert(whole.symbols.end(), selected.body.symbols.begin(),
                         selected.body.symbols.end());
    whole.insts.insert(whole.insts.end(), selected.body.insts.begin(),
                       selected.body.insts.end());
  }
  whole.label_count = label_base;
  for (MInst& inst : entry.insts) {
    if (inst.label != MInst::NO_LABEL) {
      inst.label += label_base;
    }
    for (Operand& operand : inst.ops) {
      if (Label* label = std::get_if<Label>(&operand); label != nullptr) {
        label->id += label_base;
      }
    }
  }
  whole.label_count = label_base + entry.labels;
  if (want_assembly && request.emit_entry && !user_start) {
    Body entry_body;
    entry_body.insts = entry.insts;
    printed.push_back(PrintedBody{
        request.options.freestanding ? "_start" : "main", entry_body,
        object::SymbolBind::Global, static_cast<u64>(start_at),
        static_cast<u64>(entry.insts.size() * 4)});
  }
  whole.insts.insert(whole.insts.end(), entry.insts.begin(), entry.insts.end());
  Encoded code = encode(whole);
  for (u32 fi = 0, si = 0; fi < functions.size(); ++fi) {
    for (const Body::CallSite& call : functions[fi].body.call_sites) {
      if (si >= tables.sites.size()) {
        break;
      }
      const u32 label = call.label + function_label_base[fi];
      if (label < code.label_offsets.size()) {
        tables.sites[si].offset =
            static_cast<i64>(code.label_offsets[label]) + 4;
      }
      ++si;
    }
  }

  object::Object object;
  // The text section is page aligned so an Adrp's page math, which the
  // linker resolves against the section's runtime address, agrees with
  // the offset arithmetic the resolution pass used.
  object::Section text{.name = ".text",
                       .bytes = std::move(code.bytes),
                       .align = 4096,
                       .exec = true,
                       .alloc = true,
                       .bits = true};
  emit_tables(tables, table_start, sites_start, text.bytes, object);
  // String literals live at the end of .text so their byte offsets are
  // in the same address space as the code that names them.
  for (const std::string& bytes : rodata.bytes()) {
    while (text.bytes.size() % 8 != 0) {
      text.bytes.push_back(0);
    }
    text.bytes.insert(text.bytes.end(), bytes.begin(), bytes.end());
  }
  if (request.emit_entry && !user_start) {
    object.symbols.push_back(object::Symbol{
        .name = request.options.freestanding ? "_start" : "main",
        .section = 0,
        .offset = static_cast<u64>(start_at),
        .size = static_cast<u64>(entry.insts.size() * 4),
        .bind = object::SymbolBind::Global,
        .type = object::SymbolType::Func,
    });
  } else {
    const std::span<const ir::FunctionIdx> surface =
        request.exported_functions.has_value()
            ? *request.exported_functions
            : std::span<const ir::FunctionIdx>{};
    for (u32 f = 0; f < functions.size(); ++f) {
      const bool in_surface =
          !surface.empty() &&
          std::find(surface.begin(), surface.end(),
                    ir::FunctionIdx{functions[f].index}) != surface.end();
      if (functions[f].is_runtime) {
        continue;
      }
      if (!in_surface &&
          !storage.functions()[functions[f].index].meta.c_export &&
          !storage.functions()[functions[f].index].meta.never_mangled) {
        continue;
      }
      const u64 size = f + 1 < functions.size()
                           ? static_cast<u64>(base_of[f + 1] - base_of[f])
                           : static_cast<u64>(at - base_of[f]);
      object.symbols.push_back(object::Symbol{
          .name =
              codegen::linkable_name(storage.functions()[functions[f].index],
                                     storage, *request.strings),
          .section = 0,
          .offset = static_cast<u64>(base_of[f]),
          .size = size,
          .bind = object::SymbolBind::Global,
          .type = object::SymbolType::Func,
      });
    }
  }

  // External names survive as symbol patches. Turn each patch into an
  // ELF relocation at its own site and declare the undefined symbol
  // once, so the linker supplies the address to every caller.
  std::unordered_set<std::string> defined;
  for (const object::Symbol& symbol : object.symbols) {
    defined.insert(symbol.name);
  }
  std::unordered_set<std::string> declared;
  for (const Encoded::Patch& patch : code.patches) {
    if (patch.symbol.empty() || defined.count(patch.symbol) != 0) {
      continue;
    }
    object.relocations.push_back(object::Relocation{
        .section = 0,
        .offset = patch.offset,
        .type = patch.type,
        .symbol = patch.symbol,
        .addend = 0,
    });
    if (declared.insert(patch.symbol).second) {
      object.symbols.push_back(object::Symbol{
          .name = patch.symbol,
          .section = object::Symbol::UNDEFINED,
          .offset = 0,
          .size = 0,
          .bind = object::SymbolBind::Global,
          .type = object::SymbolType::Notype,
      });
    }
  }

  object.sections.push_back(std::move(text));

  if (want_debug) {
    std::vector<object::DebugFunction> debug_functions;
    std::vector<object::EhFunction> eh_functions;
    for (u32 fi = 0; fi < functions.size(); ++fi) {
      if (functions[fi].is_runtime) {
        continue;
      }
      const ir::FunctionIdx index{functions[fi].index};
      const ir::Function& function = storage.functions()[index];
      object::DebugFunction record;
      record.symbol = ".Lfn." + std::to_string(index.idx);
      std::string shown = std::string(request.strings->get(function.meta.path));
      if (!shown.empty()) {
        shown += "::";
      }
      shown += request.strings->get(function.meta.name);
      record.name = shown;
      record.offset = static_cast<u64>(base_of[fi]);
      record.size = static_cast<u64>(functions[fi].body.insts.size()) * 4;
      record.external = function.meta.c_export || function.meta.never_mangled ||
                        (request.exported_functions.has_value() &&
                         std::find(request.exported_functions->begin(),
                                   request.exported_functions->end(),
                                   index) != request.exported_functions->end());
      if (index.idx < request.func_locations.size()) {
        const codegen::SourceLocation& at = request.func_locations[index.idx];
        record.decl_file = at.file;
        record.decl_line = at.line;
      }
      std::unordered_map<u32, u64> first_at;
      const u32 begin = whole_start[fi];
      const u32 count = static_cast<u32>(functions[fi].body.insts.size());
      for (u32 at = begin; at < begin + count && at < whole.insts.size();
           ++at) {
        const u32 src = whole.insts[at].src;
        if (src == MInst::NO_SRC || at >= code.inst_offsets.size()) {
          continue;
        }
        first_at.emplace(src,
                         code.inst_offsets[at] - static_cast<u64>(base_of[fi]));
      }
      for (const auto& [src, offset] : first_at) {
        if (src >= request.instr_locations.size()) {
          continue;
        }
        const codegen::SourceLocation& place = request.instr_locations[src];
        if (place.file == codegen::SourceLocation::NO_FILE || place.line == 0) {
          continue;
        }
        record.rows.push_back(object::DebugLineRow{.offset = offset,
                                                   .file = place.file,
                                                   .line = place.line,
                                                   .column = place.column});
      }
      std::sort(record.rows.begin(), record.rows.end(),
                [](const object::DebugLineRow& left,
                   const object::DebugLineRow& right) {
                  return left.offset < right.offset;
                });
      if (want_full && !request.debug_scopes.empty()) {
        std::vector<u32> srcs;
        std::vector<u64> offsets;
        srcs.reserve(count);
        offsets.reserve(count);
        for (u32 at = begin; at < begin + count && at < whole.insts.size();
             ++at) {
          srcs.push_back(whole.insts[at].src);
          offsets.push_back(code.inst_offsets[at] -
                            static_cast<u64>(base_of[fi]));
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
      for (u32 at = begin; at < begin + count && at < whole.insts.size();
           ++at) {
        if (whole.insts[at].op == MOp::Ret && at < code.inst_offsets.size()) {
          eh.ret_offsets.push_back(code.inst_offsets[at] -
                                   static_cast<u64>(base_of[fi]));
        }
      }
      eh_functions.push_back(std::move(eh));
      if (want_full) {
        record.signature_type = static_cast<u32>(debug_types.size());
        debug_types.push_back(build_debug_subroutine(function.meta));
        const u32 fn_position = static_cast<u32>(debug_functions.size());
        const Frame& frame = functions[fi].frame;
        for (const codegen::DebugVariable& var : request.debug_variables) {
          if (var.function != index) {
            continue;
          }
          const auto dense = functions[fi].body.vreg_index.find(var.reg.idx);
          if (dense == functions[fi].body.vreg_index.end() ||
              dense->second >= frame.vreg_disp.size()) {
            continue;
          }
          // A clone's copy of a source binding names the scope the
          // source body opened, which is no block of this function's;
          // such a record reads at the subprogram scope.
          const auto scope_found = var.scope == codegen::NO_SCOPE
                                       ? record.scope_map.end()
                                       : record.scope_map.find(var.scope);
          debug_variables.push_back(object::DebugVariableInfo{
              .function = fn_position,
              .name = std::string(request.strings->get(var.name)),
              .type = var.type.idx,
              .decl_file = var.decl.file,
              .decl_line = var.decl.line,
              // Slots count from sp; the CFA stands frame.size above it.
              .fbreg_offset =
                  frame.vreg_disp[dense->second] - static_cast<i32>(frame.size),
              .is_param = var.is_param,
              .scope = scope_found == record.scope_map.end()
                           ? ~0u
                           : scope_found->second,
          });
        }
      }
      object.symbols.push_back(object::Symbol{
          .name = record.symbol,
          .section = 0,
          .offset = record.offset,
          .size = record.size,
          .bind = object::SymbolBind::Local,
          .type = object::SymbolType::Func,
      });
      debug_functions.push_back(std::move(record));
    }
    object::DebugInfo info;
    info.abs_reloc_type = R_AARCH64_ABS64;
    info.types = std::move(debug_types);
    info.variables = std::move(debug_variables);
    info.files.reserve(request.debug_files.size());
    for (const str::StringPoolId id : request.debug_files) {
      info.files.emplace_back(request.strings->get(id));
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
        object::EhFrameShape{.stack_pointer = 31,
                             .frame_pointer = 29,
                             .return_register = 30,
                             .return_on_stack_at_entry = false},
        R_AARCH64_ABS64, eh_section);
    object.sections.push_back(std::move(eh_frame));
    for (object::Relocation& reloc : eh_relocs) {
      object.relocations.push_back(std::move(reloc));
    }
  }

  if (want_assembly) {
    const std::string text = print_assembly(object, printed);
    return base::make_ok(std::vector<u8>(text.begin(), text.end()));
  }
  return base::make_ok(object::write_elf64(object, object::Machine::Aarch64));
}

}  // namespace codegen::direct::aarch64
