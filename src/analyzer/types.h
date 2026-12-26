// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <deque>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "ir/type.h"

namespace analyzer {

// Sentinel for "no generic instantiation": table entries recorded
// outside any instantiation-time checking carry this key.
constexpr u32 NO_INST = 0xFFFFFFFFu;

// Sentinel for the definition-site check's instantiation key: a
// generic body checked once against its parameters records under this
// key, and a later pass keys on it to leave the body to the
// specialization pass.
constexpr u32 PARAM_INST = 0xFFFFFFFEu;

// The compiler-owned wrapper that lets storage hold an uninitialized
// value: its spelling is how the checker and the lowering recognize it.
constexpr std::string_view MAYBE_UNINIT_NAME = "MaybeUninit";

// Sentinel for an inherent method: `MethodInfo::spec` carries the
// index of the implemented spec in the checker's spec table, and
// this for methods from inherent impl blocks.
constexpr u32 NO_SPEC = 0xFFFFFFFFu;

// How a reference uses the name it resolved to. The editor distinguishes
// a write to a binding from a read when it highlights its sites.
enum class ReferenceAccess : u8 { Read, Write };

// Per-module type information for type checking and lowering. All TypeIdx
// refer to the package Storage below; all views borrow source bytes.
struct CheckedModule {
  u32 module;

  struct NamedType {
    std::string_view name;
    ir::TypeIdx type;
  };
  std::vector<NamedType> types;
  // Field names parallel to ir::StructType field lists, per struct.
  struct StructInfo {
    // The declaration the nominal came from; a generic instantiation
    // names its declaration's item.
    ast::ItemIdx item;
    ir::TypeIdx type;
    std::vector<std::string_view> fields;
  };
  std::vector<StructInfo> structs;
  // Variant names in declaration order (the index is the discriminant),
  // mirroring structs for matches and construction.
  struct EnumInfo {
    ast::ItemIdx item;
    std::string_view name;
    ir::TypeIdx type;
    std::vector<std::string_view> variants;
  };
  std::vector<EnumInfo> enums;
  struct FnSig {
    std::string_view name;
    std::vector<ir::TypeIdx> params;
    ir::TypeIdx ret;
    // Declaring item for body lowering (invalid for synthesized entries).
    ast::ItemIdx item;
    // Instantiation this signature was checked under; NO_INST for
    // non-generic functions. Lowering keys the callee body by it.
    u32 inst = NO_INST;
    // True for a method's signature. Methods share this table so
    // lowering can name them by index, but a bare call reaches free
    // functions only, whatever order the declarations appear in.
    bool is_method = false;
    // Calling this function is an operation that needs an unsafe
    // block.
    bool is_unsafe = false;
    // A `comp fn`: the call is evaluated during compilation only
    bool is_comp = false;
    // An `extern "C"` declaration: the name is the symbol
    // the linker resolves, and the body lives outside the program.
    bool is_extern = false;
    // A parameter written `args: ..` or `args: T..` collects the call's
    // remaining arguments; the slot is not part of `params`. An invalid
    // `variadic_element` means untyped.
    bool is_variadic = false;
    ir::TypeIdx variadic_element = ir::TypeIdx(base::INVALID_IDX);
    // The `#[inline(...)]` hint on the declaration.
    ir::InlineKind inline_kind = ir::InlineKind::None;
  };
  // Lazily-instantiated generic methods append signatures during body
  // checking, so element addresses must stay stable: never
  // reallocate-held.
  std::deque<FnSig> functions;
  // Inherent methods per impl block, including associated functions
  // (receiver None). Mirrors the resolved signatures above so call
  // checking can match (self type, name) without re-walking AST.
  // Spec implementations register here too, carrying their spec; the
  // method phase of lookup skips those, and lowering treats both the
  // same, since dispatch is fully static.
  enum class ReceiverKind : u8 { None, ByValue, Shared, Exclusive };
  struct MethodInfo {
    ir::TypeIdx self_type;
    std::string_view name;
    std::vector<ir::TypeIdx> params;
    ir::TypeIdx ret;
    ReceiverKind receiver;
    ast::ItemIdx item;
    // The type's destructor: `fn drop(self: Self)`. The compiler calls
    // it where the value ends, so it consumes the value and the
    // borrow checker sees that as a move.
    bool is_drop = false;
    // Index of the implemented spec in the checker's spec table;
    // NO_SPEC for methods from inherent impl blocks.
    u32 spec = NO_SPEC;
    // Explicit type arguments of a method that declares its own type
    // parameters, in declaration order; empty for every other method.
    // The symbol and the lowered instance key on them.
    std::vector<ir::TypeIdx> method_args;
    // The instantiation key this method's body was checked under: the
    // nominal's instance for a plain method, a fresh number when the
    // method has its own type arguments. Side tables key on it.
    u32 method_inst = NO_INST;
  };
  // Destructor glue for one type: the `drop` method to call, as an
  // index into `modules[module].methods`. A method reached through a
  // generic impl is the instantiation the checker produced, so its
  // `self_type` already names the concrete type it destroys.
  struct DropGlue {
    u32 module = base::INVALID_IDX;
    u32 index = base::INVALID_IDX;
  };
  // Lazily-instantiated generic methods append during body checking,
  // so element addresses must stay stable: never reallocate-held.
  std::deque<MethodInfo> methods;
  struct StaticInfo {
    std::string_view name;
    // The declaration this entry describes, so a reference can name
    // the span the source wrote.
    ast::ItemIdx item = ast::ItemIdx::invalid();
    ir::TypeIdx type;
    // Initializer for const inlining (invalid for statics in lowering).
    ast::ExprIdx init;
    bool is_const = false;
    // Module that declares the item. A use from elsewhere checks and
    // evaluates the initializer here, never in the importing scope.
    u32 module = 0;
    // The declaration's `pub`; a static or const of another module is
    // reachable only through it.
    bool is_pub = false;
    // The `#[mangle(...)]` setting, if any. Recorded with the item;
    // statics carry no lowered storage yet, so it has no symbol
    // effect until they do.
    ast::MangleKind mangle = ast::MangleKind::Default;
  };
  std::vector<StaticInfo> statics;
  // A compile-time value owned by a type, declared inside an inherent
  // `impl`. It is not a module static: the owner is part of its name, and
  // it is named `Type::NAME`. The initializer is evaluated in the module
  // that declared it, the way a module const's is.
  struct AssociatedConstInfo {
    std::string_view name;
    ast::ItemIdx item = ast::ItemIdx::invalid();
    ir::TypeIdx owner = ir::TypeIdx::invalid();
    ir::TypeIdx type = ir::TypeIdx::invalid();
    ast::ExprIdx init = ast::ExprIdx::invalid();
    u32 module = 0;
    bool is_pub = false;
  };
  std::vector<AssociatedConstInfo> associated_consts;
  // Where an expression or a type position read `Type::CONST`. Lowering
  // and comp evaluation use the recorded entry instead of resolving the
  // path again. Keyed by path, which both an expression and an array
  // length carry.
  struct AssociatedConstUse {
    ast::PathIdx path = ast::PathIdx::invalid();
    const AssociatedConstInfo* declaration = nullptr;
  };
  std::vector<AssociatedConstUse> associated_const_uses;
  // The declaration may live in another module, so the use keeps the
  // declaration rather than an index into the using module's table.
  std::unordered_map<u32, const AssociatedConstInfo*>
      associated_const_use_by_path;
  [[nodiscard]] const AssociatedConstInfo* associated_const_of(
      ast::PathIdx path) const {
    const auto found = associated_const_use_by_path.find(path.idx);
    return found == associated_const_use_by_path.end() ? nullptr
                                                       : found->second;
  }
  void record_associated_const_use(ast::PathIdx path,
                                   const AssociatedConstInfo* declaration) {
    if (associated_const_use_by_path.contains(path.idx)) {
      return;
    }
    associated_const_use_by_path.emplace(path.idx, declaration);
    associated_const_uses.push_back({path, declaration});
  }
  // A static or const an expression named through a qualification
  // (`mod::ITEM`). The 1-segment case lowers through the declaring
  // module directly; a qualified path can not, so the use keeps the
  // declaration the check picked, keyed by the path alone - the path
  // is the same node in the expression and its lowering.
  struct StaticUse {
    ast::PathIdx path = ast::PathIdx::invalid();
    const StaticInfo* declaration = nullptr;
  };
  std::vector<StaticUse> static_uses;
  std::unordered_map<u32, const StaticInfo*> static_use_by_path;
  [[nodiscard]] const StaticInfo* static_of(ast::PathIdx path) const {
    const auto found = static_use_by_path.find(path.idx);
    return found == static_use_by_path.end() ? nullptr : found->second;
  }
  void record_static_use(ast::PathIdx path, const StaticInfo* declaration) {
    if (static_use_by_path.contains(path.idx)) {
      return;
    }
    static_use_by_path.emplace(path.idx, declaration);
    static_uses.push_back({path, declaration});
  }
  // Lowering side tables: every checked expression records its type,
  // and every checked call records its callee, so lowering never
  // re-resolves paths or re-derives types. `inst` keys entries
  // checked under a generic instantiation (NO_INST otherwise).
  // No entry: the empty link, and the base of a module that has not
  // recorded a type yet.
  static constexpr u32 NO_ENTRY = base::INVALID_IDX;
  struct ExprType {
    ast::ExprIdx expr;
    ir::TypeIdx type;
    u32 inst = NO_INST;
    // The entry this module recorded for the same expression just
    // before this one. A re-checked expression keeps its last answer (a
    // bare literal is re-checked against its sibling's type), so the
    // newer entry becomes the one a lookup finds first.
    u32 previous = NO_ENTRY;
  };
  std::vector<ExprType> expr_types;
  // The newest entry recorded for each expression, indexed from
  // `expr_base`. A module checks the expressions of its own items, so
  // their indices form a short run and one slot per expression of it
  // finds them without hashing the key: an expression is recorded once
  // per instantiation it is checked under, and the chain behind each
  // slot holds the earlier answers.
  std::vector<u32> expr_head;
  // The expression `expr_head` starts at, or NO_ENTRY while empty.
  u32 expr_base = NO_ENTRY;
  // Records the type a check gave an expression under an instantiation.
  // Entries are appended, never overwritten, so a lookup is a walk down
  // the chain an expression's latest answer starts.
  void record_expr_type(ast::ExprIdx expr, ir::TypeIdx type, u32 inst) {
    if (expr_base == NO_ENTRY || expr.idx < expr_base) {
      grow_expr_head_down(expr.idx);
    }
    const usize slot = expr.idx - expr_base;
    if (slot >= expr_head.size()) {
      // A module's expressions arrive in a run that grows upwards, so
      // growing by half again keeps the resizes rare without wasting
      // slots on a run that turns out wide.
      expr_head.resize(slot + 1 + (slot >> 1), NO_ENTRY);
    }
    const u32 head = expr_head[slot];
    expr_types.push_back({expr, type, inst, head});
    expr_head[slot] = static_cast<u32>(expr_types.size() - 1);
  }
  // Reaches back to an expression recorded before the ones this module
  // has seen: only an item checked out of order does that.
  void grow_expr_head_down(u32 expr) {
    if (expr_base == NO_ENTRY) {
      expr_base = expr;
      expr_head.resize(1, NO_ENTRY);
      return;
    }
    const usize added = expr_base - expr;
    expr_head.insert(expr_head.begin(), added, NO_ENTRY);
    expr_base = expr;
  }
  struct CallTarget {
    ast::ExprIdx callee;
    bool is_method;
    u32 module;
    u32 index;
    u32 inst = NO_INST;
  };
  std::vector<CallTarget> call_targets;
  // Key of a call target: the callee expression and the instantiation it was
  // recorded under.
  [[nodiscard]] static u64 call_target_key(ast::ExprIdx callee, u32 inst) {
    return (static_cast<u64>(callee.idx) << 32) | static_cast<u64>(inst);
  }
  // Where a call target sits, by that key. Resolving one walked the module's
  // list, and the entry module's list grows with the package: every call it
  // makes is an entry, and lowering each of them walked all of them.
  std::unordered_map<u64, u32> call_target_by_key;
  // Where the `Display` dispatch a format argument reaches sits. A method
  // call the argument performs records its own call under the argument's
  // expression, so the two dispatches key in separate tables: the piece
  // reads the dispatch, not whatever call the argument spells.
  std::unordered_map<u64, u32> display_target_by_key;
  // One use of a value parameter as an ordinary value: the constant to
  // splice, the annotation type it carries, and the instantiation the
  // body was checked under. Lowering emits the value where the path is.
  struct ValueSplice {
    ast::ExprIdx expr;
    u32 inst = NO_INST;
    u64 value = 0;
    ir::TypeIdx type;
  };
  std::vector<ValueSplice> value_splices;
  // Key of a value splice: the expression and the instantiation it was
  // recorded under, exactly like a call target.
  [[nodiscard]] static u64 value_splice_key(ast::ExprIdx expr, u32 inst) {
    return (static_cast<u64>(expr.idx) << 32) | static_cast<u64>(inst);
  }
  std::unordered_map<u64, u32> value_splice_by_key;
  // The lowering side tables answer through these queries, so the
  // keying and the duplicate rule stay here and no reader scans its
  // own table. An expression's type is the last answer recorded for
  // it; every other table records once per key, and the first entry
  // stands.
  [[nodiscard]] const ExprType* expr_type_of(ast::ExprIdx expr,
                                             u32 inst) const {
    if (expr_base == NO_ENTRY || expr.idx < expr_base ||
        expr.idx - expr_base >= expr_head.size()) {
      return nullptr;
    }
    for (u32 entry = expr_head[expr.idx - expr_base]; entry != NO_ENTRY;
         entry = expr_types[entry].previous) {
      if (expr_types[entry].inst == inst) {
        return &expr_types[entry];
      }
    }
    return nullptr;
  }
  [[nodiscard]] const CallTarget* callee_of(ast::ExprIdx callee,
                                            u32 inst) const {
    const auto found = call_target_by_key.find(call_target_key(callee, inst));
    return found == call_target_by_key.end() ? nullptr
                                             : &call_targets[found->second];
  }
  [[nodiscard]] const CallTarget* display_target_of(ast::ExprIdx arg,
                                                    u32 inst) const {
    const auto found = display_target_by_key.find(call_target_key(arg, inst));
    return found == display_target_by_key.end() ? nullptr
                                                : &call_targets[found->second];
  }
  [[nodiscard]] const ValueSplice* value_splice_of(ast::ExprIdx expr,
                                                   u32 inst) const {
    const auto found = value_splice_by_key.find(value_splice_key(expr, inst));
    return found == value_splice_by_key.end() ? nullptr
                                              : &value_splices[found->second];
  }
  // One closure literal: the signature lowering compiles the body
  // against, with the parameters it binds. Keyed by the closure
  // expression; the body stays in the AST. `inst` keys entries
  // checked under a generic instantiation (NO_INST otherwise).
  struct ClosureParam {
    std::string_view name;
    ir::TypeIdx type;
    bool is_mut = false;
    // Where the parameter sits in the closure's signature. Wildcards
    // take a slot without a name, so a named parameter's position in
    // `params` is not its position in the entry block.
    u32 slot = 0;
  };
  struct ClosureLit {
    ast::ExprIdx expr;
    std::vector<ClosureParam> params;
    ir::TypeIdx ret;
    ast::ExprIdx body;
    u32 inst = NO_INST;
    // The nominal type this literal interned: a one-field struct whose
    // field is the environment tuple. The value owns its captures, and
    // its `Copy`-ness is the environment's.
    ir::TypeIdx self_type = ir::TypeIdx::invalid();
    // The bare function type the literal coerces to. The view of a
    // nominal borrows the value's environment, so both forms share one
    // signature.
    ir::TypeIdx func_type = ir::TypeIdx::invalid();
    // The declared captures, in list order: the name lowering binds,
    // the mode the list declared, and the outer local's type. Lowering
    // builds the environment from these.
    struct Capture {
      std::string_view name;
      ast::CaptureMode mode = ast::CaptureMode::Move;
      ir::TypeIdx type;
    };
    std::vector<Capture> captures;
  };
  std::vector<ClosureLit> closures;
  // Where the closure literal recorded for an expression under an
  // instantiation sits; a key records once, and the first entry stands.
  std::unordered_map<u64, u32> closure_by_key;
  [[nodiscard]] static u64 closure_key(ast::ExprIdx expr, u32 inst) {
    return (static_cast<u64>(expr.idx) << 32) | static_cast<u64>(inst);
  }
  // One call through a function value: the callee expression holds
  // the value, and the signature comes from its function type.
  struct IndirectCall {
    ast::ExprIdx callee;
    u32 inst = NO_INST;
  };
  std::vector<IndirectCall> indirect_calls;
  // Where the indirect call recorded for a callee under an
  // instantiation sits; a key records once, and the first entry stands.
  std::unordered_map<u64, u32> indirect_call_by_key;
  [[nodiscard]] static u64 indirect_call_key(ast::ExprIdx callee, u32 inst) {
    return (static_cast<u64>(callee.idx) << 32) | static_cast<u64>(inst);
  }
  // One named function coerced to a closure value: its code with a
  // null environment. Keyed by the path expression. `generic` is set
  // when the generic instantiation's address, not the definition, is
  // what the value carries.
  struct ClosureFn {
    ast::ExprIdx expr;
    u32 module;
    u32 index;
    u32 inst = NO_INST;
    bool generic = false;
  };
  std::vector<ClosureFn> closure_fns;
  // Where the named-function closure recorded for an expression under
  // an instantiation sits; a key records once, and the first entry
  // stands.
  std::unordered_map<u64, u32> closure_fn_by_key;
  [[nodiscard]] static u64 closure_fn_key(ast::ExprIdx expr, u32 inst) {
    return (static_cast<u64>(expr.idx) << 32) | static_cast<u64>(inst);
  }
  [[nodiscard]] const ClosureLit* closure_of(ast::ExprIdx expr,
                                             u32 inst) const {
    const auto found = closure_by_key.find(closure_key(expr, inst));
    return found == closure_by_key.end() ? nullptr : &closures[found->second];
  }
  [[nodiscard]] const ClosureFn* closure_fn_of(ast::ExprIdx expr,
                                               u32 inst) const {
    const auto found = closure_fn_by_key.find(closure_fn_key(expr, inst));
    return found == closure_fn_by_key.end() ? nullptr
                                            : &closure_fns[found->second];
  }
  [[nodiscard]] const IndirectCall* indirect_call_of(ast::ExprIdx callee,
                                                     u32 inst) const {
    const auto found =
        indirect_call_by_key.find(indirect_call_key(callee, inst));
    return found == indirect_call_by_key.end() ? nullptr
                                               : &indirect_calls[found->second];
  }
  // Variant resolution for lowering: every checked variant use records
  // its meaning so lowering never re-resolves paths. `variant` is the
  // declaration-order index and doubles as the enum discriminant.
  struct VariantUse {
    ast::PathIdx path;
    ir::TypeIdx enum_type;
    u32 variant = 0;
    u32 inst = NO_INST;
  };
  std::vector<VariantUse> variants;
  // One name reference the checker resolved, with the declaration it
  // resolved to, both as source spans. The language server reads these
  // so definition and references answer from the checker's own
  // resolution instead of resolving the name a second time.
  struct Reference {
    diag::Span site;
    diag::Span declaration;
    ReferenceAccess access = ReferenceAccess::Read;
  };
  std::vector<Reference> references;
};

// One instantiation of a generic function or intrinsic: the type
// arguments it bound plus the index of the `FnSig` it registered.
struct FnInstance {
  ast::ItemIdx item;
  // Module the signature registered in; `sig_index` indexes its
  // `functions`.
  u32 module = 0;
  // Position in `Checker::fn_instance_head_`: the previous instance of
  // the same item, module and argument digest, or `base::INVALID_IDX`
  // when this is the first. A request walks this chain instead of the
  // instances minted for other arguments.
  u32 prev_same_args = base::INVALID_IDX;
  std::vector<ir::TypeIdx> args;
  // Digest of `args` under `Checker::args_digest`: a chain walk skips an
  // instance whose digest differs instead of comparing its arguments.
  u64 args_digest = 0;
  u32 sig_index = 0;
  // Key into the shared instantiation numbering that keys lowering
  // side tables. Claimed for every function before its body is
  // checked, so a recursive call keys the same context.
  u32 inst = NO_INST;
};

// One generic item whose body the definition-site check checked once
// : the signature it resolved under the item's own type
// parameters, which the lowering emits as the parametric function.
struct ParametricBody {
  u32 module = 0;
  ast::ItemIdx item = ast::ItemIdx::invalid();
  std::vector<ir::TypeIdx> params;
  ir::TypeIdx ret = ir::TypeIdx::invalid();
  // The impl's self type for a method or associated function; invalid
  // for a free function.
  ir::TypeIdx self_type = ir::TypeIdx::invalid();
  CheckedModule::ReceiverKind receiver = CheckedModule::ReceiverKind::None;
  // The declared type parameters, impl's first; slots 0..param_count-1
  // name the `Param` nodes the signature and body use.
  u32 param_count = 0;
  // A body whose compile-time values read a parameter's layout: the
  // value is the instantiation's to answer, so the item stays checked
  // at its calls.
  bool per_instantiation = false;
};

struct CheckedPackage {
  ModuleTree tree;
  // Verified when the checker built them; lowering reseeds its builder
  // from this proof instead of re-verifying.
  ir::VerifiedStorage types;
  // Aligned with tree.modules by index.
  std::vector<CheckedModule> modules;
  // Every generic enum instantiation type, aligned with the
  // checker's instantiation order; indexes key lowering tables.
  std::vector<ir::TypeIdx> generic_insts;
  // Type arguments bound to each generic function or intrinsic, in the
  // same instantiation order as the signature they registered.
  std::vector<FnInstance> fn_insts;
  // The generic items the definition-site check checked once, in the
  // order it reached them.
  std::vector<ParametricBody> parametric_bodies;
  // Maps a struct/enum field storage copy back to the type it was
  // copied from, as (copy, origin) pairs. Lowering follows these so a
  // field's copied type resolves to its declaring nominal.
  std::vector<std::pair<ir::TypeIdx, ir::TypeIdx>> type_origins;
  // Aligned with `types` by type index: whether ending a value of that
  // type runs code, and which `drop` method to run when the type's own
  // destructor is what runs. Types that only *contain* something
  // destructible have no glue of their own; the destructor of the
  // containing value walks them.
  std::vector<CheckedModule::DropGlue> drop_glue;
  std::vector<u8> needs_drop;
  // Types that are never moved: the anchor and anything
  // holding one. Parallel to the type table.
  std::vector<u8> not_movable;
  // One spec declaration, in checker order. A MethodInfo's spec field
  // indexes this list; the LSP reads it to reach the implementations.
  struct SpecDecl {
    std::string_view name;
    ast::ItemIdx item;
  };
  std::vector<SpecDecl> specs;
  // One spec implementation block: the spec it implements and its item.
  // A primitive target carries its type; a nominal target carries the
  // declaration, with `generic` set when the target spells an impl
  // parameter. Enough for an editor to ask whether a type implements a
  // spec without holding the checker's scope.
  struct SpecImplDecl {
    u32 spec = NO_SPEC;
    ast::ItemIdx item = ast::ItemIdx::invalid();
    ir::TypeIdx primitive = ir::TypeIdx::invalid();
    ast::ItemIdx nominal = ast::ItemIdx::invalid();
    bool generic = false;
  };
  std::vector<SpecImplDecl> spec_impls;
};

// The static a value path names in `module`: a declaration there, or
// one the module's imports re-export in the value namespace. The
// checker, the lowering, and the comp evaluator ask the same question,
// so the walk lives here rather than once per reader.
const CheckedModule::StaticInfo* find_static(
    std::span<const CheckedModule> modules,
    const ModuleTree& tree,
    u32 module,
    std::string_view name);

// Where each module's own statics sit, by the name they declare: the
// question a value path asks of a module, answered without reading the
// module's whole list. Addresses a reader holds stay valid, since a
// module's static list is only ever appended to.
struct StaticsByModule {
  std::span<const std::unordered_map<std::string_view, u32>> by_name;
};

const CheckedModule::StaticInfo* find_static(
    const StaticsByModule& index,
    std::span<const CheckedModule> modules,
    const ModuleTree& tree,
    u32 module,
    std::string_view name);

// Resolves every type position in the package to interned TypeIdx:
// nominal definitions (structs, enums), signatures, and generic
// instantiations. Reports unknown, duplicate, recursive, and malformed
// types, then checks bodies.
//
// `strings` is the compilation's interner: the storage this returns holds ids
// into it, and lowering and codegen read them back out of it.
base::Result<CheckedPackage, diag::Reported> check_package(
    const ModuleTree& tree,
    ir::PointerWidth width,
    ast::AstArena& ast,
    diag::DiagBag& bag,
    ir::SymbolTable& strings,
    std::span<const StdHint> std_hints = {},
    debug::Profiler* profiler = nullptr);

// Helpers the type pass shares between its translation units.

// The key a witness is recorded under: the instantiation's type arguments
// with the witness slot itself left open, so the two sides of a lookup
// agree whichever stand-in the other side used.
std::vector<ir::TypeIdx> witness_key(std::span<const ir::TypeIdx> args,
                                     usize slot);

// Whether a path head is one the module walk owns: the two relative forms
// and the two neighbor-language spellings that get their own message
bool module_walk_head(std::string_view head);

// Whether a type position mentions any of a declaration's type parameters.
// A spec argument that does is stored as a shape and resolved where the
// target's arguments bind them.
bool type_mentions_params(const ast::AstArena& ast,
                          ast::TypeIdx type,
                          std::span<const ast::GenericParam> params);

// Index of a type parameter in a declaration's parameter list, or the
// parameter count when the name is not a parameter.
u32 param_slot(std::span<const ast::GenericParam> params,
               std::string_view name);

}  // namespace analyzer
