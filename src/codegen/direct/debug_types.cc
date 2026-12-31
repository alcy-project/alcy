// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "codegen/direct/debug_types.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "codegen/backend.h"
#include "codegen/object/dwarf.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"

namespace codegen::direct {

namespace {

// The DWARF base-type encodings (DW_ATE_*) this builder writes.
constexpr u8 ATE_BOOLEAN = 0x02;
constexpr u8 ATE_FLOAT = 0x04;
constexpr u8 ATE_SIGNED = 0x05;
constexpr u8 ATE_UNSIGNED = 0x07;
constexpr u8 ATE_UNSIGNED_CHAR = 0x08;

struct Builder {
  const ir::Storage& storage;
  const ir::SymbolTable& strings;
  std::span<const std::span<const str::StringPoolId>> field_names;
  ir::PointerWidth width;
  std::vector<object::DebugType> types;
  std::vector<char> done;
  // Types naming a type parameter or a compile-time argument have
  // no layout to ask for; their records carry zero sizes instead.
  std::vector<char> tainted;
  u32 unspecified = 0;

  u32 extra(object::DebugType type) {
    types.push_back(std::move(type));
    return static_cast<u32>(types.size() - 1);
  }

  u32 unspecified_type() {
    if (unspecified == 0) {
      object::DebugType type;
      type.kind = object::DebugType::Kind::Unspecified;
      unspecified = extra(std::move(type));
    }
    return unspecified;
  }

  void basic(u32 idx, std::string_view name, u64 bits, u8 encoding) {
    object::DebugType& type = types[idx];
    type.kind = object::DebugType::Kind::Basic;
    type.name = std::string(name);
    type.size_bits = bits;
    type.align_bits = static_cast<u32>(bits);
    type.encoding = encoding;
  }

  void pointer(u32 idx, u32 pointee, u64 ptr_bits) {
    object::DebugType& type = types[idx];
    type.kind = object::DebugType::Kind::Pointer;
    type.base = pointee;
    type.size_bits = ptr_bits;
    type.align_bits = static_cast<u32>(ptr_bits);
  }

  void sized(u32 idx) {
    if (tainted[idx] != 0) {
      types[idx].size_bits = 0;
      types[idx].align_bits = 0;
      return;
    }
    const ir::TypeLayout layout = storage.layout_of(ir::TypeIdx(idx), width);
    types[idx].size_bits = layout.size * 8;
    types[idx].align_bits = static_cast<u32>(layout.align * 8);
  }

  void build(u32 idx) {
    if (done[idx] != 0) {
      return;
    }
    done[idx] = 1;
    object::DebugType& out = types[idx];
    const ir::TypeNode& node = storage.types()[ir::TypeIdx(idx)];
    const u64 ptr_bits =
        static_cast<u64>(width == ir::PointerWidth::W64 ? 8 : 4) * 8;
    switch (node.tag) {
      case ir::TypeTag::Void:
      case ir::TypeTag::Never:
      case ir::TypeTag::Error:
        out.kind = object::DebugType::Kind::Unspecified;
        return;
      case ir::TypeTag::Param:
      case ir::TypeTag::Const:
        tainted[idx] = 1;
        out.kind = object::DebugType::Kind::Unspecified;
        return;
      case ir::TypeTag::I1: basic(idx, "bool", 8, ATE_BOOLEAN); return;
      case ir::TypeTag::I8: basic(idx, "i8", 8, ATE_SIGNED); return;
      case ir::TypeTag::I16: basic(idx, "i16", 16, ATE_SIGNED); return;
      case ir::TypeTag::I32: basic(idx, "i32", 32, ATE_SIGNED); return;
      case ir::TypeTag::I64: basic(idx, "i64", 64, ATE_SIGNED); return;
      case ir::TypeTag::U8: basic(idx, "u8", 8, ATE_UNSIGNED); return;
      case ir::TypeTag::U16: basic(idx, "u16", 16, ATE_UNSIGNED); return;
      case ir::TypeTag::U32: basic(idx, "u32", 32, ATE_UNSIGNED); return;
      case ir::TypeTag::U64: basic(idx, "u64", 64, ATE_UNSIGNED); return;
      case ir::TypeTag::F32: basic(idx, "f32", 32, ATE_FLOAT); return;
      case ir::TypeTag::F64: basic(idx, "f64", 64, ATE_FLOAT); return;
      case ir::TypeTag::Char: basic(idx, "char", 8, ATE_UNSIGNED_CHAR); return;
      case ir::TypeTag::Rune: basic(idx, "rune", 32, ATE_UNSIGNED); return;
      case ir::TypeTag::Isize:
        basic(idx, "isize", ptr_bits, ATE_SIGNED);
        return;
      case ir::TypeTag::Usize:
        basic(idx, "usize", ptr_bits, ATE_UNSIGNED);
        return;
      case ir::TypeTag::Ptr: pointer(idx, unspecified_type(), ptr_bits); return;
      case ir::TypeTag::Ref:
      case ir::TypeTag::MutRef:
      case ir::TypeTag::RawPtr:
      case ir::TypeTag::RawMutPtr: {
        // The pre-interned pointer spellings carry no payload row;
        // they read as pointers to nothing in particular.
        if (node.as_ref().idx >= storage.ref_types().size()) {
          pointer(idx, unspecified_type(), ptr_bits);
          return;
        }
        const u32 pointee = storage.ref_types()[node.as_ref()].pointee.idx;
        build(pointee);
        pointer(idx, pointee, ptr_bits);
        return;
      }
      case ir::TypeTag::Str: {
        sized(idx);
        out.kind = object::DebugType::Kind::Struct;
        out.name = "str";
        const u32 u8_type = ir::primitive_idx(ir::TypeTag::U8).idx;
        build(u8_type);
        object::DebugType ptr;
        ptr.kind = object::DebugType::Kind::Pointer;
        ptr.base = u8_type;
        ptr.size_bits = ptr_bits;
        ptr.align_bits = static_cast<u32>(ptr_bits);
        const u32 ptr_type = extra(std::move(ptr));
        const u32 len_type = ir::primitive_idx(ir::TypeTag::Usize).idx;
        build(len_type);
        out.members = {
            object::DebugType::Member{
                .name = "ptr", .type = ptr_type, .offset_bits = 0},
            object::DebugType::Member{
                .name = "len", .type = len_type, .offset_bits = ptr_bits},
        };
        return;
      }
      case ir::TypeTag::Slice: {
        const u32 elem = storage.slice_types()[node.as_slice()].element.idx;
        build(elem);
        sized(idx);
        out.kind = object::DebugType::Kind::Struct;
        object::DebugType ptr;
        ptr.kind = object::DebugType::Kind::Pointer;
        ptr.base = elem;
        ptr.size_bits = ptr_bits;
        ptr.align_bits = static_cast<u32>(ptr_bits);
        const u32 ptr_type = extra(std::move(ptr));
        const u32 len_type = ir::primitive_idx(ir::TypeTag::Usize).idx;
        build(len_type);
        out.members = {
            object::DebugType::Member{
                .name = "ptr", .type = ptr_type, .offset_bits = 0},
            object::DebugType::Member{
                .name = "len", .type = len_type, .offset_bits = ptr_bits},
        };
        return;
      }
      case ir::TypeTag::Array: {
        const ir::ArrayType& array = storage.array_types()[node.as_array()];
        build(array.element.idx);
        tainted[idx] = tainted[array.element.idx];
        sized(idx);
        out.kind = object::DebugType::Kind::Array;
        out.base = array.element.idx;
        out.count = array.count;
        return;
      }
      case ir::TypeTag::Struct: {
        const ir::StructType& shape = storage.struct_types()[node.as_struct()];
        for (const ir::TypeIdx field_type : shape.fields) {
          build(field_type.idx);
          tainted[idx] =
              static_cast<char>(tainted[idx] | tainted[field_type.idx]);
        }
        sized(idx);
        out.kind = object::DebugType::Kind::Struct;
        out.name = std::string(strings.get(shape.name));
        std::span<const str::StringPoolId> names;
        if (node.as_struct().idx < field_names.size()) {
          names = field_names[node.as_struct().idx];
        }
        const auto hints = ir::field_hints_of(storage.state(), shape);
        u32 field = 0;
        for (const ir::TypeIdx field_type : shape.fields) {
          const std::string_view field_name = field < names.size()
                                                  ? strings.get(names[field])
                                                  : std::string_view{};
          // A tainted struct's offsets would ask for a layout that
          // does not exist; its record is never the one a debugger
          // follows to a live value.
          const u64 offset =
              tainted[idx] != 0
                  ? 0
                  : ir::field_offset(storage.state(), shape.fields, field,
                                     width, hints.first, hints.second) *
                        8;
          out.members.push_back(
              object::DebugType::Member{.name = std::string(field_name),
                                        .type = field_type.idx,
                                        .offset_bits = offset});
          ++field;
        }
        return;
      }
      case ir::TypeTag::Tuple: {
        const ir::TupleType& tuple = storage.tuple_types()[node.as_tuple()];
        for (const ir::TypeIdx elem : tuple.elements) {
          build(elem.idx);
          tainted[idx] = static_cast<char>(tainted[idx] | tainted[elem.idx]);
        }
        sized(idx);
        out.kind = object::DebugType::Kind::Struct;
        u32 field = 0;
        for (const ir::TypeIdx elem : tuple.elements) {
          const u64 offset =
              tainted[idx] != 0
                  ? 0
                  : ir::field_offset(storage.state(), tuple.elements, field,
                                     width) *
                        8;
          out.members.push_back(object::DebugType::Member{
              .name = "", .type = elem.idx, .offset_bits = offset});
          ++field;
        }
        return;
      }
      case ir::TypeTag::Enum: {
        const ir::EnumType& shape = storage.enum_types()[node.as_enum()];
        for (const ir::EnumVariantTypeIdx variant : shape.variants) {
          for (const ir::TypeIdx payload :
               storage.enum_variant_types()[variant].fields) {
            build(payload.idx);
            tainted[idx] =
                static_cast<char>(tainted[idx] | tainted[payload.idx]);
          }
        }
        sized(idx);
        out.kind = object::DebugType::Kind::Enumeration;
        out.name = std::string(strings.get(shape.name));
        const u32 underlying = ir::primitive_idx(ir::TypeTag::I32).idx;
        build(underlying);
        out.base = underlying;
        i64 value = 0;
        for (const ir::EnumVariantTypeIdx variant : shape.variants) {
          out.enumerators.push_back(object::DebugType::Enumerator{
              .name = std::string(
                  strings.get(storage.enum_variant_types()[variant].name)),
              .value = value++});
        }
        return;
      }
      case ir::TypeTag::Function: {
        // A function value reads as a pointer to its subroutine
        // type, matching what a debugger shows for the variable.
        object::DebugType sub;
        sub.kind = object::DebugType::Kind::Subroutine;
        sub.params = {unspecified_type()};
        pointer(idx, extra(std::move(sub)), ptr_bits);
        return;
      }
      case ir::TypeTag::Func: {
        const ir::FuncType& fn = storage.func_types()[node.as_func()];
        build(fn.ret.idx);
        object::DebugType sub;
        sub.kind = object::DebugType::Kind::Subroutine;
        sub.params.push_back(fn.ret.idx);
        for (const ir::TypeIdx param : fn.params) {
          build(param.idx);
          sub.params.push_back(param.idx);
        }
        pointer(idx, extra(std::move(sub)), ptr_bits);
        return;
      }
    }
  }
};

}  // namespace

std::vector<object::DebugType> build_debug_types(
    const ir::Storage& storage,
    const ir::SymbolTable& strings,
    std::span<const std::span<const str::StringPoolId>> struct_field_names,
    ir::PointerWidth width) {
  Builder builder{storage, strings, struct_field_names, width, {}, {}, {}};
  builder.types.assign(storage.types().size(), object::DebugType{});
  // References into `types` stay live across recursive builds, so
  // the appended synthetic records must never reallocate it: each
  // type adds at most two (a fat pointer's row and, once, the
  // unspecified record).
  builder.types.reserve(storage.types().size() * 3 + 1);
  builder.done.assign(storage.types().size(), 0);
  builder.tainted.assign(storage.types().size(), 0);
  for (u32 idx = 0; idx < storage.types().size(); ++idx) {
    builder.build(idx);
  }
  return std::move(builder.types);
}

object::DebugType build_debug_subroutine(const ir::FunctionMeta& meta) {
  object::DebugType type;
  type.kind = object::DebugType::Kind::Subroutine;
  type.params.push_back(meta.return_type.idx);
  for (const ir::TypeIdx param : meta.param_types) {
    type.params.push_back(param.idx);
  }
  return type;
}

ScopeLayout build_debug_scopes(std::span<const u32> srcs,
                               std::span<const u64> offsets,
                               u64 function_size,
                               ir::FunctionIdx function,
                               std::span<const codegen::DebugScope> scopes,
                               std::span<const u32> instr_scopes) {
  ScopeLayout out;
  if (std::getenv("ALCY_DUMP_SCOPES") != nullptr) {
    usize mine = 0;
    for (const codegen::DebugScope& row : scopes) {
      if (row.function == function) {
        ++mine;
      }
    }
    std::fprintf(stderr,
                 "scopes: fn=%u rows=%zu mine=%zu srcs=%zu attr=%zu"
                 " local=%zu\n",
                 function.idx, scopes.size(), mine, srcs.size(),
                 instr_scopes.size(), out.local.size());
  }
  // Scopes are recorded in creation order, so a parent's row precedes
  // its children's and one pass answers both the block and the parent
  // map. A scope another function opened (a carried body's span read
  // through a clone) names no block here.
  for (u32 package = 0; package < scopes.size(); ++package) {
    if (scopes[package].function != function) {
      continue;
    }
    const auto found = scopes[package].parent == codegen::NO_SCOPE
                           ? out.local.end()
                           : out.local.find(scopes[package].parent);
    object::DebugBlockInfo block;
    block.parent = found == out.local.end() ? ~0u : found->second;
    block.decl_file = scopes[package].at.file;
    block.decl_line = scopes[package].at.line;
    block.offset = function_size;
    const u32 local = static_cast<u32>(out.blocks.size());
    out.blocks.push_back(block);
    out.local.emplace(package, local);
  }
  // The range is where the instructions attributed to the scope sit:
  // their offsets rise with the body, so the first and the last set
  // both ends.
  for (usize at = 0; at < srcs.size() && at < offsets.size(); ++at) {
    const u32 src = srcs[at];
    if (src == ~0u || src >= instr_scopes.size() ||
        instr_scopes[src] == codegen::NO_SCOPE) {
      continue;
    }
    const auto found = out.local.find(instr_scopes[src]);
    if (found == out.local.end()) {
      continue;
    }
    object::DebugBlockInfo& block = out.blocks[found->second];
    const u64 start = offsets[at];
    const u64 end = at + 1 < offsets.size() ? offsets[at + 1] : function_size;
    block.offset = std::min(block.offset, start);
    block.size = std::max(block.size, end) - block.offset;
  }
  if (std::getenv("ALCY_DUMP_SCOPES") != nullptr) {
    usize mine = 0;
    for (const codegen::DebugScope& row : scopes) {
      if (row.function == function) {
        ++mine;
      }
    }
    std::fprintf(stderr, "scopes: fn=%u mine=%zu blocks=%zu local=%zu\n",
                 function.idx, mine, out.blocks.size(), out.local.size());
  }
  return out;
}

}  // namespace codegen::direct
