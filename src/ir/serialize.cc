// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ir/serialize.h"

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "debug/dcheck.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/str/string_pool_id.h"
#include "ir/binary_format.h"
#include "ir/block.h"
#include "ir/block_param.h"
#include "ir/common.h"
#include "ir/external_function.h"
#include "ir/function.h"
#include "ir/immutable.h"
#include "ir/inline_asm.h"
#include "ir/instruction.h"
#include "ir/instruction_flags.h"
#include "ir/operand.h"
#include "ir/parametric.h"
#include "ir/register.h"
#include "ir/storage.h"
#include "ir/summary.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/write_input.h"

namespace ir {
namespace {

using binary::Section;

// A byte sink for fixed little-endian records. Nothing here is LEB: the
// binary form is fixed width so a reader can index a table directly.
class ByteWriter {
 public:
  void put_u8(u8 value) { bytes_.push_back(value); }
  void put_u16(u16 value) {
    for (u32 i = 0; i < 2; ++i) {
      bytes_.push_back(static_cast<u8>(value >> (8 * i)));
    }
  }
  void put_u32(u32 value) {
    for (u32 i = 0; i < 4; ++i) {
      bytes_.push_back(static_cast<u8>(value >> (8 * i)));
    }
  }
  void put_u64(u64 value) {
    for (u32 i = 0; i < 8; ++i) {
      bytes_.push_back(static_cast<u8>(value >> (8 * i)));
    }
  }
  void bytes(std::span<const u8> data) {
    bytes_.insert(bytes_.end(), data.begin(), data.end());
  }
  void text(std::string_view text) {
    bytes(std::span<const u8>(reinterpret_cast<const u8*>(text.data()),
                              text.size()));
  }
  void zeros(usize count) { bytes_.insert(bytes_.end(), count, 0); }
  [[nodiscard]] usize size() const { return bytes_.size(); }
  [[nodiscard]] std::span<const u8> data() const { return bytes_; }

 private:
  std::vector<u8> bytes_;
};

struct SectionPayload {
  Section kind;
  ByteWriter payload;
};

// The id a `U32_MAX` placeholder stands for: an invalid index or an
// absent entry.
constexpr u32 NONE = U32_MAX;

class Serializer {
 public:
  explicit Serializer(const WriteInput& input)
      : input_(input),
        state_(input.storage->state()),
        strings_(*input.strings),
        spans_(input.instr_spans),
        files_(input.files),
        addr_names_(input.addr_names),
        func_spans_(input.func_spans),
        debug_vars_(input.debug_vars),
        debug_scopes_(input.debug_scopes),
        struct_field_names_(input.struct_field_names),
        summary_(input.summary) {
    DCHECK(input.storage != nullptr);
    DCHECK(input.strings != nullptr);
    DCHECK(spans_.empty() ||
           spans_.size() == static_cast<usize>(state_.instrs.size()));
  }

  std::vector<u8> run() {
    collect_strings();
    std::vector<SectionPayload> sections;
    sections.push_back({Section::Strings, strings_section()});
    sections.push_back({Section::Types, types_section()});
    sections.push_back({Section::Structs, structs_section()});
    sections.push_back({Section::Arrays, arrays_section()});
    sections.push_back({Section::Slices, slices_section()});
    sections.push_back({Section::Enums, enums_section()});
    sections.push_back({Section::EnumVariants, enum_variants_section()});
    sections.push_back({Section::Refs, refs_section()});
    sections.push_back({Section::Tuples, tuples_section()});
    sections.push_back({Section::Funcs, funcs_section()});
    sections.push_back({Section::Functions, functions_section()});
    sections.push_back({Section::Blocks, blocks_section()});
    sections.push_back({Section::BlockParams, block_params_section()});
    sections.push_back({Section::Registers, registers_section()});
    sections.push_back({Section::Instructions, instructions_section()});
    sections.push_back({Section::Operands, operands_section()});
    sections.push_back({Section::Immutables, immutables_section()});
    sections.push_back({Section::Externals, externals_section()});
    sections.push_back({Section::Files, files_section()});
    if (!spans_.empty()) {
      sections.push_back({Section::Spans, spans_section()});
    }
    if (!addr_names_.empty()) {
      sections.push_back({Section::AddrNames, addr_names_section()});
    }
    if (input_.prelude_functions != 0) {
      ByteWriter prelude;
      prelude.put_u32(static_cast<u32>(input_.prelude_functions));
      sections.push_back({Section::Prelude, std::move(prelude)});
    }
    if (!state_.const_types.empty()) {
      sections.push_back({Section::Consts, consts_section()});
    }
    // The identity is a function of everything written above, so the
    // writer computes it rather than taking it on faith.
    ByteWriter identity;
    const std::array<u8, 16> digest =
        identity_digest(input_.files, input_.width, input_.compiler_version)
            .bytes();
    identity.bytes(digest);
    sections.push_back({Section::Identity, std::move(identity)});
    if (!summary_.empty()) {
      sections.push_back({Section::Summary, summary_section()});
    }
    if (!state_.parametric_callees.empty()) {
      sections.push_back(
          {Section::ParametricCallees, parametric_callees_section()});
    }
    if (!state_.parametric_functions.empty()) {
      sections.push_back({Section::ParametricFunctions,
                          function_list_section(state_.parametric_functions)});
    }
    if (!state_.prelude_specializations.empty()) {
      sections.push_back(
          {Section::PreludeSpecializations,
           function_list_section(state_.prelude_specializations)});
    }
    if (!state_.synthetic_functions.empty()) {
      sections.push_back({Section::SyntheticFunctions,
                          function_list_section(state_.synthetic_functions)});
    }
    if (!input_.needs_drop.empty() || !input_.not_movable.empty()) {
      sections.push_back({Section::TypeTraits, type_traits_section()});
    }
    if (!state_.layout_hints.empty()) {
      ByteWriter hints;
      hints.put_u32(static_cast<u32>(state_.layout_hints.size()));
      for (const TypeLayoutHints& hint : state_.layout_hints) {
        hints.put_u8(hint.min_align);
        hints.put_u8(hint.max_align);
        hints.put_u8(hint.tag_size);
      }
      sections.push_back({Section::LayoutHints, std::move(hints)});
    }
    if (!state_.inline_asm_operands.empty()) {
      sections.push_back(
          {Section::InlineAsmOperands, inline_asm_operands_section()});
    }
    if (!state_.inline_asm_clobbers.empty()) {
      sections.push_back(
          {Section::InlineAsmClobbers, inline_asm_clobbers_section()});
    }
    if (!state_.inline_asms.empty()) {
      sections.push_back({Section::InlineAsms, inline_asms_section()});
    }
    if (!func_spans_.empty()) {
      sections.push_back({Section::FuncSpans, func_spans_section()});
    }
    if (!debug_vars_.empty()) {
      sections.push_back({Section::DebugVars, debug_vars_section()});
    }
    if (!debug_scopes_.empty()) {
      sections.push_back({Section::DebugScopes, debug_scopes_section()});
    }
    if (!struct_field_names_.empty()) {
      sections.push_back(
          {Section::StructFieldNames, struct_field_names_section()});
    }

    // The header and the table come first, so an offset depends on the
    // table's own size; compute them before writing anything.
    const std::string_view version = input_.compiler_version;
    const usize header_size = 4 + 2 + 2 + 4 + 4 + 4 + version.size() + 8;
    const usize table_size = sections.size() * 24;
    usize cursor = align_up(header_size + table_size, binary::SECTION_ALIGN);
    std::vector<usize> offsets(sections.size());
    for (usize i = 0; i < sections.size(); ++i) {
      offsets[i] = cursor;
      cursor =
          align_up(cursor + sections[i].payload.size(), binary::SECTION_ALIGN);
    }
    const usize footer_at = cursor;

    ByteWriter out;
    out.bytes(binary::MAGIC);
    out.put_u16(binary::MAJOR);
    out.put_u16(binary::MINOR);
    out.put_u32(binary::FLAG_LITTLE_ENDIAN);
    out.put_u32(input_.width == PointerWidth::W64 ? 64 : 32);
    out.put_u32(static_cast<u32>(version.size()));
    out.text(version);
    out.put_u64(static_cast<u64>(sections.size()));
    for (usize i = 0; i < sections.size(); ++i) {
      out.put_u32(static_cast<u32>(sections[i].kind));
      out.put_u32(0);
      out.put_u64(static_cast<u64>(offsets[i]));
      out.put_u64(static_cast<u64>(sections[i].payload.size()));
    }
    for (usize i = 0; i < sections.size(); ++i) {
      if (out.size() < offsets[i]) {
        out.zeros(offsets[i] - out.size());
      }
      out.bytes(sections[i].payload.data());
    }
    if (out.size() < footer_at) {
      out.zeros(footer_at - out.size());
    }
    out.bytes(base::hash128(out.data()).bytes());
    return std::vector<u8>(out.data().begin(), out.data().end());
  }

 private:
  const WriteInput& input_;
  const StorageState& state_;
  const ir::SymbolTable& strings_;
  std::span<const diag::Span> spans_;
  FileTable files_;
  std::span<const AddrName> addr_names_;
  std::span<const diag::Span> func_spans_;
  std::span<const DebugVarRow> debug_vars_;
  std::span<const DebugScopeRow> debug_scopes_;
  std::span<const std::span<const std::string_view>> struct_field_names_;
  std::span<const SummaryEntry> summary_;

  // String bytes in table order, and the content -> index map that
  // deduplicates. Lookups only, never iterated. A deque, not a vector:
  // the map's keys are views into these strings, and a vector would move
  // a short string's own buffer out from under them.
  std::deque<std::string> names_;
  std::unordered_map<std::string_view, u32> name_index_;
  // Pool offset -> string index, filled while the pool strings are added
  // in ascending offset order.
  std::unordered_map<u32, u32> pool_index_;

  u32 add_name(std::string_view bytes) {
    const auto found = name_index_.find(bytes);
    if (found != name_index_.end()) {
      return found->second;
    }
    const u32 index = static_cast<u32>(names_.size());
    names_.emplace_back(bytes);
    name_index_.emplace(std::string_view(names_.back()), index);
    return index;
  }

  [[nodiscard]] u32 find_name(std::string_view bytes) const {
    const auto found = name_index_.find(bytes);
    DCHECK(found != name_index_.end());
    return found == name_index_.end() ? NONE : found->second;
  }

  u32 string_index(str::StringPoolId id) const {
    if (id == str::INVALID_STRING_POOL_ID) {
      return NONE;
    }
    const auto found = pool_index_.find(id.offset);
    DCHECK(found != pool_index_.end());
    return found == pool_index_.end() ? NONE : found->second;
  }

  void collect_pool_id(str::StringPoolId id, std::vector<u32>& offsets) const {
    if (id != str::INVALID_STRING_POOL_ID) {
      offsets.push_back(id.offset);
    }
  }

  // The referenced pool strings, in ascending pool offset order, then
  // the address names in order; identical bytes share one entry.
  void collect_strings() {
    std::vector<u32> offsets;
    for (const Function& function : state_.functions) {
      collect_pool_id(function.meta.name, offsets);
      collect_pool_id(function.meta.path, offsets);
    }
    for (const ExternalFunction& external : state_.external_functions) {
      collect_pool_id(external.meta.name, offsets);
      collect_pool_id(external.meta.path, offsets);
    }
    for (const ParametricCallee& callee : state_.parametric_callees) {
      collect_pool_id(callee.spec, offsets);
      collect_pool_id(callee.method, offsets);
    }
    for (const InlineAsm& asm_row : state_.inline_asms) {
      collect_pool_id(asm_row.templ, offsets);
    }
    for (const InlineAsmOperand& operand : state_.inline_asm_operands) {
      collect_pool_id(operand.reg, offsets);
    }
    for (const InlineAsmClobber& clobber : state_.inline_asm_clobbers) {
      collect_pool_id(clobber.name, offsets);
    }
    for (const StructType& strukt : state_.struct_types) {
      collect_pool_id(strukt.name, offsets);
    }
    for (const EnumType& enum_type : state_.enum_types) {
      collect_pool_id(enum_type.name, offsets);
    }
    for (const EnumVariantType& variant : state_.enum_variant_types) {
      collect_pool_id(variant.name, offsets);
    }
    for (const Immutable& immutable : state_.immutables) {
      if (state_.types[immutable.type].tag == TypeTag::Str) {
        collect_pool_id(immutable.data.str_id_value, offsets);
      }
    }
    for (const SummaryEntry& entry : summary_) {
      collect_pool_id(entry.name, offsets);
      collect_pool_id(entry.path, offsets);
      collect_pool_id(entry.symbol, offsets);
      for (const SummaryField& field : entry.fields) {
        collect_pool_id(field.name, offsets);
      }
    }
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    for (const u32 offset : offsets) {
      pool_index_.emplace(offset,
                          add_name(strings_.get(str::StringPoolId{offset})));
    }
    for (const AddrName& name : addr_names_) {
      (void)add_name(name.name);
    }
    for (const DebugVarRow& var : debug_vars_) {
      (void)add_name(var.name);
    }
    for (const std::span<const std::string_view>& names : struct_field_names_) {
      for (const std::string_view name : names) {
        (void)add_name(name);
      }
    }
    for (const std::string_view file : files_.names) {
      (void)add_name(file);
    }
  }

  [[nodiscard]] u64 immutable_value(const Immutable& immutable) const {
    const TypeTag tag = state_.types[immutable.type].tag;
    switch (tag) {
      case TypeTag::I1: return immutable.data.i1_value ? 1 : 0;
      case TypeTag::I8: return static_cast<u8>(immutable.data.i8_value);
      case TypeTag::I16: return static_cast<u16>(immutable.data.i16_value);
      case TypeTag::I32: return static_cast<u32>(immutable.data.i32_value);
      case TypeTag::I64: return static_cast<u64>(immutable.data.i64_value);
      case TypeTag::U8:
      case TypeTag::Char: return immutable.data.u8_value;
      case TypeTag::Rune: return immutable.data.u32_value;
      case TypeTag::U16: return immutable.data.u16_value;
      case TypeTag::U32: return immutable.data.u32_value;
      case TypeTag::U64: return immutable.data.u64_value;
      case TypeTag::F32: return std::bit_cast<u32>(immutable.data.f32_value);
      case TypeTag::F64: return std::bit_cast<u64>(immutable.data.f64_value);
      // A parameter's literal keeps canonical 64 bits - an integer's
      // value or a float's IEEE pattern - until the substitution names
      // the type.
      case TypeTag::Param: return immutable.data.u64_value;
      default: return immutable.data.ptr;
    }
  }

  [[nodiscard]] u32 type_payload(TypeIdx type) const {
    const TypeNode& node = state_.types[type];
    switch (node.tag) {
      case TypeTag::Struct: return node.as_struct().idx;
      case TypeTag::Array: return node.as_array().idx;
      case TypeTag::Slice: return node.as_slice().idx;
      case TypeTag::Enum: return node.as_enum().idx;
      case TypeTag::Ref:
      case TypeTag::MutRef:
      case TypeTag::RawPtr:
      case TypeTag::RawMutPtr: return node.as_ref().idx;
      case TypeTag::Tuple: return node.as_tuple().idx;
      case TypeTag::Func: return node.as_func().idx;
      case TypeTag::Const: return node.as_const().idx;
      // A type parameter's payload is its index, not a table row.
      case TypeTag::Param: return node.as_param().value;
      default: return 0;
    }
  }

  template <typename Range>
  static void write_range(ByteWriter& out, const Range& range) {
    out.put_u32(range.head().idx);
    out.put_u32(range.size());
  }

  ByteWriter strings_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(names_.size()));
    for (const std::string& name : names_) {
      out.put_u32(static_cast<u32>(name.size()));
      out.text(name);
    }
    return out;
  }

  ByteWriter types_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.types.size()));
    for (u32 i = 0; i < state_.types.size(); ++i) {
      const TypeIdx type(i);
      out.put_u8(static_cast<u8>(state_.types[type].tag));
      out.zeros(3);
      out.put_u32(type_payload(type));
    }
    return out;
  }

  ByteWriter structs_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.struct_types.size()));
    for (const StructType& strukt : state_.struct_types) {
      out.put_u32(string_index(strukt.name));
      write_range(out, strukt.fields);
      write_range(out, strukt.params);
      out.put_u8(strukt.hints.min_align);
      out.put_u8(strukt.hints.max_align);
      out.put_u8(strukt.hints.tag_size);
      out.put_u32(strukt.field_hints.head().idx);
      out.put_u32(strukt.field_hints.size());
    }
    return out;
  }

  ByteWriter arrays_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.array_types.size()));
    for (const ArrayType& array : state_.array_types) {
      out.put_u32(array.element.idx);
      out.put_u32(0);
      out.put_u64(array.count);
    }
    return out;
  }

  ByteWriter slices_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.slice_types.size()));
    for (const SliceType& slice : state_.slice_types) {
      out.put_u32(slice.element.idx);
    }
    return out;
  }

  ByteWriter enums_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.enum_types.size()));
    for (const EnumType& enum_type : state_.enum_types) {
      out.put_u32(string_index(enum_type.name));
      write_range(out, enum_type.variants);
      write_range(out, enum_type.params);
      out.put_u8(enum_type.hints.min_align);
      out.put_u8(enum_type.hints.max_align);
      out.put_u8(enum_type.hints.tag_size);
    }
    return out;
  }

  ByteWriter enum_variants_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.enum_variant_types.size()));
    for (const EnumVariantType& variant : state_.enum_variant_types) {
      out.put_u32(string_index(variant.name));
      write_range(out, variant.fields);
    }
    return out;
  }

  ByteWriter refs_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.ref_types.size()));
    for (const RefType& ref : state_.ref_types) {
      out.put_u32(ref.pointee.idx);
    }
    return out;
  }

  ByteWriter tuples_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.tuple_types.size()));
    for (const TupleType& tuple : state_.tuple_types) {
      write_range(out, tuple.elements);
    }
    return out;
  }

  ByteWriter funcs_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.func_types.size()));
    for (const FuncType& func : state_.func_types) {
      out.put_u32(func.ret.idx);
      write_range(out, func.params);
      out.put_u8(static_cast<u8>(func.convention));
    }
    return out;
  }

  ByteWriter functions_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.functions.size()));
    for (const Function& function : state_.functions) {
      const FunctionMeta& meta = function.meta;
      out.put_u32(meta.return_type.idx);
      write_range(out, meta.param_types);
      out.put_u32(string_index(meta.name));
      out.put_u32(string_index(meta.path));
      out.put_u32(meta.owner.idx);
      out.put_u8(static_cast<u8>(meta.kind));
      out.put_u8(static_cast<u8>(meta.inline_kind));
      out.put_u8(meta.c_export ? 1 : 0);
      out.put_u8(meta.never_mangled ? 1 : 0);
      write_range(out, meta.generics);
      write_range(out, function.blocks);
    }
    return out;
  }

  ByteWriter blocks_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.blocks.size()));
    for (const Block& block : state_.blocks) {
      write_range(out, block.instrs);
      write_range(out, block.block_params);
    }
    return out;
  }

  ByteWriter block_params_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.block_params.size()));
    for (const BlockParam& param : state_.block_params) {
      out.put_u32(param.type.idx);
      out.put_u32(param.reg.idx);
    }
    return out;
  }

  ByteWriter registers_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.registers.size()));
    for (const Register& reg : state_.registers) {
      out.put_u32(reg.type.idx);
      out.put_u32(reg.def_idx.is_valid() ? reg.def_idx.idx : NONE);
    }
    return out;
  }

  ByteWriter instructions_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.instrs.size()));
    for (const Instruction& instr : state_.instrs) {
      out.put_u8(static_cast<u8>(instr.op));
      const u8 flags = static_cast<u8>(static_cast<u8>(instr.flags.rmw_op)) |
                       static_cast<u8>(instr.flags.inbounds ? 1u : 0u) << 3 |
                       static_cast<u8>(instr.flags.maybe_copy ? 1u : 0u) << 4 |
                       static_cast<u8>(instr.flags.end_moved ? 1u : 0u) << 5 |
                       static_cast<u8>(instr.flags.subsumes_parts ? 1u : 0u)
                           << 6;
      out.put_u8(flags);
      out.zeros(2);
      out.put_u32(instr.dst.is_valid() ? instr.dst.idx : NONE);
      out.put_u32(instr.measure.is_valid() ? instr.measure.idx : NONE);
      write_range(out, instr.operands);
    }
    return out;
  }

  ByteWriter operands_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.operands.size()));
    for (const Operand& operand : state_.operands) {
      out.put_u8(static_cast<u8>(operand.tag()));
      out.zeros(3);
      out.put_u32(operand_payload(operand));
      out.put_u32(operand.type.idx);
    }
    return out;
  }

  [[nodiscard]] static u32 operand_payload(const Operand& operand) {
    using Payload = Operand::Payload;
    switch (operand.tag()) {
      case Payload::TagOf<RegisterIdx>: return operand.as_register().idx;
      case Payload::TagOf<FunctionIdx>: return operand.as_function().idx;
      case Payload::TagOf<BlockIdx>: return operand.as_block().idx;
      case Payload::TagOf<ImmutableIdx>: return operand.as_immutable().idx;
      case Payload::TagOf<ExternalFunctionIdx>:
        return operand.as_external_function().idx;
      case Payload::TagOf<ParametricCalleeIdx>:
        return operand.as_parametric_callee().idx;
      case Payload::TagOf<InlineAsmIdx>: return operand.as_inline_asm().idx;
      default: return 0;
    }
  }

  ByteWriter immutables_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.immutables.size()));
    for (const Immutable& immutable : state_.immutables) {
      const bool is_str = state_.types[immutable.type].tag == TypeTag::Str;
      out.put_u32(immutable.type.idx);
      out.put_u32(is_str ? string_index(immutable.data.str_id_value) : 0);
      out.put_u64(is_str ? 0 : immutable_value(immutable));
    }
    return out;
  }

  ByteWriter externals_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.external_functions.size()));
    for (const ExternalFunction& external : state_.external_functions) {
      const FunctionMeta& meta = external.meta;
      out.put_u32(meta.return_type.idx);
      write_range(out, meta.param_types);
      out.put_u32(string_index(meta.name));
      out.put_u32(string_index(meta.path));
      out.put_u32(meta.owner.idx);
      out.put_u8(static_cast<u8>(meta.kind));
      out.put_u8(static_cast<u8>(external.calling_conv));
      out.zeros(2);
      write_range(out, meta.generics);
    }
    return out;
  }

  ByteWriter files_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(files_.names.size()));
    for (u32 i = 0; i < files_.names.size(); ++i) {
      out.put_u32(find_name(files_.names[i]));
      out.put_u32(0);
      out.bytes(files_.hash_of(i).bytes());
    }
    return out;
  }

  ByteWriter parametric_callees_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.parametric_callees.size()));
    // Each row is `binary::PARAMETRIC_CALLEE_RECORD_SIZE` bytes: the
    // reader's stride and this row move together.
    for (const ParametricCallee& callee : state_.parametric_callees) {
      out.put_u8(static_cast<u8>(callee.kind));
      out.zeros(3);
      out.put_u32(callee.function.idx);
      out.put_u32(string_index(callee.spec));
      out.put_u32(string_index(callee.method));
      write_range(out, callee.args);
    }
    return out;
  }

  ByteWriter inline_asm_operands_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.inline_asm_operands.size()));
    for (const InlineAsmOperand& operand : state_.inline_asm_operands) {
      out.put_u8(static_cast<u8>(operand.kind));
      out.zeros(3);
      out.put_u32(string_index(operand.reg));
    }
    return out;
  }

  ByteWriter inline_asm_clobbers_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.inline_asm_clobbers.size()));
    for (const InlineAsmClobber& clobber : state_.inline_asm_clobbers) {
      out.put_u32(string_index(clobber.name));
    }
    return out;
  }

  ByteWriter inline_asms_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.inline_asms.size()));
    for (const InlineAsm& asm_row : state_.inline_asms) {
      out.put_u32(string_index(asm_row.templ));
      write_range(out, asm_row.operands);
      write_range(out, asm_row.clobbers);
    }
    return out;
  }

  // The list sections share one spelling: a count, then an index each.
  static ByteWriter function_list_section(
      std::span<const FunctionIdx> functions) {
    ByteWriter out;
    out.put_u32(static_cast<u32>(functions.size()));
    for (const FunctionIdx function : functions) {
      out.put_u32(function.idx);
    }
    return out;
  }

  ByteWriter type_traits_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(input_.needs_drop.size()));
    for (const u8 bit : input_.needs_drop) {
      out.put_u8(bit);
    }
    out.put_u32(static_cast<u32>(input_.not_movable.size()));
    for (const u8 bit : input_.not_movable) {
      out.put_u8(bit);
    }
    return out;
  }

  ByteWriter consts_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(state_.const_types.size()));
    for (const ConstType& konst : state_.const_types) {
      out.put_u64(konst.value);
    }
    return out;
  }

  ByteWriter spans_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(spans_.size()));
    for (const diag::Span& span : spans_) {
      out.put_u32(span.file);
      out.put_u32(span.offset);
      out.put_u32(span.length);
    }
    return out;
  }

  ByteWriter func_spans_section() const {
    // The rows stay parallel to the function table. Functions past
    // the recorded run (carried bodies, clones) have no declaration
    // in this package's file table and read as unknown spans.
    ByteWriter out;
    const usize count = state_.functions.size();
    out.put_u32(static_cast<u32>(count));
    for (usize i = 0; i < count; ++i) {
      const diag::Span span =
          i < func_spans_.size() ? func_spans_[i] : diag::Span{};
      out.put_u32(span.file);
      out.put_u32(span.offset);
      out.put_u32(span.length);
    }
    return out;
  }

  ByteWriter debug_vars_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(debug_vars_.size()));
    for (const DebugVarRow& var : debug_vars_) {
      out.put_u32(var.reg.idx);
      out.put_u32(var.type.idx);
      out.put_u32(find_name(var.name));
      out.put_u32(var.decl.file);
      out.put_u32(var.decl.offset);
      out.put_u32(var.decl.length);
      out.put_u32(var.scope);
      out.put_u8(static_cast<u8>(var.is_param ? 1u : 0u));
      out.zeros(3);
    }
    return out;
  }

  ByteWriter debug_scopes_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(debug_scopes_.size()));
    for (const DebugScopeRow& scope : debug_scopes_) {
      out.put_u32(scope.function);
      out.put_u32(scope.parent);
      out.put_u32(scope.span.file);
      out.put_u32(scope.span.offset);
      out.put_u32(scope.span.length);
      out.put_u32(scope.line);
      out.put_u32(scope.column);
    }
    return out;
  }

  ByteWriter struct_field_names_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(struct_field_names_.size()));
    for (const std::span<const std::string_view>& names : struct_field_names_) {
      out.put_u32(static_cast<u32>(names.size()));
      for (const std::string_view name : names) {
        out.put_u32(find_name(name));
      }
    }
    return out;
  }

  ByteWriter addr_names_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(addr_names_.size()));
    for (const AddrName& name : addr_names_) {
      out.put_u32(name.reg.idx);
      out.put_u32(find_name(name.name));
      const u8 flags = static_cast<u8>(name.is_param ? 1u : 0u) |
                       static_cast<u8>(name.is_capture ? 2u : 0u);
      out.put_u8(flags);
      out.zeros(3);
    }
    return out;
  }

  ByteWriter summary_section() const {
    ByteWriter out;
    out.put_u32(static_cast<u32>(summary_.size()));
    for (const SummaryEntry& entry : summary_) {
      out.put_u32(entry.function.idx);
      out.put_u32(entry.type.idx);
      out.put_u32(string_index(entry.name));
      out.put_u32(string_index(entry.path));
      out.put_u32(string_index(entry.symbol));
      out.put_u32(entry.owner.idx);
      out.put_u8(static_cast<u8>(entry.kind));
      out.put_u8(static_cast<u8>(entry.needs_body ? 1u : 0u));
      out.zeros(2);
    }
    // The field names each nominal row declares, one run per row.
    u32 groups = 0;
    u32 names = 0;
    for (const SummaryEntry& entry : summary_) {
      if (!entry.fields.empty()) {
        ++groups;
        names += static_cast<u32>(entry.fields.size());
      }
    }
    out.put_u32(groups);
    u32 first = 0;
    for (usize i = 0; i < summary_.size(); ++i) {
      const SummaryEntry& entry = summary_[i];
      if (entry.fields.empty()) {
        continue;
      }
      out.put_u32(static_cast<u32>(i));
      out.put_u32(first);
      out.put_u32(static_cast<u32>(entry.fields.size()));
      first += static_cast<u32>(entry.fields.size());
    }
    out.put_u32(names);
    for (const SummaryEntry& entry : summary_) {
      for (const SummaryField& field : entry.fields) {
        out.put_u32(string_index(field.name));
        out.put_u8(static_cast<u8>(field.is_pub ? 1u : 0u));
        out.zeros(3);
      }
    }
    return out;
  }
};

}  // namespace

std::vector<u8> serialize(const WriteInput& input) {
  DCHECK(input.storage != nullptr);
  DCHECK(input.strings != nullptr);
  Serializer serializer(input);
  return serializer.run();
}

}  // namespace ir
