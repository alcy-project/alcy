// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "base/hash.h"
#include "base/name.h"
#include "base/nesting.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/profiler/profiler.h"
#include "fpag/hash/xxh3_hasher.h"
#include "fpag/str/string_pool_id.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "source/source.h"

namespace analyzer {

// Whether a parameter's annotation makes it a value parameter: exactly
// one annotation, and that annotation a primitive scalar (`N: usize`).
// A `+` list and every other annotation are bounds, so a
// declaration's `T: Display` is a bounded type parameter.
inline bool is_value_param(const ast::AstArena& ast,
                           const ast::GenericParam& param) {
  if (!param.bounds.empty() || !param.type.is_valid() ||
      ast.types[param.type].kind != ast::TypeKind::Primitive) {
    return false;
  }
  using ast::PrimitiveKind;
  switch (ast.types[param.type].payload.get<ast::TypePrimitive>().primitive) {
    case PrimitiveKind::I8:
    case PrimitiveKind::I16:
    case PrimitiveKind::I32:
    case PrimitiveKind::I64:
    case PrimitiveKind::I128:
    case PrimitiveKind::Isize:
    case PrimitiveKind::U8:
    case PrimitiveKind::U16:
    case PrimitiveKind::U32:
    case PrimitiveKind::U64:
    case PrimitiveKind::U128:
    case PrimitiveKind::Usize: return true;
    default: return false;
  }
}

// Whether a parameter's annotation is the owning-function bound
// spelling (`F: Fn<...>`), written or desugared. Its witness is a fact
// of the instantiation, so an item that declares one stays
// checked at its calls.
inline bool is_fn_bound(const ast::AstArena& ast,
                        const ast::GenericParam& param) {
  if (!param.type.is_valid()) {
    return false;
  }
  const ast::TypeNode& node = ast.types[param.type];
  if (node.kind != ast::TypeKind::Path) {
    return false;
  }
  const ast::PathIdx path = node.payload.get<ast::TypePath>().path;
  if (!path.is_valid()) {
    return false;
  }
  const std::span<const ast::Ident> segments = ast.paths[path].segments;
  return !segments.empty() && segments.back().name == "Fn";
}

struct NominalEntry {
  NominalEntry(u32 module,
               std::string_view name,
               ast::ItemIdx item,
               diag::Span span,
               ir::TypeIdx type)
      : module(module), name(name), item(item), span(span), type(type) {}

  u32 module;
  std::string_view name;
  ast::ItemIdx item;
  diag::Span span;
  ir::TypeIdx type;
  bool started = false;
  bool complete = false;
  // The index each field name answers, for a declaration longer than
  // INDEX_MIN fields. Empty until the first lookup needs it.
  std::unordered_map<std::string_view, u32> field_by_name;
};

// A declared capability: `spec Name<params>`. Method signatures live
// on the item; implementations register their methods as ordinary
// `MethodInfo` entries carrying this index.
struct SpecEntry {
  u32 module;
  std::string_view name;
  ast::ItemIdx item;
  diag::Span span;
};

// The target of one `impl S for T`: a nominal with one argument
// descriptor per parameter, or one scalar primitive. A descriptor is
// either a concrete type or the name of the impl parameter standing in
// that position; nested shapes never reach the table, so overlap stays
// decidable. A primitive target carries no arguments and is never
// generic; the two forms are mutually exclusive.
struct SpecTarget {
  u32 nominal = 0;
  struct Arg {
    bool is_param = false;
    std::string_view param;
    ir::TypeIdx type = ir::TypeIdx::invalid();
    // A spec argument that mentions an implementation parameter without
    // being the parameter itself (`&T`, `Option<T>`): the AST shape is
    // resolved where the target's arguments bind them.
    ast::TypeIdx shape = ast::TypeIdx::invalid();
    // A target argument that names a value parameter (`[T; N]`): the
    // receiver's const argument is what binds it.
    bool is_value = false;
    ast::TypeIdx annotation = ast::TypeIdx::invalid();
  };
  std::vector<Arg> args;
  bool is_primitive = false;
  ir::TypeIdx primitive = ir::TypeIdx::invalid();
};

// One coherence record: spec `spec` implemented for `target` by
// `item` in `module`. At most one record per spec overlaps any
// concrete type. Generic records persist the spec-argument shapes
// beside the target so call-site instantiation resolves both.
struct SpecImplEntry {
  u32 spec = 0;
  u32 module = 0;
  SpecTarget target;
  std::vector<SpecTarget::Arg> spec_args;
  ast::ItemIdx item = ast::ItemIdx::invalid();
  diag::Span span;
};

// One instantiation of a generic enum: the checked shape of
// `Nominal<args>`, interned once and shared by identity.
struct GenericInstance {
  u32 nominal = 0;
  std::vector<ir::TypeIdx> args;
  ir::TypeIdx type;
  bool started = false;
  bool complete = false;
  // The shape digest of `args`, and the instance minted just before this
  // one under the same (nominal, digest) key: an instantiation request
  // walks that chain instead of the nominal's whole instance list.
  u64 args_digest = 0;
  u32 prev_same_args = base::INVALID_IDX;
};

// Past this many entries a table that a lookup would otherwise walk
// answers through an index: below it building one costs more than the
// walk it saves.
constexpr u32 INDEX_MIN = 64;

// The methods of one self type: the entries in the order they
// registered, and, once the type registers more than INDEX_MIN of them,
// the first entry each name answers. A name answers an entry that is
// neither a spec's registration nor one call's instantiation. A type
// below the threshold holds no index, so a lookup reads the entries.
struct MethodTable {
  std::vector<std::pair<u32, u32>> entries;
  std::unordered_map<std::string_view, u32> by_name;
};

class Checker {
 public:
  Checker(const ModuleTree& tree,
          ir::PointerWidth width,
          ast::AstArena& ast,
          diag::DiagBag& bag,
          ir::SymbolTable& strings,
          std::span<const StdHint> std_hints = {},
          debug::Profiler* profiler = nullptr);

  const ModuleTree& tree;
  ast::AstArena& ast;
  ir::PointerWidth width;
  diag::DiagBag& bag;
  std::span<const StdHint> std_hints;
  // Where the trace events go, or nothing. The type passes run module
  // by module - nominals, signatures, bodies, drops - and each sweep is
  // wrapped where it is driven, in `check_package`.
  debug::Profiler* profiler = nullptr;
  ir::StorageBuilder builder;
  // A generic call resolves to one signature per call expression and
  // instantiation. Resolving it again is what makes a nest of calls
  // double in cost, so the answer is kept, keyed by both.
  static u64 call_resolution_key(u32 expr, u32 inst) {
    return (static_cast<u64>(expr) << 32) | inst;
  }
  std::unordered_map<u64, const CheckedModule::FnSig*> call_resolutions_;
  // The compilation's one interner; a second one here would mint storage ids
  // that lowering and codegen could not resolve.
  ir::SymbolTable& interner;
  std::vector<NominalEntry> nominals;
  std::vector<SpecEntry> specs;
  // Where a module's entries sit in those two tables. Both tables span the
  // whole package, so a lookup that walked one charged a module for every
  // type in it; these narrow the walk to the module that asked. Positions,
  // not pointers, because the tables grow while they are being filled.
  std::vector<std::vector<u32>> nominals_of_module;
  std::vector<std::vector<u32>> specs_of_module;
  // Every spec implementation in the tree, in registration order.
  // Coherence is checked against this as each impl registers.
  std::vector<SpecImplEntry> spec_impls;
  // Inherent impls whose target is a compound shape (`impl<T> [T]`):
  // there is no nominal to index them by, so each block's shape is
  // matched against a receiver at lookup.
  struct CompoundImplEntry {
    u32 module = 0;
    ast::ItemIdx item = ast::ItemIdx::invalid();
  };
  std::vector<CompoundImplEntry> compound_impls_;
  std::vector<GenericInstance> generic_instances;
  // The same instances, by the type each minted and by the nominal each
  // instantiates. Both questions were answered by walking every instance the
  // package had: which instance a type is, once per lookup, and which instance
  // a request already has, once per request.
  std::unordered_map<u32, u32> instance_by_type_;
  // The instance each (nominal, argument digest) chain starts at. The
  // digest folds the shape the arguments name, so it is a necessary
  // condition for a match, and a request reads the chain instead of
  // stepping over every instance the nominal has minted.
  std::unordered_map<u64, u32> type_instance_head_;
  std::vector<FnInstance> fn_instances;
  // The last instance minted for each (module, item, argument digest), so
  // a request walks only the instances that can answer it.
  std::unordered_map<u64, u32> fn_instance_head_;
  // The definition-site check's bodies, and the record the
  // check in progress fills. A nested body check - a const dependency
  // reached from inside one - must not touch it: only the check_fn the
  // once-check called records.
  std::vector<ParametricBody> parametric_bodies;
  // The items a body was checked once for: a call instantiates their
  // signature and the lowering clones the body, so no per-instantiation
  // AST walk runs.
  std::unordered_set<u32> once_checked_items;
  ParametricBody* param_record_ = nullptr;
  // Shared instantiation numbering that keys lowering side tables.
  // Holds each generic enum/struct instance type in creation order and
  // an invalid placeholder per generic function body, so both kinds
  // draw keys from one space.
  std::vector<ir::TypeIdx> inst_numbering;
  // The numbering a type was given, by the type. A lookup walked the whole
  // numbering, and a package that instantiates a type per module asks for a
  // method's instantiation once per method it instantiates.
  std::unordered_map<u32, u32> inst_by_type_;
  // `ref_type` appends a storage copy of a type so a struct's field
  // range stays contiguous. This maps each copy back to the type it
  // was copied from, so owner lookups accept both indexes.
  std::vector<std::pair<ir::TypeIdx, ir::TypeIdx>> type_origins_;
  // type_origin resolves a chain of those, and the type checker asks for one
  // at the head of every structural comparison, so a lookup that walked the
  // list charged the checker its types times its copies. This answers the
  // same question: a later entry for a copy wins, as walking from the back
  // did.
  std::vector<u32> type_origins_by_index_;
  // Const pre-pass state, keyed by the initializer being resolved.
  // `in_progress` catches a const that reaches itself, `checked` keeps
  // one initializer from being checked twice, and `failed` lets a later
  // request see the error instead of a follow-on.
  struct ConstInitTables {
    std::unordered_map<u32, u64> const_int_values_;
    std::unordered_set<u32> const_init_in_progress_;
    std::unordered_set<u32> const_init_checked_;
    std::unordered_set<u32> const_init_failed_;
    std::unordered_set<u32> prechecked_fns_;
  };
  ConstInitTables constInitTables_;
  // Items whose declaration has registered, by item index. On-demand
  // resolution consults it so a declaration that reaches itself stops
  // instead of recursing, and so a later sweep does not register the
  // same declaration twice.
  std::unordered_set<u32> registered_items_;
  // A module's own statics by the name they declare, each mapped to the
  // position it holds in the module's list. A value path that named a
  // static read that whole list, so one name cost the module.
  std::vector<std::unordered_map<std::string_view, u32>> static_by_name_;
  // The statics index, as the free `find_static` reads it.
  StaticsByModule statics_index() const { return {static_by_name_}; }
  // Free functions by the name they declare once a module declares more
  // than INDEX_MIN of them, each mapped to the position it holds in the
  // module's list. Below that a bare call reads the whole list, which is
  // shorter than building the index; above it one name would cost the
  // module's size. A module below the threshold holds no map.
  std::vector<std::unordered_map<std::string_view, u32>> fn_by_name_;
  // Generic free functions by the name they declare, for modules past
  // INDEX_MIN items, each mapped to the item that declares it. A generic
  // name resolved by reading the module's whole item list, so every
  // instantiation cost the module.
  std::vector<std::unordered_map<std::string_view, ast::ItemIdx>>
      generic_fn_by_name_;
  // Which of those modules have had their map built.
  std::vector<u8> generic_fn_indexed_;
  // The scan ensure_function_named and ensure_static_named make for a
  // name no table answers, by module and name: it looked at every item
  // the module declares, so a name it did not find is one the module
  // cannot declare, and asking again would walk the same items.
  std::vector<std::unordered_set<std::string_view>> scanned_fns_;
  // Set once process_module has visited every item of every module, which
  // registers each declaration a scan could reach: from then on a name the
  // tables do not answer is one the package does not declare.
  bool signatures_swept_ = false;
  // Nonzero while a body is being checked by the const pre-pass.
  // A call reached there types its callee's body too, so the evaluator
  // finds the whole call graph typed.
  u32 prechecking_fn_ = 0;
  // `MaybeUninit<T>` wrappers interned so far, as (wrapper, payload).
  std::vector<std::pair<ir::TypeIdx, ir::TypeIdx>> uninit_types_;
  // Destructor resolution, aligned with the type table by index.
  std::vector<CheckedModule::DropGlue> drop_glue_;
  std::vector<u8> needs_drop_;
  // The types validate_cycles already found to contain no value cycle.
  // The types the cycle walk already found to contain no value cycle.
  std::vector<u8> cycle_clean_;
  // Marked where the anchor interns; the walk that reads it is
  // structural, so only the anchor itself needs an entry.
  std::vector<u8> not_movable_;
  // A structural walk's path of shapes it is inside, kept across queries.
  // The path is empty between them: a walk pushes as it descends and pops
  // as it returns.
  std::vector<u32> movable_inside_;
  std::vector<u32> copy_inside_;
  // Interned name every `MaybeUninit` wrapper carries.
  str::StringPoolId uninit_name_id = str::INVALID_STRING_POOL_ID;
  // Interned name every closure literal's nominal type carries. The
  // formatter keys a signature spelling off it, so two literals told
  // apart in a diagnostic read as the signatures they were checked for.
  str::StringPoolId closure_name_id = str::INVALID_STRING_POOL_ID;
  // The interned name of the formatter's head for a closure signature,
  // which the nominal's ordinal completes.
  str::StringPoolId closure_sig_head_id = str::INVALID_STRING_POOL_ID;
  // Interned name every method type parameter's stand-in carries.
  str::StringPoolId method_param_name_id = str::INVALID_STRING_POOL_ID;
  // Interned name the stand-in of a return-position `fn()` carries.
  str::StringPoolId own_fn_return_stand_in_id = str::INVALID_STRING_POOL_ID;
  // Set once the shared table has no room for another name; the sweep
  // that saw it stops, and `check_package` refuses the package.
  bool name_table_exhausted_ = false;
  // Active type-parameter scope: innermost last. Pushed while
  // instantiating a generic enum or checking its members.
  std::vector<std::pair<std::string_view, ir::TypeIdx>> type_params;
  // One active value parameter: the value it bound, the module and
  // annotation a value use resolves its type through.
  struct ValueParam {
    std::string_view name;
    u64 value = 0;
    u32 module = NO_MODULE;
    ast::TypeIdx annotation = ast::TypeIdx::invalid();
  };
  // Active value-parameter scope: the parameters a declaration
  // annotated (`N: usize`) bind their compile-time value here while
  // the declaration's members resolve.
  std::vector<ValueParam> value_params;
  // The declared parameters of the item the definition-site check is
  // in, by the index an `ir::TypeTag::Param` node carries: a method's
  // scope is the receiver's impl parameters first, then the item's
  // own. Pushed only by `check_generic_bodies`.
  std::vector<const ast::GenericParam*> param_scope_;
  // Every spec's direct super, by index, or U32_MAX; filled with the
  // rest of the super-spec walk before bounds are checked.
  std::vector<u32> spec_supers_;
  // Set when a bound check refused an instantiation, so the caller
  // reports the missing capability rather than a missing method.
  bool bound_failure_ = false;
  // Index into generic_instances while checking an instantiated
  // method body (NO_INST otherwise); keys the lowering side tables.
  u32 cur_inst = NO_INST;
  // The spec whose implementation is being checked, innermost last.
  // A method body inside `impl S for T` resolves sibling calls
  // through S itself, which is in scope there by construction.
  std::vector<u32> spec_scope;
  std::vector<CheckedModule> modules;
  std::vector<u32> parents;
  // Inherent methods declared so far, keyed by the nominal they attach
  // to. Spec methods are not recorded: an inherent method shadows a
  // spec method of the same name by design. The set answers whether one is
  // already recorded, which a walk over every declaration so far asked by
  // comparing the names of all of them.
  struct InherentMethod {
    u32 target_module = NO_MODULE;
    std::string_view target_name;
    std::string_view method;
    bool operator==(const InherentMethod&) const = default;
  };
  struct InherentMethodHash {
    usize operator()(const InherentMethod& key) const {
      const hash::Xxh3Hasher64 hash;
      return hash(key.target_name) * 31u + hash(key.method) + key.target_module;
    }
  };
  std::unordered_set<InherentMethod, InherentMethodHash> inherent_methods_;

  // Body-checking state, reset per function.
  struct Local {
    Local(std::string_view name, ir::TypeIdx type, bool is_mut)
        : name(name),
          name_key(base::hash64(name)),
          type(type),
          is_mut(is_mut) {}

    std::string_view name;
    // A key of `name`: a walk of a long scope settles most entries on an
    // integer compare rather than on the bytes.
    u64 name_key;
    ir::TypeIdx type;
    bool is_mut;
    bool comp_known = false;
    // Whether the binding's declared type is an owning function type:
    // the witness its instantiation fixed is the one value the slot
    // holds, so the place cannot be reassigned.
    bool own_fn = false;
    // Index into the innermost closure's capture list when this local
    // is a capture binding, or NO_CAPTURE otherwise.
    u32 capture = NO_CAPTURE;
    // The name the binding wrote, so a use can point back at it.
    diag::Span span{};
  };
  // The capture index that names no capture binding.
  static constexpr u32 NO_CAPTURE = 0xFFFFFFFFu;
  // The bindings of one scope. Each name key settles on the entries that
  // spell it, so a lookup among a thousand bindings reads the few that can
  // match rather than all of them.
  class LocalScope {
   public:
    // The scope width above which a name is settled on its key: below it
    // a walk reads so few names that a key of the name sought costs more
    // than the names it saves.
    static constexpr usize KEY_LIMIT = 8;

    void push_back(const Local& local) {
      entries_.push_back(local);
      widen();
    }

    Local& emplace_back(std::string_view name, ir::TypeIdx type, bool is_mut) {
      entries_.emplace_back(name, type, is_mut);
      widen();
      return entries_.back();
    }

    // Drops the bindings from `size` on.
    void truncate(usize size);

    usize size() const { return entries_.size(); }

    const Local& operator[](usize index) const { return entries_[index]; }
    Local& operator[](usize index) { return entries_[index]; }

    // The binding of `name` this scope declares first, or nullptr.
    const Local* find(std::string_view name) const {
      if (!index_) {
        for (const Local& local : entries_) {
          if (base::same_name(local.name, name)) {
            return &local;
          }
        }
        return nullptr;
      }
      return find_keyed(name);
    }

   private:
    void widen() {
      if (index_ || entries_.size() > KEY_LIMIT) {
        index_last();
      }
    }
    void index_last();
    const Local* find_keyed(std::string_view name) const;

    std::vector<Local> entries_;
    // The entry indices of each name key, ascending. Built once the scope
    // holds more names than a key of the name sought costs.
    struct KeyIndex {
      std::unordered_map<u64, std::vector<u32>> by_key;
    };
    std::unique_ptr<KeyIndex> index_;
  };
  bool in_fn = false;
  // Nonzero while binding a pattern read through a `&mut` scrutinee:
  // the bindings name exclusive references to what it points at.
  bool bind_mut_ref_ = false;

  std::vector<LocalScope> scopes;
  // One block-scoped use a body declares, resolved the way an item-level
  // use is: `import` names what the statement binds, and `span` is the
  // statement's, for the diagnostics a repeat or an ambiguity reports
  // against. The stack mirrors the open blocks, innermost last, and a
  // lookup walks it innermost first before the module's own scope: a
  // use is lexical, so it shadows what the module and the prelude
  // offer for as long as its block is open.
  struct ScopedBinding {
    Import import;
    diag::Span span;
  };
  std::vector<std::vector<ScopedBinding>> block_imports_;

  // The innermost block-scoped use that binds `name` in `ns`, or null.
  const ScopedBinding* find_scoped_import(std::string_view name,
                                          Namespace ns) const;
  // Nonzero inside an `unsafe { ... }` block: the operations the opt-in
  // covers may appear there. A closure literal written
  // inside the block inherits it, because the rule is lexical.
  u32 unsafe_depth = 0;
  // One declared capture while its closure's body is checked: the
  // name as desugared, the mode the list declared, the outer local's
  // type, and whether the body used it. A use resolving below the
  // innermost boundary was not captured at all.
  struct CaptureEntry {
    std::string_view name;
    ast::CaptureMode mode = ast::CaptureMode::Move;
    ir::TypeIdx type;
    diag::Span span;
    bool used = false;
    // Whether the captured binding is an owning function value, so the
    // capture binding carries the same move-only rule.
    bool own_fn = false;
  };
  // A closure nominal's signature: what a value of the type coerces to
  // and calls with. `self_type` is the nominal's own index, and
  // `ordinal` counts the literal's place among the closure nominals the
  // package interned, which is what tells two literals of one signature
  // apart in a diagnostic.
  struct ClosureSig {
    ir::TypeIdx self_type = ir::TypeIdx::invalid();
    std::vector<ir::TypeIdx> params;
    ir::TypeIdx ret = ir::TypeIdx::invalid();
    u32 ordinal = 0;
  };
  struct ClosureBound {
    usize scope = 0;
    std::vector<CaptureEntry> captures;
  };
  // Closures under construction: the signature each nominal was
  // interned with, and the capture set of each enclosing closure.
  struct ClosureTables {
    std::vector<ClosureSig> closure_sigs;
    std::vector<ClosureBound> closure_bounds;
  };
  ClosureTables closureTables_;
  u32 loop_depth = 0;
  // Nonzero while checking code that runs during compilation: the
  // contents of a `comp` block, a comp declaration initializer, and
  // the body of a `comp fn`.
  u32 comp_eval_depth = 0;
  // Nonzero while checking the contents of a `comp` block, whose
  // boundary a `ret` may not cross.
  u32 comp_depth = 0;
  // Nonzero while checking an argument a comp parameter takes: the
  // argument is a compile-time value the callee reads.
  u32 comp_argument_depth_ = 0;
  // Verifies comp-known-ness while block scopes are still alive
  // (comp blocks and their nested bodies).
  bool verify_comp_known = false;
  // A function with comp parameters lowers a specialized body: comp
  // markers there select which runtime operations are emitted.
  bool allow_comp_markers = false;
  // The self type of the impl whose method is being checked, invalid
  // outside one. A body's type positions inherit it where the calls
  // pass nothing; saved and restored with the per-function state,
  // which nests when a const pre-pass checks a callee mid-body.
  ir::TypeIdx method_self_ = ir::TypeIdx::invalid();
  ir::TypeIdx fn_ret = ir::TypeIdx(0);
  // Where `fn_ret` was written: the declared return type's span, empty
  // when the slot was inferred, witnessed, or expected from a type
  // rather than a declaration. Saved and restored with `fn_ret`.
  diag::Span fn_ret_span = {};
  // Where the type expected by the expression being checked right now
  // was declared, when a caller that knows it (a return slot, a
  // parameter, an annotation) set it around its `check_expr`: the
  // origin a literal mismatch relates. Saved and restored by those
  // callers, like `fn_ret_span`.
  diag::Span expected_span = {};
  std::optional<diag::Span> expected_origin() const {
    if (expected_span.file == source::UNKNOWN_FILE) {
      return std::nullopt;
    }
    return expected_span;
  }
  // The element type of the current function's typed variadic slot,
  // invalid for an untyped one.
  ir::TypeIdx fn_variadic_element = ir::TypeIdx(base::INVALID_IDX);
  void register_nominals();
  // Every annotated generic parameter names the type of a compile-time
  // value, so the annotation must resolve to an integer.
  void validate_generic_annotations();
  // Only a compiler-expanded function may declare `args: ..`
  // ; the expansion is what gives the slot meaning.
  void validate_variadic_parameters();
  bool is_expanded_variadic(ast::ItemIdx item) const;
  NominalEntry* find_nominal(u32 module, std::string_view name);
  NominalEntry* find_nominal_wide(u32 module, std::string_view name);
  // A spec declaration by module and name; at most one per module.
  SpecEntry* find_spec(u32 module, std::string_view name);
  // The package `module` belongs to, by the identity a `use` spells:
  // the root package's name, a dependency's, or a staged member's.
  std::string_view package_of(u32 module) const;
  // Whether a value of the type may be moved: the walk
  // normalizes storage copies through the checker's origin links.
  bool is_movable(ir::TypeIdx type);
  // Whether a value of the type may be copied. Copy is structural
  // (`docs/spec/values.md`), and a declared destructor or an anchor
  // makes the type move-only, so the walk answers with the destructor
  // walk the drop phase would run.
  bool is_copy(ir::TypeIdx type);
  // : a type argument is Movable. A nominal checks its argument
  // list where it instantiates; a function's or a method's arguments
  // bind on paths of their own, so each instantiation asks this before
  // it proceeds. A value argument carries a `Const` type and is not a
  // type argument.
  bool check_type_args_movable(std::span<const ir::TypeIdx> args,
                               diag::Span span);
  // Whether the type has a size the target can address: an array is
  // its element times its length, an aggregate is its fields in order,
  // and a shape whose size does not fit `isize` is refused rather than
  // given a wrapped number. Answers what the shape's size is, or
  // nothing when it has none.
  bool has_unbound(ir::TypeIdx type, std::vector<u32>& stack) const;
  // What one shape's size walk answers: the size, and whether the walk
  // turned back on a shape it was already inside. A shape that holds
  // itself has no size the layout could report - the checks that refuse
  // the cycle say why (EC007) - and the flag is how the walk says so
  // without asking the layout for a number that is not there.
  struct SizeWalk {
    u64 size = 0;
    bool cyclic = false;
  };
  std::optional<SizeWalk> checked_size(ir::TypeIdx type,
                                       std::vector<u32>& stack) const;
  bool check_type_size(ir::TypeIdx type, diag::Span span);
  // The spec policy of `package`, or nullptr when the tree carries
  // none, which reads as every spec being open.
  const PackagePolicy* policy_of(std::string_view package) const;
  // Whether `module` writes inside the staged project: a staged source,
  // or a module of the root package when that package is a member a
  // test run stages in place of its embedded copy. A dependency's package
  // carries the project it was loaded from, and that alone does not put its
  // code inside the project.
  bool in_staged_project(u32 module) const;
  // A spec visible from `module`: declared there, imported, or
  // injected from a prelude facade. Mirrors the type-namespace walk.
  SpecEntry* find_spec_in_scope(u32 module, std::string_view name);
  // The spec a written path names: the bare name through
  // `find_spec_in_scope`, a qualified one through the module it walks
  // to. The concrete check and the definition-site pass both resolve
  // through here, so one spelling cannot bind two declarations
  SpecEntry* find_spec_path(u32 module, ast::PathIdx path);
  // Whether `spec` answers method calls from `module`: declared
  // there, imported under any local name, or injected from a facade.
  bool spec_in_scope(u32 module, const SpecEntry& spec);
  // Registers one `spec` item: rejects a colliding type or spec name
  // in the same module, duplicate methods, and method-level type
  // parameters, which arrive with bounds.
  void register_spec(u32 module, ast::ItemIdx item);
  // Verifies a staged compiler-owned spec against the canonical table
  // ; true for every other spec.
  bool check_operator_spec(const ast::ItemSpec& declaration);
  // Whether every parameter an impl block declares is named by its
  // target type, which is where a block's parameters bind; false when
  // one is not, which leaves the block with nothing to specialize on.
  bool check_impl_type_params(ast::ItemIdx item);
  // Registers one `impl S for T`: resolves the spec and the target,
  // enforces coherence, and checks the methods against the declared
  // signatures. Generic targets defer bodies to call-site
  // instantiation, exactly like generic inherent impls.
  void register_spec_impl(u32 module, ast::ItemIdx item);
  // Records an inherent method declaration, answering false when the
  // nominal already carries one under this name. Impl blocks may repeat
  // a name in one module or in another, and the second method would be
  // the one a receiver shape reaches while the first sits unreachable.
  bool record_inherent_method(u32 target_module,
                              std::string_view target_name,
                              std::string_view method);
  // Declared signature of spec method `name` under `self_type`, with
  // the spec's parameters bound to `spec_args` and the method's own
  // bound to `method_args`. False when the spec declares no such
  // method, or declares one whose parameter count does not line up.
  bool spec_method_sig(u32 spec,
                       std::string_view name,
                       std::span<const ir::TypeIdx> spec_args,
                       ir::TypeIdx self_type,
                       u32 module,
                       std::span<const ir::TypeIdx> method_args,
                       std::vector<ir::TypeIdx>& params_out,
                       ir::TypeIdx& ret_out,
                       CheckedModule::ReceiverKind& receiver_out);
  // Whether two spec targets overlap: same nominal with arguments
  // pairwise equal or a bare impl parameter. Concrete types never
  // overlap each other, so coherence needs no solver.
  bool spec_targets_overlap(const SpecTarget& a, const SpecTarget& b);
  // Whether two impl records carry the same target: the same nominal
  // with alpha-equivalent arguments. The super-spec requirement needs
  // the identical shape, which overlap is too weak to state.
  bool spec_target_shapes_match(const SpecImplEntry& a, const SpecImplEntry& b);
  // The spec a bound names: in scope first, then the single spec of
  // that name anywhere, so a standard bound resolves at a call site
  // that never named it. U32_MAX when no spec carries the name.
  u32 bound_spec(u32 module, std::string_view name);
  // Whether `type` implements `spec`, directly or through a refined
  // spec (`Eq` carries `PartialEq`). `spec_args` are the
  // bound's arguments, empty when it names none.
  bool implements_spec(ir::TypeIdx type,
                       u32 spec,
                       std::span<const ir::TypeIdx> spec_args,
                       u32 module);
  // Infers a parameter that no argument binds but a bound mentions
  // (`collect`'s `I: Iterator<T>`): the first declared method's
  // signature says where the spec's argument appears, and the
  // implementation for the bound-covered parameter carries its value.
  bool infer_bound_arguments(u32 module,
                             std::span<const ast::GenericParam> params,
                             std::vector<ir::TypeIdx>& bound,
                             diag::Span span);
  // The type at an argument path through nominal applications.
  ir::TypeIdx arg_at_path(ir::TypeIdx type, const std::vector<u32>& path) const;
  // Checks every declared bound of `params` against the type the
  // instantiation bound each parameter to. Reports each unmet bound,
  // sets the bound-failure latch, and answers false.
  bool check_declared_bounds(
      u32 module,
      std::span<const ast::GenericParam> params,
      const std::vector<std::pair<std::string_view, ir::TypeIdx>>& bindings,
      diag::Span span);
  // A specification implementation's arguments as its target declares
  // them: an argument that names one of the implementation's parameters
  // takes its binding, a nested shape that mentions one resolves through
  // it, and a concrete argument is itself. Answers false when a parameter
  // the implementation writes has no binding.
  bool resolve_spec_impl_args(
      const SpecImplEntry& impl,
      const std::vector<std::pair<std::string_view, ir::TypeIdx>>& scope,
      std::vector<ir::TypeIdx>& out);
  // The bounds a specification's method declaration states, checked
  // against the arguments a call spelled for it. An implementation may
  // leave a bound out, so the declaration is the only place that says
  // what the call owes. Answers false when the declaration
  // names no such method, and false when a bound fails.
  bool check_spec_method_bounds(u32 spec,
                                std::string_view name,
                                std::span<const ir::TypeIdx> spec_args,
                                std::span<const ir::TypeIdx> method_args,
                                diag::Span span);
  // The name a diagnostic uses for a type: the nominal's, else the
  // scalar spelling.
  std::string_view type_name(ir::TypeIdx type) const;
  // The type spelled the way the source writes it, so a mismatch names
  // both sides instead of repeating their kind. `depth` bounds the walk
  // over a type that nests through its arguments.
  std::string type_display(ir::TypeIdx type) const;
  std::string type_display_at(ir::TypeIdx type, usize depth) const;
  // Resolves every declared super-spec, rejects cycles, and requires an
  // implementation of each ancestor beside every implementation of a
  // spec. Runs after every module's signatures registered,
  // so a super declared later still resolves.
  void check_superspecs();
  // Whether an implementation of the spec owes the `unsafe impl`
  // opt-in: the spec's own keyword, any unsafe method, or the same
  // debt along the super chain.
  bool spec_requires_unsafe(u32 spec) const;
  // Synthesizes one spec method entry for a generic instantiation
  // and checks its body under the substitution, mirroring
  // `instantiate_method` with the declared signature as the check.
  const CheckedModule::MethodInfo* instantiate_spec_method(
      u32 impl_module,
      u32 spec,
      std::span<const ir::TypeIdx> spec_args,
      std::span<const ir::TypeIdx> method_args,
      ir::TypeIdx self_type,
      const std::vector<std::pair<std::string_view, ir::TypeIdx>>& scope,
      std::span<const ValueParam> value_scope,
      const ast::ItemImpl& impl,
      std::string_view name,
      diag::Span span);
  // Checks the bodies of a concrete `impl S for T` under the target.
  // The record carries the resolved arguments, so no path is
  // re-resolved and a rejected impl simply has no record to find.
  void check_spec_impl_bodies(u32 module, ast::ItemIdx item);
  // A declaration recognized by its reserved name (`Range`, `Bound`).
  NominalEntry* builtin_nominal(std::string_view name);
  u32 find_child_module(u32 module, std::string_view name) const;
  // The closest in-scope spelling to a name that resolved to nothing,
  // for the did-you-mean suggestion on the unresolved error: values
  // and variants one module carries, structs it declares, and the
  // child modules (plus package roots, for a path head) it opens.
  std::optional<std::string_view> spelling_in_module(
      u32 module,
      std::string_view name) const;
  std::optional<std::string_view> spelling_struct_in_module(
      u32 module,
      std::string_view name) const;
  std::optional<std::string_view> spelling_child_module(
      u32 module,
      std::string_view name,
      bool include_roots) const;
  // The closest type name `module` can answer to: the structs and
  // enums it declares, its type-namespace imports, and the same of the
  // facade it opens.
  std::optional<std::string_view> spelling_type_in_module(
      u32 module,
      std::string_view name) const;
  // The closest spec name in scope: the specs `module` declares and
  // its spec-namespace imports.
  std::optional<std::string_view> spelling_spec_in_scope(u32 module,
                                                         std::string_view name);
  // The closest spec method the spec at `spec_index` declares.
  std::optional<std::string_view> spelling_spec_method(u32 spec_index,
                                                       std::string_view name);
  // The closest field name the struct `nominal` declares.
  std::optional<std::string_view> spelling_field_in_struct(
      const NominalEntry& nominal,
      std::string_view name) const;
  // The closest method name `self` could dispatch to: the methods its
  // impl blocks register, and the blocks a generic instantiation
  // instantiates.
  std::optional<std::string_view> spelling_method_on(ir::TypeIdx self,
                                                     std::string_view name);
  // The closest intrinsic name, over the table `is_known_intrinsic`
  // reads.
  static std::optional<std::string_view> spelling_intrinsic(
      std::string_view name);
  ir::TypeIdx primitive_type(ast::PrimitiveKind kind, diag::Span span);
  ir::TypeIdx error_type();
  // The static type bound to a `comp fn`'s variadic parameter. It is a
  // marker: controlled shape access recognizes it, and no value of it
  // exists outside compile-time evaluation.
  ir::TypeIdx variadic_shape_type();
  // The type an `args[i]` selection carries inside a definition-site
  // check; the actual element type is resolved at the call site.
  ir::TypeIdx variadic_slot_type();
  CheckedModule::ReceiverKind classify_receiver(ir::TypeIdx first,
                                                ir::TypeIdx self);
  // Interns a name, or reports the shared table as spent once and returns
  // an invalid id. A caller that gets one returns the error type; no id
  // from a spent table reaches storage.
  str::StringPoolId intern_name(std::string_view name);
  ir::TypeIdx intern_nominal(NominalEntry& entry);
  // `MaybeUninit<T>` wrapper for `payload`, interned per payload.
  ir::TypeIdx intern_uninit(ir::TypeIdx payload);

  // The nominal type a closure literal interns: a one-field struct
  // whose field is its environment tuple. Every literal
  // gets its own, because the code a value calls is the literal's.
  ir::TypeIdx intern_closure(ir::TypeIdx env);
  // One anonymous nominal per method type parameter, so a declaration
  // and an implementation compare without either side's names.
  ir::TypeIdx method_param_stand_in();
  // The spec a spec side names through the type grammar, or null when
  // the spelling is not a path or names no spec in scope.
  SpecEntry* spec_of_impl_path(u32 module, ast::TypeIdx spec_side);
  // The environment tuple a literal's captures lay out, in list order.
  ir::TypeIdx closure_env_type(std::span<const CaptureEntry> captures);
  // The signature a closure nominal carries, or null when the type is
  // not one.
  const ClosureSig* closure_sig_of_type(ir::TypeIdx type) const;
  // Payload of a `MaybeUninit<T>` wrapper; invalid for any other type.
  ir::TypeIdx uninit_payload(ir::TypeIdx type) const;
  // Key of a type in the shared instantiation numbering, matching what
  // lowering side tables use; NO_INST for a non-instantiation.
  u32 inst_index(ir::TypeIdx type) const;
  // Declared type parameters of a function or method item.
  std::span<const ast::GenericParam> fn_generic_params(ast::ItemIdx item) const;
  // An owning function type in parameter or return position
  // : the spelling desugars to a synthetic generic parameter
  // bounded by the `Fn` spec its signature names, and this
  // record is what the desugar keeps: the synthetic name, the spelled
  // signature the return position checks its body's answer against,
  // and the name a diagnostic shows. Storage keeps spans and names
  // stable for the run.
  struct OwnFnSlot {
    std::string_view name;
    ast::TypeFunc sig;
    // A return-position spelling infers its witness from the body
    // rather than from an argument.
    bool is_return = false;
    // The name a diagnostic shows: the declared parameter, or the
    // declaring function for a return position.
    std::string_view display;
  };
  // The witness a return-position spelling took from the body. An
  // error type is an answer that failed the check; an invalid index
  // means the body has not answered yet.
  struct OwnFnReturnWitness {
    ast::ItemIdx item;
    usize slot;
    // The instantiation the witness answers for: the type arguments
    // the call resolved, with the witness slot itself left open. Two
    // instantiations of one declaration have their own witness.
    std::vector<ir::TypeIdx> args;
    ir::TypeIdx witness;
  };
  // One return-position slot a body check is answering: the stand-in
  // the signature was built with, and the declaration it must satisfy.
  struct PendingOwnFnReturn {
    ast::ItemIdx item;
    usize slot;
    ir::TypeIdx stand_in;
    const OwnFnSlot* declared;
    diag::Span span;
    // The instantiation this record answers for.
    std::vector<ir::TypeIdx> args;
  };
  // Return-position `fn()` desugaring: the slots the rewritten
  // parameters declare, and the returns still waiting for a witness to
  // bind against. What the rewrite writes into the item - its name and
  // its generic list - goes in the AST's arena instead, because the
  // item outlives the check.
  struct OwnFnTables {
    std::vector<OwnFnSlot> own_fn_slots_;
    std::vector<OwnFnReturnWitness> own_fn_return_witnesses_;
    std::vector<PendingOwnFnReturn> pending_own_fn_returns_;
  };
  OwnFnTables ownFnTables_;
  u32 next_own_fn_ = 0;
  // Rewrites each `fn(...)` spelling of `item` in place: the type
  // becomes a path to a fresh synthetic parameter bounded by the `Fn`
  // spec, the item's parameter list grows, and the slot is recorded. A
  // spelling anywhere else stays for the checker to refuse.
  void desugar_own_fn_params(ast::ItemIdx item);
  // The recorded owning-function slot for a parameter name, or null
  // when the parameter is not one.
  const OwnFnSlot* own_fn_slot(std::string_view name) const;
  // Whether a type spelling is the synthetic path an owning function
  // parameter desugars to, which is how the body recognises the slot's
  // binding.
  bool is_own_fn_spelling(ast::TypeIdx type) const;
  // The witness recorded for a return-position slot of one
  // instantiation, or an invalid type while the body has not answered.
  ir::TypeIdx own_fn_return_witness(ast::ItemIdx item,
                                    usize slot,
                                    std::span<const ir::TypeIdx> args) const;
  // The stand-in a return-position signature resolves with until the
  // body names its witness: one nominal, like the method-parameter
  // stand-in, because a pending record carries which slot it answers.
  ir::TypeIdx own_fn_return_stand_in();
  // Whether `type` answers a call with exactly `params` and `ret`: a
  // closure nominal's recorded signature, or a function view's own.
  // The comparison the `Fn` bound's satisfaction and the return
  // position's witness check share.
  bool is_callable_with(ir::TypeIdx type,
                        std::span<const ir::TypeIdx> params,
                        ir::TypeIdx ret);
  // Answers a pending return-position signature from one `ret`: true
  // when the return is the answer to spell it with, so the caller
  // skips its own unification.
  bool try_bind_own_fn_return(u32 module,
                              ir::TypeIdx& fn_ret,
                              ast::ExprIdx value,
                              diag::Span span);
  // Item name for diagnostics.
  std::string_view fn_name(ast::ItemIdx item) const;
  // Whether calling the function or intrinsic item is an operation
  // that needs an unsafe block.
  bool fn_is_unsafe(ast::ItemIdx item) const;
  // A method's `unsafe`: the implementing item's, or, for a
  // definition-site dispatch row without an item, the spec method the
  // row dispatches to.
  bool method_is_unsafe(const CheckedModule::MethodInfo& method) const;
  // Whether the function item carries the `comp fn` marker.
  bool fn_is_comp(ast::ItemIdx item) const;
  bool fn_has_comp_param(ast::ItemIdx item) const;
  // A type parameter a declared parameter type pins on its own. The
  // flags say where in the argument the bound type sits: `through_ref`
  // takes a reference's pointee, `through_raw` takes a raw pointer's,
  // and `through_uninit` then unwraps the `MaybeUninit` wrapper, which
  // is how a generic intrinsic recovers `T` from a
  // `&mut MaybeUninit<T>` parameter.
  struct DeclaredBinding {
    u32 slot = 0;
    bool through_ref = false;
    bool through_uninit = false;
    bool through_slice = false;
    bool through_raw = false;
    // The path of generic-instance argument indices the slot hides
    // behind, outermost first; empty when the parameter names the slot
    // itself rather than an instance holding it.
    std::vector<u32> arg_at;
  };
  DeclaredBinding declared_binding(std::span<const ast::GenericParam> params,
                                   const ast::TypeNode& declared) const;
  // Binds one declared parameter's slot from one argument, following
  // the shape the declaration wrote: the argument inference a free
  // function and a method share. `callee` names the callee in a
  // diagnostic, and a slot the argument does not pin stays empty so
  // the caller's cannot-infer answer stands.
  bool bind_argument_slot(u32 module,
                          const DeclaredBinding& declared,
                          ast::ExprIdx arg,
                          std::string_view callee,
                          std::vector<ir::TypeIdx>& bound,
                          diag::Span span);
  // Declared parameters of a function or intrinsic item.
  std::span<const ast::ItemFnParam> fn_params(ast::ItemIdx item) const;
  // Declared return type of a function or intrinsic item; invalid when
  // the item declares none, which means `()`.
  ast::TypeIdx fn_return_type(ast::ItemIdx item) const;
  // Binds a generic free function's type parameters from explicit
  // turbofish arguments or from arguments whose declared type is a
  // parameter, then instantiates. Returns null after diagnosing.
  const CheckedModule::FnSig* resolve_generic_fn(
      u32 module,
      ast::ItemIdx item,
      const std::span<const ast::ExprIdx>& args,
      const std::span<const ast::TypeIdx>& explicit_args,
      diag::Span span);
  // Binds a function-typed parameter's return slot from the checked
  // argument, whose return type only the closure body names.
  bool bind_fn_slots(u32 module,
                     std::span<const ast::GenericParam> params,
                     ast::TypeIdx declared,
                     ast::ExprIdx arg,
                     std::vector<ir::TypeIdx>& bound,
                     diag::Span span);
  const CheckedModule::FnSig* instantiate_fn(
      u32 module,
      ast::ItemIdx item,
      const std::vector<ir::TypeIdx>& args);
  ir::TypeIdx instantiate_generic(u32 nominal,
                                  const std::vector<ir::TypeIdx>& args,
                                  diag::Span span);
  const GenericInstance* generic_find(ir::TypeIdx idx) const;
  u32 nominal_index(const NominalEntry* entry);
  // Instantiation of `nominal` matching `type`, or null. Callers push
  // its substitution while resolving member types, then pop.
  const GenericInstance* generic_instance_for(u32 nominal,
                                              ir::TypeIdx type) const;
  // Watermarks of every generic scope, so a pop restores whatever a
  // push added without knowing which slots the declaration kinds bound.
  struct GenericScope {
    usize type_params = 0;
    usize value_params = 0;
  };
  GenericScope push_generic_scope(const GenericInstance& instance);
  void pop_generic_scope(const GenericScope& kept);
  // The value parameter a visible name is bound to, or null. The
  // innermost binding wins.
  const ValueParam* value_param(std::string_view name) const;
  // The u64 a const type argument carries.
  u64 const_type_value(ir::TypeIdx type) const;
  // Parameter names of a nominal declaration, whether struct or enum.
  std::span<const ast::GenericParam> nominal_params(const NominalEntry& entry);
  // Appends a storage copy of `type` and records its origin.
  ir::TypeIdx storage_copy(ir::TypeIdx type);
  // Follows storage copies back to the type they were made from, which is
  // the type the first copy was made from. The chain is walked here because
  // the type checker asks at the head of every structural comparison, and
  // most types are not copies at all.
  ir::TypeIdx type_origin(ir::TypeIdx type) const {
    ir::TypeIdx current = type;
    for (u32 depth = 0; depth <= type_origins_.size(); ++depth) {
      const u32 found = current.idx < type_origins_by_index_.size()
                            ? type_origins_by_index_[current.idx]
                            : base::INVALID_IDX;
      if (found == base::INVALID_IDX) {
        return current;
      }
      current = ir::TypeIdx(found);
    }
    return current;
  }
  // Interns a nominal's type. Generic declarations defer: their type
  // is fixed later against the expectation or the scrutinee, so the
  // error type marks "resolve from context".
  ir::TypeIdx nominal_owner_type(NominalEntry* entry);
  // Walks a path's module prefix: the head opens a package, `self`, or
  // a child module, and the middle segments name child modules. When
  // the last middle segment names a type instead, the walk stops there
  // and reports it through `type_head`, so the caller reads the member
  // off the type the way a `Type::member` path does; `type_head` stays
  // untouched when the walk ends on a module. Null asks for the old
  // reading, where a type in the middle is unresolved.
  bool walk_module_prefix(u32 module,
                          ast::PathIdx path,
                          std::string_view what,
                          u32& module_out,
                          ast::Ident* type_head = nullptr);
  // The package's facade when a module prefix opened one: a name the
  // implicit surface offers resolves there rather than on the fileless
  // root the path spells. NO_MODULE when there is none to try.
  u32 facade_of(u32 module) const;
  bool resolve_type_path(u32 module,
                         ast::PathIdx path,
                         u32& module_out,
                         std::string_view& name_out);
  ir::TypeIdx resolve_type(u32 module,
                           ast::TypeIdx type,
                           const ir::TypeIdx* self,
                           bool behind_ref = false);
  // The self type a type position resolves against: the one the caller
  // handed over, or - in a method body, where the calls pass nothing -
  // the type of the impl the method belongs to. Null when neither
  // holds, which is where `Self` names nothing.
  const ir::TypeIdx* self_of(const ir::TypeIdx* self) const;
  // Fills the tail a declaration defaults: a use that spells fewer
  // arguments than the declaration takes instantiates the missing ones
  // from the declaration's own defaults, resolved where the declaration
  // lives. False when a parameter past the spelled ones writes no
  // default, which is the caller's arity error to report.
  bool fill_default_arguments(u32 module,
                              std::span<const ast::GenericParam> params,
                              std::vector<ir::TypeIdx>& args);
  // Resolves one argument at a value-declared generic slot: an integer
  // literal, a visible value parameter, or a `const` item. `span` is
  // where a failure is reported and `param` names the slot.
  bool resolve_value_argument(u32 module,
                              ast::TypeIdx arg,
                              std::string_view param,
                              diag::Span span,
                              u64& out);
  // What may cross the C boundary: the scalar and pointer subset of
  // the ABI, plus pointers to C functions and nothing else aggregate.
  bool extern_abi_type_ok(ir::TypeIdx type, bool is_return) const;
  // Verifies an `extern "C" fn` definition's signature against the C
  // boundary subset; reports and returns false on a miss.
  bool extern_c_abi_ok(ast::ItemIdx item,
                       std::span<const ir::TypeIdx> params,
                       ir::TypeIdx ret);
  static bool is_known_intrinsic(std::string_view name);
  bool check_intrinsic_signature(u32 module,
                                 const ast::ItemIntrinsic& intrinsic,
                                 const std::vector<ir::TypeIdx>& params,
                                 ir::TypeIdx ret);
  void process_module(u32 module);
  bool has_value_cycle(ir::TypeIdx root,
                       std::vector<ir::TypeIdx>& stack,
                       const ir::Storage& storage);
  std::string_view nominal_name(ir::TypeIdx idx) const;
  ir::TypeTag tag_of(ir::TypeIdx idx) const { return builder.types()[idx].tag; }
  bool is_integer_tag(ir::TypeTag tag) const;
  // Whether an unsuffixed integer literal's magnitude fits `tag`. A
  // negative sign is part of the literal's value, so it narrows the
  // unsigned types to zero.
  static bool int_literal_fits(std::string_view spelling,
                               ir::TypeTag tag,
                               bool negative);
  // Whether a float literal's digits round to a finite value at `tag`.
  // A magnitude past the largest finite one rounds to infinity, which
  // the digits do not name.
  static bool float_literal_fits(std::string_view spelling, ir::TypeTag tag);
  bool is_float_tag(ir::TypeTag tag) const;
  bool is_void(ir::TypeIdx idx) const {
    return tag_of(idx) == ir::TypeTag::Void;
  }
  bool is_never(ir::TypeIdx idx) const {
    return tag_of(idx) == ir::TypeTag::Never;
  }
  bool is_error(ir::TypeIdx idx) const {
    return tag_of(idx) == ir::TypeTag::Error;
  }
  // Whether the backend compares the operand type directly: a scalar,
  // a thin address, or a tuple or array of comparable elements.
  bool is_builtin_comparable(ir::TypeIdx type) const;
  // Whether a type's layout depends on a parameter: a `Param`, a
  // nominal instance's arguments, a reference's pointee, a
  // sequence's element, a tuple's parts. Fields are not walked: an
  // instance names its parameters through its arguments, and every
  // layout it has follows from them.
  bool layout_names_param(ir::TypeIdx type) const;
  // Whether the type is a reference to an unsized value, or a tuple or
  // array holding one. Such a reference is a two-word aggregate, so the
  // backend has no comparison for it.
  bool holds_fat_reference(ir::TypeIdx type) const;
  // The type a scalar spelling names (`i64`, `usize`), or an error
  // type for a spelling no scalar carries.
  ir::TypeIdx primitive_by_name(std::string_view name);
  // The type a two-segment value path's head names when it is a scalar
  // spelling or a bound type parameter; an error type when it is
  // neither.
  ir::TypeIdx head_named_type(std::string_view name);
  static const char* pretty_tag(ir::TypeTag tag);
  bool types_equal(ir::TypeIdx a, ir::TypeIdx b);
  bool types_equal_inner(ir::TypeIdx a, ir::TypeIdx b, std::vector<u64>& seen);
  // A digest that agrees with `types_equal` on its normal form: types the
  // comparison reports equal get the same digest, so a digest that differs
  // rules the pair out without comparing them. Equal digests still have to
  // be compared.
  u64 type_shape_digest(ir::TypeIdx type);
  u64 type_shape_digest_inner(ir::TypeIdx type, u32 depth);
  u64 args_digest(const std::vector<ir::TypeIdx>& args);
  // The pairs the comparison in flight has already visited, kept across
  // calls so an equality test does not allocate.
  std::vector<u64> type_pair_seen_;
  // The declared parameter spans per function item, built on the first
  // call that needs them for an argument's expected-type origin.
  std::unordered_map<u32, std::vector<diag::Span>> param_spans_cache_;
  bool coerces_to_shared(ir::TypeIdx expected, ir::TypeIdx actual);
  bool coerces_array_to_slice(ir::TypeIdx expected, ir::TypeIdx actual);
  // `expected_origin` is where the expected type was declared (a
  // return type, a parameter, a variable's annotation) when the
  // caller knows it; a mismatch relates it so the reader sees both
  // the value that arrived and the declaration it failed.
  ir::TypeIdx unify(ir::TypeIdx expected,
                    ir::TypeIdx actual,
                    diag::Span span,
                    std::string_view what,
                    std::optional<diag::Span> expected_origin = std::nullopt);
  const Local* lookup_local(std::string_view name) const;
  void check_use_stmt(u32 module, ast::StmtIdx stmt, const ast::StmtNode& node);
  // The scope level binding `name`, or one past the last scope when
  // none does. Locals shadow outward, so this is the level a use
  // resolves at.
  usize scope_of(std::string_view name) const;
  // The index of the field `name` in `entry`'s declaration, with the
  // access rights and the declaration span a walk of the field list
  // would report.
  bool find_field(NominalEntry& entry,
                  std::string_view name,
                  u32& index,
                  bool& is_pub,
                  diag::Span& span) {
    const std::span<const ast::ItemStructField> fields =
        ast.items[entry.item].payload.get<ast::ItemStruct>().fields;
    if (fields.size() > INDEX_MIN) {
      return indexed_field(entry, fields, name, index, is_pub, span);
    }
    u32 walk = 0;
    for (const ast::ItemStructField& field : fields) {
      if (base::same_name(field.name.name, name)) {
        index = walk;
        is_pub = field.is_pub;
        span = field.name.span;
        return true;
      }
      ++walk;
    }
    return false;
  }
  // The method an impl block declares under `name`, or no item. The
  // first declaration of a name answers, which is the one a walk over
  // the block's methods finds.
  ast::ItemIdx declared_method(const ast::ItemImpl& impl,
                               ast::ItemIdx impl_item,
                               std::string_view name) {
    if (impl.methods.size() > INDEX_MIN) {
      return indexed_method(impl_item, name);
    }
    for (ast::ItemIdx method_item : impl.methods) {
      if (base::same_name(
              ast.items[method_item].payload.get<ast::ItemFn>().name.name,
              name)) {
        return method_item;
      }
    }
    return ast::ItemIdx::invalid();
  }
  // The lookup of a declaration long enough to answer through an index,
  // built on the first name it is asked for.
  ast::ItemIdx indexed_method(ast::ItemIdx impl_item, std::string_view name);
  bool indexed_field(NominalEntry& entry,
                     std::span<const ast::ItemStructField> fields,
                     std::string_view name,
                     u32& index,
                     bool& is_pub,
                     diag::Span& span);
  bool classify_suffix(std::string_view spelling,
                       ir::TypeTag& tag,
                       bool& is_float,
                       diag::Span span);
  ir::TypeIdx check_literal(ast::LiteralIdx value, const ir::TypeIdx* expected);
  // Set while a negated integer literal is checked, so the range check
  // reads the value the negation produces.
  bool literal_negated_ = false;
  // Set when a `break` is checked inside the loop being walked, so a
  // `loop` with none is known to diverge.
  bool loop_break_seen_ = false;
  void validate_cycles(const ir::Storage& storage);
  const CheckedModule::StaticInfo* lookup_static(u32 module,
                                                 std::string_view name);
  // Registers the signature of a non-generic function declared in
  // `module` under `name`, when a use reaches it before the signature
  // sweep has. True when a declaration exists; an already-registered
  // signature is left alone, so processing the module later finds it.
  bool ensure_function_named(u32 module, std::string_view name);
  // The same for a const or static item, so an array length can name
  // one declared later in the module.
  bool ensure_static_named(u32 module, std::string_view name);
  // The names each module's item list was scanned for and did not hold.
  // The list never grows, so a miss stays a miss, and a lookup that
  // misses twice for one name walks the items once.
  std::vector<std::unordered_set<std::string_view>> static_missing_;
  // Registers one non-generic function signature, once.
  void register_fn_signature(u32 module, ast::ItemIdx item);
  // Registers one const or static declaration, once.
  void register_static(u32 module, ast::ItemIdx item);
  // An array length named by a path: the const item's initializer is
  // evaluated at compile time, through the comp evaluator, once the
  // initializers of the consts it references are checked.
  bool const_array_length(u32 module,
                          ast::PathIdx path,
                          diag::Span span,
                          u64& out);
  // The integer value of a const item, evaluated through the comp
  // evaluator; `span` is where a failure is reported, and the key
  // parameter is the wording for a value that is not a non-negative
  // integer.
  // The fields a const evaluation needs, shared by a module const and an
  // associated const so the evaluator treats both the same way.
  struct ConstDefinition {
    std::string_view name;
    u32 module;
    ir::TypeIdx type;
    ast::ExprIdx init;

    explicit ConstDefinition(const CheckedModule::StaticInfo& info)
        : name(info.name),
          module(info.module),
          type(info.type),
          init(info.init) {}
    explicit ConstDefinition(const CheckedModule::AssociatedConstInfo& info)
        : name(info.name),
          module(info.module),
          type(info.type),
          init(info.init) {}
  };
  template <i18n::Key not_const_key>
  bool const_int_value(const ConstDefinition& info, diag::Span span, u64& out);
  // Ensures the const item's initializer is checked (and its
  // dependencies', transitively), so the evaluator finds the
  // expressions it reads typed. A const that reaches itself is a
  // cycle.
  bool ensure_const_checked(const ConstDefinition& info);
  bool check_const_dependencies(u32 module, ast::ExprIdx expr);
  bool check_const_dependencies_block(u32 module, ast::BlockIdx block);
  bool check_const_dependency_path(u32 module, ast::PathIdx path);
  // Checks the body of a non-generic function a const initializer
  // calls, because the evaluator interprets it before the bodies pass
  // would have typed its expressions.
  void precheck_called_fn(u32 module, ast::ExprIdx callee);
  // Types the body of one resolved free function under its own
  // instantiation. A call inside a body being prechecked reaches the
  // same treatment, so the whole call graph the evaluator will walk is
  // typed by the time it runs.
  void precheck_fn_body(const CheckedModule::FnSig& fn);
  // The same for a method a const initializer calls: its body is typed
  // under the receiver's declared self type so the evaluator can
  // interpret it. Methods of generic impls were typed at instantiation
  // and are left alone.
  void precheck_called_method(const CheckedModule::MethodInfo& method);
  const CheckedModule::FnSig* lookup_function(u32 module,
                                              std::string_view name);
  // Generic free function item in scope, by name; invalid if absent.
  ast::ItemIdx lookup_generic_fn(u32 module, std::string_view name);
  // The item a module itself declares under `name` as a generic
  // function, or invalid. Scans unless the module is past INDEX_MIN
  // items, where one scan builds the index the next name answers from.
  ast::ItemIdx find_generic_fn(u32 module, std::string_view name);

  struct VariantMatch {
    NominalEntry* enom = nullptr;
    u32 variant = 0;
  };
  bool find_variant_in(u32 module,
                       std::string_view name,
                       std::vector<VariantMatch>& out);
  bool find_variant(u32 module,
                    std::string_view name,
                    diag::Span span,
                    VariantMatch& out);
  NominalEntry* find_nominal_in_scope(u32 module, std::string_view name);
  // The nominal an impl block names as its target: a single segment
  // resolves through scope, imports included, the way a spec impl's
  // target already does; a qualified path walks to its module. `name`
  // is the spelling the diagnostics use, and `resolved` (when given) is
  // false when a qualified path named no module.
  NominalEntry* find_impl_target(u32 module,
                                 ast::TypeIdx type,
                                 std::string_view& name,
                                 bool* resolved = nullptr);
  // Whether a declaration of `declaring` is reachable from `from`: its
  // own module always, every other module only when it is `pub`. A
  // module path that crossed a package boundary was already trimmed to
  // the dependency's export list, so this is the whole rule.
  static bool declaration_visible(u32 from, u32 declaring, bool is_pub) {
    return from == NO_MODULE || from == declaring || is_pub;
  }
  // The same, reporting a private reach at `span` and answering whether
  // the use may proceed.
  bool check_item_access(u32 from,
                         u32 declaring,
                         bool is_pub,
                         diag::Span span,
                         std::string_view name);
  // A field's marker, checked the same way; `owner` names the struct in
  // the report.
  bool check_field_access(u32 from,
                          u32 declaring,
                          bool is_pub,
                          diag::Span span,
                          std::string_view field,
                          std::string_view owner);
  // Finds an inherent method, instantiating generic impls on demand
  // (which checks the method body under the substitution). `module` is
  // the module the call is written in; a method of another module
  // needs its `pub`.
  const CheckedModule::MethodInfo* lookup_inherent_method(ir::TypeIdx self,
                                                          std::string_view name,
                                                          u32 module,
                                                          diag::Span span);
  // Finds an associated const declared on `self`. The tables are small
  // today and registration can append while bodies are checked, so the
  // lookup scans rather than holding an index that can fall behind.
  const CheckedModule::AssociatedConstInfo* lookup_associated_const(
      ir::TypeIdx self,
      std::string_view name,
      u32 module,
      diag::Span span);
  // A two-segment path in a type position (`[T; i32::MAX]`) has no
  // checked expression to carry a use record, so resolve and record it
  // here. Returns null when the head does not name a type.
  const CheckedModule::AssociatedConstInfo*
  find_associated_const_path(u32 module, ast::PathIdx path, diag::Span span);
  // Whether a compound impl target (`[T]`, `[T; N]`) matches a receiver,
  // binding the implementation's parameters to the receiver's parts.
  bool match_compound_target(
      u32 module,
      ast::TypeIdx target,
      std::span<const ast::GenericParam> params,
      ir::TypeIdx self,
      std::vector<std::pair<std::string_view, ir::TypeIdx>>& scope,
      std::vector<ValueParam>& value_scope);
  // Collects the generic impls of the package, by the nominal each targets.
  // Built on the first generic lookup and rebuilt if a nominal was interned
  // since, because a lookup may come before the last one is.
  void index_generic_impls();
  // Collects the inherent methods that declare their own type parameters,
  // by the nominal their impl targets. Built and rebuilt like the generic
  // impls index.
  void index_generic_methods();
  // Finds a method for `self`: an inherent one, or with `spec_only` a
  // spec implementation reachable from `module`. Only in-scope specs
  // match.
  const CheckedModule::MethodInfo* lookup_method(
      ir::TypeIdx self,
      std::string_view name,
      u32 module,
      diag::Span span,
      bool spec_only,
      u32 spec_filter = U32_MAX,
      std::span<const ast::TypeIdx> method_type_args = {});
  // The compiler-owned operator spec `name` declared in staged core, or
  // U32_MAX when the standard library is not staged or declares none.
  u32 operator_spec(std::string_view name) const;
  // The closure capability `core` declares: compiler-owned
  // the way the operators are, so a closure's implementation is known
  // by identity and needs no `use`.
  u32 fn_spec() const;
  // The compiler-owned value-property specs `core` declares. Their
  // witnesses are synthesized from the type's structure: Copy means a
  // bitwise copy is safe, Zeroable means all-zero bytes spell a valid
  // value. Both are intrinsic specs, so no impl can name them.
  u32 copy_spec() const;
  u32 zeroable_spec() const;
  // Whether `declared` is `required` or refines it through the super
  // chain: a bound on a refined spec provides the refined ones' methods.
  bool spec_refines(u32 declared, u32 required) const;
  // The spec the `fmt` package declares under `name`, or U32_MAX when
  // the package is not staged or declares none. `Display` is known by
  // identity, the way `write` and `format` are, so a
  // placeholder needs no `use` of the package.
  u32 fmt_spec(std::string_view name) const;
  // Whether `type` formats through `fmt`'s `Display` spec: the method
  // a `{}` placeholder reaches for a nominal argument.
  bool has_display(ir::TypeIdx type, u32 module);
  // The nominal an index receiver names, looking through one reference,
  // or an error type when the receiver is no nominal.
  ir::TypeIdx index_nominal(ir::TypeIdx receiver);
  const CheckedModule::MethodInfo* instantiate_method(
      u32 impl_module,
      ir::TypeIdx self_type,
      const std::vector<std::pair<std::string_view, ir::TypeIdx>>& scope,
      std::span<const ValueParam> value_scope,
      ast::ItemIdx impl_item,
      std::string_view name,
      std::span<const ir::TypeIdx> method_args = {});
  // Finds an inherent method that declares its own type parameters for
  // `self` and instantiates it with the call's explicit arguments; null
  // when no such method carries the name.
  const CheckedModule::MethodInfo* instantiate_generic_method(
      u32 module,
      ir::TypeIdx self,
      std::string_view name,
      std::span<const ast::TypeIdx> type_args,
      std::span<const ast::ExprIdx> args,
      diag::Span span);
  void record_call(u32 module,
                   ast::ExprIdx callee,
                   const CheckedModule::FnSig* fn);
  void record_call(u32 module,
                   ast::ExprIdx callee,
                   const CheckedModule::MethodInfo* method);
  void record_display_call(u32 module,
                           ast::ExprIdx arg,
                           const CheckedModule::MethodInfo* method);
  // Recognizes a `drop` method and rejects a signature that could not
  // act as a destructor. Returns whether the method is one.
  bool check_drop_signature(u32 module,
                            ir::TypeIdx self_type,
                            const CheckedModule::FnSig& sig,
                            CheckedModule::ReceiverKind receiver,
                            ast::ItemIdx item);
  // Resolves the destructor of every type in the package, instantiating
  // generic ones, and records which types run code when a value ends.
  void resolve_drops();
  bool drop_scan(ir::TypeIdx type, std::vector<u32>& stack);
  bool holds_destructible(ir::TypeIdx type, std::vector<u32>& stack);
  CheckedModule::DropGlue find_drop_glue(ir::TypeIdx type);
  std::optional<u64> drop_shape_key(ir::TypeIdx type) const;
  // Destructors by the type they drop. Resolving a drop asks this of every
  // type the package holds, and answering by walking every method in the
  // package charged a type for the whole package. Filled as methods register,
  // which is also when a generic instantiation adds one, so it cannot fall
  // behind the table it indexes.
  std::unordered_map<u32, CheckedModule::DropGlue> drop_glue_by_type_;
  // Glue keyed by the nominal shape a type node names, so a second
  // node over the same declaration answers with the same destructor.
  std::unordered_map<u64, CheckedModule::DropGlue> drop_glue_by_shape_;
  // Methods by the type they are declared on. A call is resolved by
  // looking up the methods of the type it names, not every method in the
  // package.
  std::unordered_map<u32, MethodTable> methods_by_self_;
  // The name each impl block declares, and where, for a block that lists
  // more than INDEX_MIN methods: a call settles on the declaration it
  // names instead of walking every method the block holds.
  std::unordered_map<u32, std::unordered_map<std::string_view, ast::ItemIdx>>
      impl_methods_by_name_;
  // The nominal a module declares under a name, for a module that declares
  // more than INDEX_MIN of them, and how many declarations each table took.
  // A type reference spells the name it means, so no lookup has to walk the
  // module's declarations. Registration adds them to the table as it goes.
  std::vector<std::unordered_map<std::string_view, u32>> nominal_names_;
  std::vector<u32> nominal_names_indexed_;
  // The nominal that declares a type, by the type it built. A field access
  // needs the declaration that names a field, a match on an enumeration needs
  // the one that names its variants, a method call needs the one its receiver
  // belongs to, and a diagnostic needs the one to call the type by. Each asked
  // by walking every nominal in the package, so one question cost the package.
  std::unordered_map<u32, u32> nominal_by_type_;
  // The names of the fieldless variants of an enum type, by the type it
  // built, for a declaration past INDEX_MIN of them. Holding no entry says
  // the matrix has not asked about the type yet.
  std::unordered_map<u32, std::unordered_set<std::string_view>>
      fieldless_names_by_type_;
  // The generic impls of the package, by the nominal they target, and the
  // nominal count the index was built against.
  std::vector<std::vector<std::pair<u32, ast::ItemIdx>>>
      generic_impls_by_nominal_;
  // Inherent methods that declare their own type parameters, by the nominal
  // their impl targets: `(module, impl item, method item)`. Such a method
  // is instantiated at its call site, which spells the arguments.
  struct GenericMethodEntry {
    u32 module = 0;
    ast::ItemIdx impl_item = ast::ItemIdx::invalid();
    ast::ItemIdx method_item = ast::ItemIdx::invalid();
  };
  std::vector<std::vector<GenericMethodEntry>> generic_methods_by_nominal_;
  bool generic_methods_indexed_ = false;
  usize indexed_nominals_ = 0;
  bool generic_impls_indexed_ = false;
  // Where a module's children are, by the name a path calls them, and the
  // module each package root opens, by the identity a path spells. A path of
  // two segments or more walked every module in the package to find the one
  // whose tail matched, and named a package by walking the roots.
  std::vector<std::unordered_map<std::string_view, u32>> children_by_tail_;
  std::unordered_map<std::string_view, u32> root_by_identity_;
  // The project namespace heads: the head a dependency line bound,
  // naming the package roots that live under it. A path opens a
  // member through the head and the member's own name, one segment
  // deeper than a flat head's.
  std::unordered_map<std::string_view, std::vector<u32>> root_by_head_;
  // An address as a key. The default hash is the address itself, whose low
  // bits carry the alignment every such key shares, so a table with a
  // power-of-two bucket count puts them in every k-th bucket. Mixing the bits
  // spreads them.
  struct AddressHash {
    usize operator()(const void* address) const {
      usize bits = reinterpret_cast<usize>(address);
      bits >>= 4;
      bits ^= bits >> 15;
      bits *= 0x9e3779b1u;
      bits ^= bits >> 13;
      return bits;
    }
  };
  // Where a signature and a method sit in their module, by address. Both
  // tables are deques, so an address a caller holds stays the one it holds,
  // and resolving a call site otherwise walked every function in the package
  // to turn its pointer back into a position.
  std::unordered_map<const void*, std::pair<u32, u32>, AddressHash>
      position_by_address_;
  // Registers a function and answers the slot it went into, which is what a
  // call site holds and what the positions above are keyed by. `is_method`
  // marks a method's signature as it goes in, before the index a bare call
  // reads can see it.
  CheckedModule::FnSig& add_function(u32 module,
                                     CheckedModule::FnSig sig,
                                     bool is_method);
  // Registers a method and returns it. Where two modules declare a
  // destructor for one type, the earlier module's is kept, which is what a
  // walk in module order would have found.
  CheckedModule::MethodInfo& add_method(u32 module,
                                        CheckedModule::MethodInfo info);

  struct PathValue {
    enum class Kind : u8 {
      Local,
      ValueParam,
      Static,
      Function,
      AssocFunction,
      GenericFn,
      UnitVariant,
      TupleVariant,
      AssociatedConst,
      Type,
    };
    Kind kind = Kind::Type;
    ir::TypeIdx type = ir::TypeIdx(0);
    const CheckedModule::FnSig* function = nullptr;
    const CheckedModule::MethodInfo* method = nullptr;
    NominalEntry* enom = nullptr;
    const CheckedModule::StaticInfo* object = nullptr;
    const CheckedModule::AssociatedConstInfo* associated_const = nullptr;
    ast::ItemIdx generic_item = ast::ItemIdx::invalid();
    u32 variant = 0;
    // The declaration the path named, when the resolution found one.
    diag::Span declaration{};
  };
  // `type_args` carries a turbofish from the enclosing expression path,
  // and `call_args` the arguments when the path is a call's callee, so a
  // generic associated function infers the parameters its declaration
  // does not pin on its own. Both are empty for a path read as a value.
  // `expr` is the expression the path was written at; a value-parameter
  // resolution records its splice for lowering under that expression.
  bool resolve_value_path_impl(u32 module,
                               ast::ExprIdx expr,
                               ast::PathIdx path,
                               std::span<const ast::TypeIdx> type_args,
                               std::span<const ast::ExprIdx> call_args,
                               PathValue& out);
  // Reads `name` as a value of one module's scope: its statics,
  // functions, generic functions, enum variants, and nominal names, in
  // the order a module-level path reads them. This is what a bare name
  // resolves against, and what a block-scoped use re-reads in the
  // module its path reached.
  bool resolve_module_value(u32 module,
                            std::string_view name,
                            const ast::Path& node,
                            PathValue& out);
  // The member a nominal prefix names: an enum variant, an associated
  // function or constant, with the turbofish positions the expression
  // carries. `head` is the spelling diagnostics and std hints read, so
  // a caller that walked a module prefix passes the type's name.
  // `scalar_prefix` allows a scalar or bound type parameter as the
  // prefix (`i64::parse`), which only a path written without a module
  // prefix can have.
  bool resolve_nominal_member(u32 module,
                              ast::ExprIdx expr,
                              ast::PathIdx path,
                              std::span<const ast::TypeIdx> type_args,
                              std::span<const ast::ExprIdx> call_args,
                              NominalEntry* nominal,
                              std::string_view head,
                              std::string_view member,
                              bool scalar_prefix,
                              PathValue& out);
  bool resolve_value_path(
      u32 module,
      ast::ExprIdx expr,
      ast::PathIdx path,
      std::span<const ast::TypeIdx> type_args,
      std::span<const ast::ExprIdx> call_args,
      PathValue& out,
      analyzer::ReferenceAccess access = analyzer::ReferenceAccess::Read);
  // The declaration a resolved value path named, or an empty span.
  diag::Span declaration_of(const PathValue& value) const;
  // The name span of a named item, or an empty span.
  diag::Span item_name_span(ast::ItemIdx item) const;
  bool resolve_variant_path(u32 module, ast::PathIdx path, PathValue& out);
  // Fills `out` with `member` as a variant of `nominal` when the
  // nominal is an enum that declares it; false otherwise.
  bool variant_of_nominal(NominalEntry* nominal,
                          std::string_view member,
                          PathValue& out);
  std::vector<ir::TypeIdx> variant_payloads(const PathValue& resolved,
                                            ir::TypeIdx enum_type,
                                            diag::Span span);
  // Binds type parameters from constructor arguments when a field's
  // declared type is exactly a parameter. Returns null when any
  // parameter stays unbound.
  const GenericInstance* infer_from_payload_args(
      u32 module,
      u32 nominal,
      const PathValue& resolved,
      std::span<const ast::ExprIdx> args);
  NominalEntry* resolve_struct_path(u32 module, ast::PathIdx path);
  void collect_pattern_idents(ast::PatternIdx pattern,
                              std::vector<std::string_view>& out) const;
  void bind_error_idents(u32 module, ast::PatternIdx pattern);

  // Binds a pattern against a type, declaring locals. Returns true
  // when the pattern is refutable (declarations reject those).
  // `bind_comp_known` marks the declared locals comp-known for `comp`
  // parameters and declarations; anything bound while checking comp
  // evaluation contexts counts as comp-known as well.
  bool bind_comp_known = false;
  bool bind_pattern(u32 module,
                    ast::PatternIdx pattern,
                    ir::TypeIdx type,
                    bool by_ref = false,
                    bool own_fn = false);
  ir::TypeIdx borrow_binding(ir::TypeIdx type, bool by_ref);
  bool reads_through_ref(ast::ExprIdx expr) const;
  bool is_bare_int_literal(ast::ExprIdx expr) const;
  // An integer literal with no type suffix, whatever base it spells:
  // a position may give it the type. The index and range rules want the
  // narrower decimal-only form above.
  bool is_unsuffixed_int_literal(ast::ExprIdx expr) const;
  // A float literal with no type suffix: a position that names a float
  // type may give it the type, the way an integer literal takes one.
  bool is_unsuffixed_float_literal(ast::ExprIdx expr) const;
  // The types a comp-known value can have (docs/spec/comp.md): the
  // integer tags, `bool`, `str`, and the composites of them. The comp
  // engine carries no float, reference, slice, or function value, so a
  // `const` item of one of those types is not comp-known even though
  // the binding itself is.
  bool type_comp_known(ir::TypeIdx type) const;
  bool type_comp_known_visit(ir::TypeIdx type, std::vector<u32>& stack) const;
  // A comp-known value needs both an evaluable expression and a type
  // that admits comp-known values (docs/spec/comp.md). The expression
  // predicate alone admits a reference, which the engine has no value
  // for, and a constant of one reaches an emitter check. Sites that
  // materialize a value ask this instead.
  bool comp_known_value(u32 module, ast::ExprIdx expr, ir::TypeIdx type) const;
  // Whether the comp engine can evaluate expr. bound names the
  // bindings a surrounding pattern or declaration introduced, which the
  // predicate itself cannot see in the checker's scopes.
  bool expr_comp_known(u32 module,
                       ast::ExprIdx expr,
                       std::span<const std::string_view> bound = {}) const;
  bool expr_comp_known_block(
      u32 module,
      ast::BlockIdx block,
      std::span<const std::string_view> bound = {}) const;
  ir::TypeIdx check_binary_operands(u32 module,
                                    ast::ExprIdx lhs,
                                    ast::ExprIdx rhs,
                                    diag::Span span,
                                    std::string_view what,
                                    const ir::TypeIdx* expected);
  void check_call_args(
      u32 module,
      std::span<const ast::ExprIdx> args,
      const std::vector<ir::TypeIdx>& params,
      const std::vector<bool>& comp_params,
      diag::Span span,
      std::string_view what,
      bool skip_first,
      bool variadic = false,
      ir::TypeIdx variadic_element = ir::TypeIdx(base::INVALID_IDX),
      std::span<const diag::Span> param_spans = {});
  // The declared type span of each parameter of `item`, empty for a
  // signature no declaration carries. Parallel to the item's params.
  // The declared type span of each parameter of `item`, empty for a
  // signature no declaration carries. Parallel to the item's params.
  // Cached per item: a call site asks for the callee's spans, and the
  // declaration's spans are the same answer every time.
  const std::vector<diag::Span>& param_spans_of(ast::ItemIdx item);
  bool is_core_fmt(const CheckedModule::FnSig* fn) const;
  bool is_io_print(const CheckedModule::FnSig* fn) const;
  std::vector<bool> comp_param_flags(ast::ItemIdx item) const;
  bool comp_checked_in_scope(ast::ExprIdx init) const;
  bool is_const_item(u32 module, ast::PathIdx path) const;
  // Bounds the recursive tree walk; see base::MAX_NESTING. A long
  // operator chain parses in a loop, so the parser's own descent does
  // not bound the tree it produces and this pass has to.
  base::NestingGuard nesting_{base::MAX_NESTING};
  bool reported_too_deep_ = false;
  // The index of a variant by the name it spells, for an enumeration whose
  // declaration is past INDEX_MIN variants, by the item that declares it.
  std::unordered_map<u32, std::unordered_map<std::string_view, u32>>
      variant_names_by_item_;
  void report_too_deep(diag::Span span);
  ir::TypeIdx check_path_expr(u32 module,
                              ast::ExprIdx expr,
                              std::span<const ast::TypeIdx> type_args,
                              ast::PathIdx path,
                              const ir::TypeIdx* expected,
                              diag::Span span);
  ir::TypeIdx check_fmt_write(u32 module,
                              ast::ExprIdx expr,
                              const ir::TypeIdx* expected,
                              const CheckedModule::FnSig* fn);
  bool verify_fmt_literal(u32 module,
                          ast::ExprIdx fmt_expr,
                          diag::Span args_span,
                          const std::vector<ir::TypeIdx>& elements,
                          diag::Span span);
  // Records the `Display` call a nominal format argument formats
  // through, so the expansion can reach it; a non-nominal or an
  // implementation-less argument records nothing (the literal check
  // reports the latter).
  void record_fmt_display(u32 module, ast::ExprIdx arg, ir::TypeIdx element);
  ir::TypeIdx check_fmt_format(u32 module,
                               ast::ExprIdx expr,
                               const ir::TypeIdx* expected,
                               const CheckedModule::FnSig* fn);
  ir::TypeIdx check_io_print(u32 module,
                             ast::ExprIdx expr,
                             const ir::TypeIdx* expected,
                             const CheckedModule::FnSig* fn);
  ir::TypeIdx check_call(u32 module,
                         ast::ExprIdx expr,
                         const ir::TypeIdx* expected);
  // A callee reached through a resolved signature: an unsafe one needs
  // an `unsafe {... }` block at the call site.
  void check_unsafe_call(const CheckedModule::FnSig* fn, diag::Span span);
  // A `comp fn` call happens during compilation only; outside comp
  // evaluation it is an error.
  void check_comp_fn_call(const CheckedModule::FnSig* fn, diag::Span span);
  // An operation the opt-in covers must spell it: with no enclosing
  // `unsafe { ... }` block, the diagnostic names the operation
  void require_unsafe(diag::Span span, std::string_view what);
  // A closure literal: parameters bind from annotations or the
  // expected function type, the body checks as a function body,
  // and the value's type is the signature they make.
  ir::TypeIdx check_closure(u32 module,
                            ast::ExprIdx expr,
                            const ir::TypeIdx* expected);
  // A call through a function value: arity and argument types
  // unify against the signature, and the call records for
  // lowering, which emits it indirectly.
  ir::TypeIdx check_indirect_call(u32 module,
                                  ast::ExprIdx expr,
                                  ast::ExprIdx callee,
                                  const ir::FuncType& sig,
                                  const ir::TypeIdx* expected);
  ir::TypeIdx check_method_call(u32 module,
                                ast::ExprIdx expr,
                                const ir::TypeIdx* expected);
  ir::TypeIdx check_field(
      u32 module,
      ast::ExprIdx expr,
      const ir::TypeIdx* expected,
      analyzer::ReferenceAccess access = analyzer::ReferenceAccess::Read);
  ir::TypeIdx check_struct_expr(u32 module,
                                ast::ExprIdx expr,
                                const ir::TypeIdx* expected);
  ir::TypeIdx check_range(u32 module,
                          ast::ExprIdx expr,
                          const ir::TypeIdx* expected);
  ir::TypeIdx check_question(u32 module,
                             ast::ExprIdx expr,
                             const ir::TypeIdx* expected);
  ir::TypeIdx check_cast(u32 module,
                         ast::ExprIdx expr,
                         const ir::TypeIdx* expected);
  ir::TypeIdx check_asm(u32 module,
                        ast::ExprIdx expr,
                        const ir::TypeIdx* expected);
  ir::TypeIdx check_index(u32 module,
                          ast::ExprIdx expr,
                          const ir::TypeIdx* expected);
  // `a[i]` where the receiver is a nominal type: resolves the `Index`
  // or `IndexMut` spec implementation, checks the index argument
  // against the spec's parameter, and records the call lowering emits.
  // `mutating` selects the spec, which is what a place position needs.
  ir::TypeIdx check_spec_index(u32 module,
                               ast::ExprIdx expr,
                               ir::TypeIdx receiver,
                               ir::TypeIdx position,
                               ast::ExprIdx index_expr,
                               const ir::TypeIdx* expected,
                               bool mutating);
  // `a == b` over a nominal type: resolves the `PartialEq`
  // implementation and records the call lowering emits.
  ir::TypeIdx check_spec_equality(u32 module,
                                  ast::ExprIdx expr,
                                  ir::TypeIdx type,
                                  const ir::TypeIdx* expected);
  // `a op b` (and `-a`) over a nominal type: resolves the operator
  // spec's implementation and records the call lowering emits. The
  // spec is named by the operator's spelling (`Add`, `neg`), which is
  // what its canonical shape fixed.
  ir::TypeIdx check_spec_arithmetic(u32 module,
                                    ast::ExprIdx expr,
                                    ir::TypeIdx type,
                                    std::string_view spec_name,
                                    std::string_view method_name,
                                    u32 params,
                                    const ir::TypeIdx* expected);
  // `a < b` and its siblings over a nominal type: resolves the
  // `PartialOrd` implementation and records the call lowering emits.
  ir::TypeIdx check_spec_ordering(u32 module,
                                  ast::ExprIdx expr,
                                  ir::TypeIdx type,
                                  const ir::TypeIdx* expected);
  // Element access: `receiver[integer]`, already checked. The expected
  // type, when given, is the element type.
  ir::TypeIdx check_element_index(ir::TypeIdx receiver,
                                  ir::TypeIdx position,
                                  ast::ExprIdx index_expr,
                                  const ir::TypeIdx* expected,
                                  diag::Span span);
  // Run access: `receiver[range]`, the range already checked. A fixed
  // array yields the bare `[E]`, which `unsized` reports: only a
  // borrow can name it. A slice reference re-slices to its own kind,
  // and `str` to `str`.
  ir::TypeIdx check_run_index(ir::TypeIdx receiver,
                              ir::TypeIdx element,
                              const ir::TypeIdx* expected,
                              diag::Span span,
                              bool& unsized);
  // `&a[range]` and its `mut` form. The borrow names the run of a
  // fixed array; borrowing a view has no place behind it, so it is
  // rejected here rather than in lowering.
  ir::TypeIdx check_borrow_of_index(u32 module,
                                    ast::ExprIdx expr,
                                    const ast::ExprBorrow& borrow,
                                    const ir::TypeIdx* expected);
  // The element type of a `Range<T>` instantiation; false for any
  // other type.
  bool range_element(ir::TypeIdx type, ir::TypeIdx& element) const;
  void check_cond(u32 module, ast::CondIdx cond, bool& binds);
  ir::TypeIdx check_if(u32 module,
                       ast::ExprIdx expr,
                       const ir::TypeIdx* expected);
  void check_exhaustive(u32 module,
                        ir::TypeIdx scrutinee,
                        std::span<const ast::ExprMatchArm> arms,
                        diag::Span span);
  // Whether the pattern is irrefutable for `type`. A binding is; a bare
  // name that spells a fieldless variant is a constructor, so it is not.
  bool pattern_is_wildcard(ir::TypeIdx type, ast::PatternIdx pattern);
  // The declaration a nominal type came from. A field or a payload
  // copies the type node, so its index is not the one the nominal
  // registered; the shape it points at decides then.
  const ast::ItemNode* nominal_decl(ir::TypeIdx type, ast::ItemKind kind);
  // The variants of an enum type, when the type names one.
  std::span<const ast::ItemEnumVariant> enum_variants(ir::TypeIdx type);
  // Whether `name` spells a fieldless variant of `type`. The exhaustiveness
  // matrix asks this once per arm and row, so a declaration long enough for
  // the walk to cost the arm count times the variant count answers from an
  // index instead.
  bool spells_fieldless_variant(ir::TypeIdx type, std::string_view name);
  // The index of the variant `name` spells among `variants`, which `item`
  // declares, or INVALID_IDX when none does. A declaration long enough for
  // the walk to cost the arm count times the variant count answers from an
  // index instead.
  [[nodiscard, gnu::always_inline]] u32 variant_index_of(
      ast::ItemIdx item,
      std::span<const ast::ItemEnumVariant> variants,
      std::string_view name) {
    if (variants.size() > INDEX_MIN) {
      return variant_index_of_indexed(item, variants, name);
    }
    for (u32 i = 0; i < static_cast<u32>(variants.size()); ++i) {
      if (variants[i].name.name == name) {
        return i;
      }
    }
    return base::INVALID_IDX;
  }
  [[nodiscard]] u32 variant_index_of_indexed(
      ast::ItemIdx item,
      std::span<const ast::ItemEnumVariant> variants,
      std::string_view name);
  // The fields of a struct type, when the type names one.
  std::span<const ast::ItemStructField> struct_fields(ir::TypeIdx type);
  // Whether the pattern rows cover every value of their columns:
  // Maranget's specialization, one column at a time, so a nested
  // payload no arm reaches is a hole the way a missing variant is.
  bool patterns_cover(std::span<const ir::TypeIdx> types,
                      std::vector<std::vector<ast::PatternIdx>> rows);
  void collect_bool_literals(ast::PatternIdx pattern,
                             std::vector<bool>& covered) const;
  [[gnu::always_inline]] void mark_variant_covered(
      ast::PatternIdx pattern,
      ast::ItemIdx item,
      std::span<const ast::ItemEnumVariant> variants,
      std::vector<bool>& covered);
  ir::TypeIdx check_match(u32 module,
                          ast::ExprIdx expr,
                          const ir::TypeIdx* expected);
  ir::TypeIdx check_expr(u32 module,
                         ast::ExprIdx expr,
                         const ir::TypeIdx* expected);
  ir::TypeIdx check_array(u32 module,
                          ast::ExprIdx expr,
                          const ir::TypeIdx* expected);
  ir::TypeIdx check_expr_inner(u32 module,
                               ast::ExprIdx expr,
                               const ir::TypeIdx* expected);
  ir::TypeIdx check_block(u32 module,
                          ast::BlockIdx block,
                          const ir::TypeIdx* expected);
  ir::TypeIdx check_place(u32 module, ast::ExprIdx place);
  // Checks one statement and answers the type an expression
  // statement left behind, void otherwise; a block reads `!` from it
  // to know the statement does not fall through.
  ir::TypeIdx check_stmt(u32 module, ast::StmtIdx stmt);
  bool contains_mut_ref(ir::TypeIdx idx, std::vector<u32>& visited);
  // Answers whether the definition-site check recorded a body a call
  // may stand in for: false for a nested or concrete
  // check, and for a body that keeps its per-instantiation check.
  bool check_fn(u32 module, ast::ItemIdx fn, const ir::TypeIdx* self);
  // Appends one function instance with the digest of its arguments and
  // links it into the chain its item and module share.
  void push_fn_instance(ast::ItemIdx item,
                        u32 module,
                        const std::vector<ir::TypeIdx>& args,
                        u64 digest,
                        u32 sig_index,
                        u32 inst);
  // Moves the instance at `index` from the chain `old_key` heads to the head
  // of the chain `new_key` heads.
  void relink_fn_instance(usize index, u64 old_key, u64 new_key);
  // The per-function state a nested body check writes: every field
  // `check_fn` mutates on its way through a body, plus the two scopes a
  // nested check appends to.
  struct FnStateScope {
    ir::TypeIdx ret = ir::TypeIdx::invalid();
    u32 loop = 0;
    bool in_fn = false;
    bool bind_comp_known = false;
    bool reported_too_deep = false;
    u32 cur_inst = 0;
    u32 comp_depth = 0;
    usize specs = 0;
    usize param_scope = 0;

    void save(Checker& checker);
    void restore(Checker& checker);
  };
  void check_main(u32 module, ast::ItemIdx fn);
  void check_bodies();
  // Checks every generic body once, against its parameters :
  // a dedicated pass whose type-parameter scope is the Param nodes and
  // whose records carry PARAM_INST, so no other check and no lowering
  // reads them. An item whose parameters cannot stand in yet - a value
  // parameter, an owning `fn()` slot - stays per-instantiation.
  void check_generic_bodies();
  // The declared parameter the index names in the definition-site
  // check's scope, or null.
  const ast::GenericParam* param_at(u32 index) const;
  // Whether the declared parameters can stand in for the item's types:
  // false for a value parameter or an owning `fn()` slot.
  bool parametric_scope_ok(std::span<const ast::GenericParam> impl_params,
                           std::span<const ast::GenericParam> own) const;
  // What the definition-site check did for one item's body :
  // a call instantiates a once-checked body and the lowering clones it,
  // while anything else keeps its per-instantiation check.
  enum class StandIn : u8 { Once, PerInstantiation };
  // Checks one item's body once under the parametric scope, answering
  // what that check stood in for.
  StandIn check_generic_body(u32 module,
                             ast::ItemIdx item,
                             std::span<const ast::GenericParam> impl_params,
                             ast::TypeIdx target,
                             bool has_target);
  // Whether the record a check is making belongs to the definition-
  // site pass: calls then resolve signatures without checking callee
  // bodies, and a receiver naming a parameter dispatches through its
  // declared bounds.
  bool parametric_mode() const;
  // Whether a type names a type parameter, directly or behind one
  // reference: such a value's operators dispatch through the
  // parameter's declared bounds.
  bool is_param_value(ir::TypeIdx type) const;
  // A call through a value whose type is a type parameter :
  // the parameter's `Fn` bound provides `call`, and the call's
  // arguments are the elements of the bound's tuple.
  ir::TypeIdx check_param_call(u32 module,
                               ast::ExprIdx expr,
                               ast::ExprIdx callee,
                               ir::TypeIdx param,
                               const ir::TypeIdx* expected);
  // The method the parameter's declared bounds provide under `name`:
  // a bound spec declares it, and its signature resolves with the
  // bound's arguments and `Self` at the parameter. Reports and answers
  // null when no bound provides the method.
  const CheckedModule::MethodInfo* lookup_param_method(
      ir::TypeIdx param,
      std::string_view name,
      u32 module,
      diag::Span span,
      bool spec_only,
      u32 spec_filter,
      std::span<const ast::TypeIdx> method_type_args);
  // One bound annotation a declared parameter carries: the spec it
  // names, when that spec is in scope, and the path its arguments
  // resolve through.
  struct DeclaredBound {
    u32 spec = U32_MAX;
    ast::TypePath path;
  };
  // The bound annotations of a declared parameter, in order: the first
  // annotation (`T: A`) and the `+` bounds. An annotation that is no
  // path or names no spec in scope contributes nothing.
  void declared_bounds(u32 module,
                       const ast::GenericParam& param,
                       std::vector<DeclaredBound>& out);
  // Whether the parameter's declared bounds include `spec` over
  // `spec_args`: the implication a parametric call checks in place of
  // an implementation.
  bool param_declares_bound(u32 index,
                            u32 spec,
                            std::span<const ir::TypeIdx> spec_args,
                            u32 module);
  CheckedModule empty_module(u32 module);
};

}  // namespace analyzer
