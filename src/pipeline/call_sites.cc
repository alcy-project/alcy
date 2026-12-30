// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/call_sites.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "codegen/backend.h"
#include "diag/render.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "lowering/lowering.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"

namespace pipeline {

std::vector<str::StringPoolId> render_instr_sites(
    PipelineContext& ctx,
    std::span<const diag::Span> spans) {
  std::vector<str::StringPoolId> out(spans.size(), str::EMPTY_STRING_ID);
  // The spans in source order, so one LineCursor answers them in a pass:
  // a position lookup walks from where the last one stopped, and a
  // per-span walk from the top of the text was the bulk of a checked
  // build's site rendering - tens of thousands of spans, each re-counted
  // every line of the file from byte zero.
  std::vector<u32> order;
  order.reserve(spans.size());
  for (u32 at = 0; at < spans.size(); ++at) {
    if (spans[at].file != source::UNKNOWN_FILE) {
      order.push_back(at);
    }
  }
  // The spans the lowering recorded are already in file-then-offset
  // order when the lowering ran in source order, which the usual build
  // does: an O(n) check keeps the O(n log n) sort off that path, and
  // the sort itself stays for the orders that need it.
  const auto by_position = [&](u32 left, u32 right) {
    if (spans[left].file != spans[right].file) {
      return spans[left].file < spans[right].file;
    }
    return spans[left].offset < spans[right].offset;
  };
  if (!std::is_sorted(order.begin(), order.end(), by_position)) {
    std::sort(order.begin(), order.end(), by_position);
  }
  diag::LineCursor cursor;
  for (const u32 at : order) {
    const diag::Span& span = spans[at];
    const std::optional<std::string_view> name = ctx.sources.name(span.file);
    const std::optional<std::string_view> bytes = ctx.sources.bytes(span.file);
    if (!name.has_value() || !bytes.has_value()) {
      continue;
    }
    const diag::LineColumn position = cursor.locate(*bytes, span.offset);
    // The site spelling is always "name:line:column": assembled in a
    // stack buffer, with the numbers through to_chars, so a span costs
    // no allocation and no format call.
    char site[256];
    char* into = site;
    const usize name_len = std::min(name->size(), sizeof(site) - 32);
    into = static_cast<char*>(std::memcpy(into, name->data(), name_len)) +
           name_len;
    *into++ = ':';
    into = std::to_chars(into, site + sizeof(site), position.line).ptr;
    *into++ = ':';
    into = std::to_chars(into, site + sizeof(site), position.column).ptr;
    const std::optional<str::StringPoolId> id = ctx.strings.intern_copied(
        std::string_view(site, static_cast<usize>(into - site)));
    out[at] = id.value_or(str::EMPTY_STRING_ID);
  }
  return out;
}

DebugLocations render_debug_locations(PipelineContext& ctx,
                                      const lowering::LoweredPackage& package) {
  DebugLocations out;
  const ir::Storage& storage = *package.storage;
  out.instr.assign(storage.instrs().size(), codegen::SourceLocation{});
  out.funcs.assign(storage.functions().size(), codegen::SourceLocation{});
  // An instruction's lexical scope is the innermost scope whose span
  // contains its own. The scopes are package rows, so the work is one
  // containment pass; the backends read the answer, never the spans.
  out.instr_scopes.assign(storage.instrs().size(), codegen::NO_SCOPE);
  for (usize i = 0;
       i < out.instr_scopes.size() && i < package.instr_spans.size(); ++i) {
    const diag::Span& at = package.instr_spans[i];
    if (at.file == source::UNKNOWN_FILE) {
      continue;
    }
    u32 best = codegen::NO_SCOPE;
    for (u32 scope = 0; scope < package.debug_scopes.size(); ++scope) {
      const lowering::LoweredPackage::DebugScope& row =
          package.debug_scopes[scope];
      if (row.span.file != at.file || row.span.offset > at.offset ||
          at.offset >= row.span.offset + row.span.length) {
        continue;
      }
      if (best == codegen::NO_SCOPE ||
          row.span.offset >= package.debug_scopes[best].span.offset) {
        best = scope;
      }
    }
    out.instr_scopes[i] = best;
  }

  // Every span that needs a position, in one sorted pass so a single
  // cursor answers them all.
  struct Ref {
    const diag::Span* span;
    codegen::SourceLocation* out;
  };
  std::vector<codegen::SourceLocation> var_decls(package.debug_vars.size(),
                                                 codegen::SourceLocation{});
  std::vector<Ref> refs;
  refs.reserve(package.instr_spans.size() + package.func_spans.size() +
               package.debug_vars.size());
  const usize instr_count =
      std::min(package.instr_spans.size(), out.instr.size());
  for (usize i = 0; i < instr_count; ++i) {
    refs.push_back(Ref{&package.instr_spans[i], &out.instr[i]});
  }
  const usize func_count =
      std::min(package.func_spans.size(), out.funcs.size());
  for (usize i = 0; i < func_count; ++i) {
    refs.push_back(Ref{&package.func_spans[i], &out.funcs[i]});
  }
  for (usize i = 0; i < package.debug_vars.size(); ++i) {
    refs.push_back(Ref{&package.debug_vars[i].decl, &var_decls[i]});
  }
  std::vector<Ref> live;
  live.reserve(refs.size());
  for (const Ref& ref : refs) {
    if (ref.span->file != source::UNKNOWN_FILE) {
      live.push_back(ref);
    }
  }
  const auto by_position = [](const Ref& left, const Ref& right) {
    if (left.span->file != right.span->file) {
      return left.span->file < right.span->file;
    }
    return left.span->offset < right.span->offset;
  };
  if (!std::is_sorted(live.begin(), live.end(), by_position)) {
    std::sort(live.begin(), live.end(), by_position);
  }
  std::vector<u32> file_index(ctx.sources.file_count(),
                              codegen::SourceLocation::NO_FILE);
  diag::LineCursor cursor;
  for (const Ref& ref : live) {
    const source::FileId file = ref.span->file;
    if (file >= file_index.size()) {
      continue;
    }
    const std::optional<std::string_view> bytes = ctx.sources.bytes(file);
    if (!bytes.has_value()) {
      continue;
    }
    u32& slot = file_index[file];
    if (slot == codegen::SourceLocation::NO_FILE) {
      const std::optional<std::string_view> name = ctx.sources.name(file);
      if (!name.has_value()) {
        continue;
      }
      const std::optional<str::StringPoolId> id =
          ctx.strings.intern_copied(*name);
      if (!id.has_value()) {
        continue;
      }
      slot = static_cast<u32>(out.files.size());
      out.files.push_back(*id);
    }
    const diag::LineColumn position = cursor.locate(*bytes, ref.span->offset);
    *ref.out = codegen::SourceLocation{slot, position.line, position.column};
  }

  // The scopes' DIE positions ride the same file table; the span's
  // start is where the block's DIE hangs.
  out.scopes.reserve(package.debug_scopes.size());
  for (const lowering::LoweredPackage::DebugScope& scope :
       package.debug_scopes) {
    codegen::DebugScope row{
        .function = scope.function,
        .parent = scope.parent,
        .at = codegen::SourceLocation{},
    };
    if (scope.span.file != source::UNKNOWN_FILE &&
        scope.span.file < file_index.size() &&
        file_index[scope.span.file] != codegen::SourceLocation::NO_FILE) {
      const std::optional<std::string_view> bytes =
          ctx.sources.bytes(scope.span.file);
      if (bytes.has_value()) {
        const diag::LineColumn at =
            diag::line_column(*bytes, scope.span.offset);
        row.at = codegen::SourceLocation{file_index[scope.span.file], at.line,
                                         at.column};
      }
    }
    out.scopes.push_back(row);
  }

  // A variable belongs to the function whose body defines its
  // register.
  std::vector<ir::FunctionIdx> reg_function(storage.registers().size(),
                                            ir::FunctionIdx::invalid());
  for (const ir::FunctionIdx fn : storage.functions().idx_range()) {
    for (const ir::BlockIdx block : storage.functions()[fn].blocks) {
      for (const ir::InstructionIdx instr : storage.blocks()[block].instrs) {
        const ir::RegisterIdx dst = storage.instrs()[instr].dst;
        if (dst.is_valid() && dst.idx < reg_function.size()) {
          reg_function[dst.idx] = fn;
        }
      }
    }
  }
  for (usize i = 0; i < package.debug_vars.size(); ++i) {
    const lowering::LoweredPackage::DebugVar& var = package.debug_vars[i];
    if (!var.addr.is_valid() || var.addr.idx >= reg_function.size()) {
      continue;
    }
    const ir::FunctionIdx fn = reg_function[var.addr.idx];
    if (!fn.is_valid()) {
      continue;
    }
    const std::optional<str::StringPoolId> id =
        ctx.strings.intern_copied(var.name);
    if (!id.has_value()) {
      continue;
    }
    out.vars.push_back(codegen::DebugVariable{
        fn, var.addr, var.type, *id, var_decls[i], var.is_param, var.scope});
  }
  out.struct_fields.assign(package.struct_field_names.size(), {});
  for (usize i = 0; i < package.struct_field_names.size(); ++i) {
    out.struct_fields[i].reserve(package.struct_field_names[i].size());
    for (const std::string_view name : package.struct_field_names[i]) {
      out.struct_fields[i].push_back(
          ctx.strings.intern_copied(name).value_or(str::EMPTY_STRING_ID));
    }
  }
  out.struct_field_spans.reserve(out.struct_fields.size());
  for (const std::vector<str::StringPoolId>& names : out.struct_fields) {
    out.struct_field_spans.emplace_back(names);
  }
  return out;
}

}  // namespace pipeline
