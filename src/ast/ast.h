// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

// Abstract syntax tree nodes: plain data owned by a per-file arena,
// consumed by the parser and later stages. Every node carries its source
// span. Polymorphism is manual: a `kind` field selects the active member
// of a `base::Union` payload, and every pass dispatches on the kind
// before reading `payload.get<T>()`. Vtables are forbidden
// (PRINCIPLES.md), so nothing here has virtual methods.
//
// Grammar coverage (docs/spec/grammar.md):
//   path        -> Path            params     -> ItemFnParam
//   primitive   -> PrimitiveKind   struct     -> ItemStruct, ItemStructField
//   tuple type  -> TypeTuple       enum       -> ItemEnum, ItemEnumVariant
//   ref type    -> TypeRef         impl       -> ItemImpl
//   pattern     -> PatternNode     static     -> ItemStatic
//   literal     -> Literal         const/use  -> ItemConst, ItemUse
//   expressions -> ExprNode        statements -> StmtNode, Block
//   fn          -> ItemFn          closure    -> ExprClosure
//   func type   -> TypeFunc

#include <atomic>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "ast/node_vec.h"
#include "ast/span_arena.h"
#include "config/build_config.h"
#include "diag/span.h"
#include "fpag/base/idx.h"
#include "fpag/base/numeric.h"
#include "fpag/base/union.h"

namespace ast {

namespace details {
template <typename T>
using Idx = base::Idx<T, base::IdxBaseType>;
}

// Forward declarations for cross-references between node families.
struct Block;
struct Cond;
struct ExprNode;
struct ItemNode;
struct Literal;
struct Path;
struct PatternNode;
struct Stmt;
struct StmtNode;
struct TypeNode;

using LiteralIdx = details::Idx<Literal>;
using PathIdx = details::Idx<Path>;
using CondIdx = details::Idx<Cond>;
using BlockIdx = details::Idx<Block>;
using TypeIdx = details::Idx<TypeNode>;
using PatternIdx = details::Idx<PatternNode>;
using ExprIdx = details::Idx<ExprNode>;
using StmtIdx = details::Idx<StmtNode>;
using ItemIdx = details::Idx<ItemNode>;

// Copies a scratch list into the arena; the returned span borrows arena
// storage for the arena's lifetime. A spent arena answers with an empty
// span and marks itself, which is what the parser stops on: the empty
// span is not read as a list of no items.
template <typename T, typename Arena>
[[gnu::always_inline]] std::span<T> copy_to_arena(Arena& arena,
                                                  std::span<const T> items) {
  if (items.empty()) {
    return {};
  }
  T* const out =
      static_cast<T*>(arena.alloc(sizeof(T) * items.size(), alignof(T)));
  if (out == nullptr) [[unlikely]] {
    return {};
  }
  if constexpr (std::is_trivially_copyable_v<T>) {
    std::memcpy(out, items.data(), sizeof(T) * items.size());
  } else {
    std::uninitialized_copy(items.begin(), items.end(), out);
  }
  return std::span<T>(out, items.size());
}

template <typename T, typename Arena>
[[gnu::always_inline]] std::span<T> copy_to_arena(Arena& arena,
                                                  const std::vector<T>& items) {
  return copy_to_arena<T>(arena,
                          std::span<const T>(items.data(), items.size()));
}

// Identifiers and paths

struct Ident {
  std::string_view name;
  diag::Span span;
};

struct Path {
  std::span<const Ident> segments;
  diag::Span span;
};

// Types

enum class PrimitiveKind : u8 {
  I8,
  I16,
  I32,
  I64,
  I128,
  Isize,
  U8,
  U16,
  U32,
  U64,
  U128,
  Usize,
  F32,
  F64,
  Bool,
  Str,
  Char,
  Rune,
};

enum class TypeKind : u8 {
  Primitive,
  Unit,
  Never,
  Str,
  Tuple,
  Array,
  Slice,
  Path,
  Ref,
  RawPtr,
  Func,
  // An owning function type (`fn(params) -> ret`): a value
  // that owns its environment, move-only, against `Func`'s borrowing
  // view. Shares the `TypeFunc` payload.
  OwnFunc,
  // A value argument in a type-argument list (`ArrayVec<T, 4>`). The
  // parsed node names one literal; the analyzer decides from the
  // declared slot whether the argument must be a value.
  Value,
};

struct Type {
  TypeKind kind;
  diag::Span span;
};

struct TypePrimitive {
  PrimitiveKind primitive;
};

struct TypeTuple {
  std::span<const TypeIdx> elements;
};

struct TypeArray {
  TypeIdx element = TypeIdx::invalid();
  u64 count = 0;
  // A named length: a path to a `const` integer value. Exactly one of
  // `count` (a literal) and `length_path` is set.
  PathIdx length_path = PathIdx::invalid();
};

struct TypeSlice {
  TypeIdx element = TypeIdx::invalid();
};

struct TypePath {
  PathIdx path = PathIdx::invalid();
  std::span<const TypeIdx> args;
};

// A literal in a type-argument list. The analyzer resolves the literal
// against the declared slot; a leading `-` is kept out of `spelling`
// so the magnitude reads the same either way.
struct TypeValue {
  LiteralIdx literal = LiteralIdx::invalid();
};

struct TypeRef {
  bool is_mut;
  TypeIdx inner = TypeIdx::invalid();
};

// A raw pointer `*T` or `*mut T`: thin, Copy, and outside the region
// system. Creating one is safe; dereferencing and offsetting are
// operations the unsafe opt-in covers.
struct TypeRawPtr {
  bool is_mut;
  TypeIdx inner = TypeIdx::invalid();
};

// Which calling convention a function value or declaration uses.
// Alcy is the internal convention: the environment precedes the
// parameters. C is the platform C ABI with no environment word.
enum class FnConvention : u8 { Alcy, C };

// A function type `(A, B) -> R`: structural, with captures erased.
// The parameter list is empty for `() -> R`. `convention` distinguishes
// the owning `extern "C" fn(A) -> R` spelling from `fn(A) -> R`.
struct TypeFunc {
  std::span<const TypeIdx> params;
  TypeIdx ret = TypeIdx::invalid();
  FnConvention convention = FnConvention::Alcy;
};

struct TypeNode {
  TypeKind kind;
  diag::Span span;

  // Leaves members uninitialized; parsers set the active member
  // before pushing the node.
  using TypePayload = base::Union<TypePrimitive,
                                  TypeTuple,
                                  TypeArray,
                                  TypeSlice,
                                  TypePath,
                                  TypeRef,
                                  TypeRawPtr,
                                  TypeFunc,
                                  TypeValue>;
  TypePayload payload;
};

struct PrimitiveType : Type {
  PrimitiveKind primitive;
};

struct TupleType : Type {
  std::span<Type* const> elements;
};

struct PathType : Type {
  const Path* path;
  // Empty without "<...>" arguments; the count must match the
  // declaration's parameter list for a generic type.
  std::span<Type* const> args;
};

struct RefType : Type {
  bool is_mut;
  const Type* inner;
};

// Literals

enum class LiteralKind : u8 {
  Integer,
  Float,
  String,
  Char,
  Bool,
};

struct Literal {
  LiteralKind kind;
  diag::Span span;
  // Source spelling of the magnitude (including suffixes and quotes),
  // without a leading `-`; the semantic value is computed on demand by
  // later stages.
  std::string_view spelling;
  // A `-` preceded this literal. Patterns keep the sign here rather
  // than in `spelling`, so the magnitude parses the same either way and
  // only the value differs. Expressions spell negation as `ExprUnary`.
  bool is_negative = false;
};

// Patterns

enum class PatternKind : u8 {
  Wildcard,
  Ident,
  MutIdent,
  // A bare name whose meaning is decided by resolution: a unit variant
  // when it names one, a binding otherwise. Parsing does not look at
  // the name's spelling.
  Name,
  Literal,
  Range,
  Tuple,
  Struct,
  Ref,
  Or,
};

struct Pattern {
  PatternKind kind;
  diag::Span span;
};

struct PatternIdent {
  Ident name;
};

struct PatternLiteral {
  LiteralIdx value = LiteralIdx::invalid();
};

struct PatternRange {
  LiteralIdx start = LiteralIdx::invalid();
  LiteralIdx end = LiteralIdx::invalid();
  bool inclusive = true;
};

struct PatternName {
  PathIdx path;
};

struct PatternTuple {
  PathIdx path = PathIdx::invalid();
  std::span<const PatternIdx> elements;
};

struct FieldPattern {
  Ident name;
  PatternIdx pattern = PatternIdx::invalid();
};

struct PatternStruct {
  PathIdx path = PathIdx::invalid();
  std::span<const FieldPattern> fields;
};

struct PatternRef {
  bool is_mut;
  PatternIdx inner = PatternIdx::invalid();
};

struct PatternOr {
  std::span<const PatternIdx> alternatives;
};

// TODO: PatternPayload contains 2 PatternIdent,
// so it cannot be converted to base::Union.
union PatternPayload {
  PatternPayload() {}
  PatternIdent ident;
  PatternIdent mut_ident;
  PatternName name;
  PatternLiteral literal;
  PatternRange range;
  PatternTuple tuple;
  PatternStruct strukt;
  PatternRef ref;
  PatternOr or_pat;
};

struct PatternNode {
  PatternKind kind;
  diag::Span span;

  // Leaves members uninitialized; parsers set the active member
  // before pushing the node.
  PatternPayload payload;
  // The `for` desugar sets this on the generated `Option::Some(pat)`:
  // the item pattern must match every item, so a refutable one is a
  // check-time error rather than a filter.
  bool for_pattern = false;
  // Set by the parser for declaration heads (locals, parameters, `for`),
  // where a bare name is a binding rather than a unit variant.
  bool binding_context = false;
};

struct WildcardPattern : Pattern {};

struct IdentPattern : Pattern {
  Ident name;
};

struct MutIdentPattern : Pattern {
  Ident name;
};

struct LiteralPattern : Pattern {
  LiteralIdx value = LiteralIdx::invalid();
};

struct TuplePattern : Pattern {
  // Null for plain tuple patterns; set for enum tuple variants.
  const Path* path;
  std::span<Pattern* const> elements;
};

struct StructPattern : Pattern {
  const Path* path;
  std::span<const FieldPattern> fields;
};

struct RefPattern : Pattern {
  bool is_mut;
  const Pattern* inner;
};

struct OrPattern : Pattern {
  std::span<Pattern* const> alternatives;
};

// Expressions

enum class UnaryOp : u8 {
  Neg,
  Not,
  BitNot,
};

enum class BinaryOp : u8 {
  Add,
  Sub,
  Mul,
  Div,
  Mod,
  Pow,
  BitAnd,
  BitOr,
  BitXor,
  Shl,
  Shr,
  Eq,
  NotEq,
  Gt,
  Lt,
  GtEq,
  LtEq,
  And,
  Or,
};

enum class ExprKind : u8 {
  Literal,
  Path,
  Struct,
  Tuple,
  Array,
  Unary,
  Borrow,
  Deref,
  Binary,
  Cast,
  Call,
  MethodCall,
  Field,
  Index,
  Question,
  If,
  Match,
  Loop,
  While,
  Block,
  Return,
  Break,
  Continue,
  Range,
  Closure,
  Asm,
};

// One past the last kind, for tables indexed by an expression's kind.
constexpr u32 EXPR_KIND_COUNT = static_cast<u32>(ExprKind::Asm) + 1;

struct Expr {
  ExprKind kind;
  diag::Span span;
};

struct ExprLiteral {
  LiteralIdx value = LiteralIdx::invalid();
};

struct ExprPath {
  PathIdx idx = PathIdx::invalid();
  // Turbofish arguments from `Name::<T>::member`; empty otherwise.
  std::span<const TypeIdx> type_args;
  // The segment index the turbofish followed, or `base::INVALID_IDX`
  // when there is none. `P::<T>::id` names the owner's arguments and
  // `P::id::<U>` names the member's, so the analyzer reads the
  // position rather than treating every turbofish as the owner's.
  u32 type_args_segment = base::INVALID_IDX;
};

struct ExprFieldInit {
  Ident name;
  ExprIdx value = ExprIdx::invalid();
};

struct ExprStruct {
  PathIdx path = PathIdx::invalid();
  // The path's explicit type arguments, `Holder<i32> { ... }`.
  std::span<const TypeIdx> type_args;
  std::span<const ExprFieldInit> init;
  ExprIdx base_expr = ExprIdx::invalid();
};

struct ExprTuple {
  std::span<const ExprIdx> elements;
};

// Fixed array literal: a list `[a, b, c]`, or a repeat `[e; N]`
// with an invalid `repeat` for lists and zero count.
struct ExprArray {
  std::span<const ExprIdx> elements;
  ExprIdx repeat = ExprIdx::invalid();
  u64 count = 0;
  // A named repeat count: a path to a `const` integer value. Exactly
  // one of `count` (a literal) and `count_path` is set.
  PathIdx count_path = PathIdx::invalid();
};

struct ExprUnary {
  UnaryOp op;
  ExprIdx inner = ExprIdx::invalid();
};

struct ExprBorrow {
  bool is_mut;
  ExprIdx inner = ExprIdx::invalid();
};

// `*place`, the place a reference addresses.
struct ExprDeref {
  ExprIdx inner = ExprIdx::invalid();
};

struct ExprBinary {
  BinaryOp op;
  ExprIdx lhs = ExprIdx::invalid();
  ExprIdx rhs = ExprIdx::invalid();
};

struct ExprCast {
  ExprIdx inner = ExprIdx::invalid();
  TypeIdx type = TypeIdx::invalid();
};

struct ExprCall {
  ExprIdx callee = ExprIdx::invalid();
  // Explicit type arguments from turbofish syntax `f::<T>(...)`;
  // empty when the call relies on inference.
  std::span<const TypeIdx> type_args;
  std::span<const ExprIdx> args;
};

struct ExprMethodCall {
  ExprIdx receiver = ExprIdx::invalid();
  Ident name;
  std::span<const ExprIdx> args;
  // Explicit type arguments for a method that declares its own type
  // parameters (`v.map::<i32>(f)`); empty otherwise.
  std::span<const TypeIdx> type_args;
  // Resolves through spec impls only, never inherent ones. The `for`
  // desugar sets this on the generated `next` call so the cursor must
  // reach the method through `Iterator`, not through a same-named
  // inherent method.
  bool spec_only = false;
};

struct ExprField {
  ExprIdx receiver = ExprIdx::invalid();
  Ident name;
};

struct ExprIndex {
  ExprIdx receiver = ExprIdx::invalid();
  ExprIdx index = ExprIdx::invalid();
};

struct ExprQuestion {
  ExprIdx inner = ExprIdx::invalid();
};

struct ExprIf {
  CondIdx cond = CondIdx::invalid();
  BlockIdx then_block = BlockIdx::invalid();
  BlockIdx else_block = BlockIdx::invalid();
  // `comp if` marks a branch the compiler selects during evaluation.
  bool is_comp = false;
};

struct ExprMatchArm {
  PatternIdx pattern = PatternIdx::invalid();
  ExprIdx body = ExprIdx::invalid();
  // A guard tests after the pattern binds; an invalid expression
  // means the arm matches unconditionally.
  ExprIdx guard = ExprIdx::invalid();
};

struct ExprMatch {
  ExprIdx scrutinee = ExprIdx::invalid();
  std::span<const ExprMatchArm> arms;
};

struct ExprLoop {
  BlockIdx body = BlockIdx::invalid();
  // Set on the loop a `comp for` desugars into.
  bool is_comp = false;
  // Set on every loop the `for` desugar builds, so the evaluator's
  // expansion cap does not depend on the shape of its body.
  bool from_for = false;
};

struct ExprWhile {
  CondIdx cond = CondIdx::invalid();
  BlockIdx body = BlockIdx::invalid();
};

struct ExprBlock {
  BlockIdx block = BlockIdx::invalid();
  bool is_comp = false;
  // An `unsafe { ... }` block: operations that need the opt-in may
  // appear inside it, and its value is the block's.
  bool is_unsafe = false;
};

struct ExprReturn {
  ExprIdx value = ExprIdx::invalid();
};

struct ExprRange {
  ExprIdx start = ExprIdx::invalid();
  ExprIdx end = ExprIdx::invalid();
  bool inclusive;
};

// One closure parameter: a name or `_`, `mut` as in declaration
// patterns, and an optional type. Destructuring waits.
struct ClosureParam {
  Ident name;
  bool is_mut = false;
  bool is_wildcard = false;
  TypeIdx type = TypeIdx::invalid();
};

// How a closure takes a name from its enclosing scope: by value (a
// move, or a copy for a Copy type), by shared reference, or by
// exclusive reference.
enum class CaptureMode : u8 {
  Move,
  Shared,
  Mut,
};

// One entry of a capture list: the local it names, and how the
// closure takes it.
struct Capture {
  Ident name;
  CaptureMode mode = CaptureMode::Move;
};

// A closure `(params) -> body` with an optional capture list.
// `captures` names locals only; an empty list and no list both
// mean the closure sees nothing outside its parameters.
struct ExprClosure {
  // Like the parameters below: the desugarer rewrites each name to
  // its bound spelling.
  std::span<Capture> captures;
  // The desugarer rewrites a parameter's name to its bound spelling, so
  // the span is mutable even though only the parser and that pass write
  // through it.
  std::span<ClosureParam> params;
  ExprIdx body = ExprIdx::invalid();
};

// One operand of an `asm` expression: a register bound to a value or
// captive to the block. `value` is invalid for `Out`.
enum class AsmOperandKind : u8 { In, Out, InOut };

struct AsmOperand {
  AsmOperandKind kind = AsmOperandKind::In;
  // The register name's bytes and span: the name includes no quotes.
  std::string_view reg;
  diag::Span span;
  ExprIdx value = ExprIdx::invalid();
};

struct ExprAsm {
  // The template literal's spelling, quotes included: the bytes are
  // unescaped at the point the template is read.
  std::string_view templ;
  std::span<const AsmOperand> operands;
  // Each clobber is the shared `memory` fence or a register name.
  std::span<const Ident> clobbers;
};

struct ExprNode {
  ExprKind kind;
  diag::Span span;

  // Leaves members uninitialized; parsers set the active member
  // before pushing the node.
  using ExprPayload = base::Union<ExprLiteral,
                                  ExprPath,
                                  ExprStruct,
                                  ExprTuple,
                                  ExprArray,
                                  ExprUnary,
                                  ExprBorrow,
                                  ExprDeref,
                                  ExprBinary,
                                  ExprCast,
                                  ExprCall,
                                  ExprMethodCall,
                                  ExprField,
                                  ExprIndex,
                                  ExprQuestion,
                                  ExprIf,
                                  ExprMatch,
                                  ExprLoop,
                                  ExprWhile,
                                  ExprBlock,
                                  ExprReturn,
                                  ExprRange,
                                  ExprClosure,
                                  ExprAsm>;
  ExprPayload payload;
};

struct LiteralExpr : Expr {
  LiteralIdx value = LiteralIdx::invalid();
};

struct PathExpr : Expr {
  const Path* path;
};

struct FieldInit {
  Ident name;
  const Expr* value;
};

struct StructExpr : Expr {
  const Path* path;
  std::span<const FieldInit> init;
  // Null without a "..base" clause.
  const Expr* base_expr;
};

struct TupleExpr : Expr {
  // Empty elements denote the unit value "()".
  std::span<Expr* const> elements;
};

struct UnaryExpr : Expr {
  UnaryOp op;
  const Expr* inner;
};

struct BorrowExpr : Expr {
  bool is_mut;
  const Expr* inner;
};

struct BinaryExpr : Expr {
  BinaryOp op;
  const Expr* lhs;
  const Expr* rhs;
};

struct CastExpr : Expr {
  const Expr* inner;
  const Type* type;
};

struct CallExpr : Expr {
  const Expr* callee;
  std::span<Expr* const> args;
};

struct MethodCallExpr : Expr {
  const Expr* receiver;
  Ident name;
  std::span<Expr* const> args;
};

struct FieldExpr : Expr {
  const Expr* receiver;
  // Tuple ".0" access synthesizes an Ident holding the digits.
  Ident name;
};

struct IndexExpr : Expr {
  const Expr* receiver;
  const Expr* index;
};

struct QuestionExpr : Expr {
  const Expr* inner;
};

// An `if`/`while` condition: either a plain boolean expression or a
// pattern declaration (`if pat := expr`).
struct Cond {
  bool is_pattern;
  PatternIdx pattern = PatternIdx::invalid();
  ExprIdx init = ExprIdx::invalid();
  ExprIdx value = ExprIdx::invalid();
};

struct IfExpr : Expr {
  const Cond* cond;
  const Block* then_block;
  // Null without an else clause.
  const Block* else_block;
};

struct MatchArm {
  const Pattern* pattern;
  const Expr* body;
};

struct MatchExpr : Expr {
  const Expr* scrutinee;
  std::span<const MatchArm> arms;
};

struct LoopExpr : Expr {
  const Block* body;
};

struct WhileExpr : Expr {
  const Cond* cond;
  const Block* body;
};

struct Block {
  diag::Span span;
  std::span<const StmtIdx> statements;
  // Invalid for blocks ending in a statement; "{}" has no statements
  // and no value.
  ExprIdx value = ExprIdx::invalid();
};

struct BlockExpr : Expr {
  const Block* block;
};

struct ReturnExpr : Expr {
  // Null for bare `ret`.
  const Expr* value;
};

struct RangeExpr : Expr {
  // Null bounds denote an absent endpoint; both null is full "..".
  const Expr* start;
  const Expr* end;
  // Meaningful only with an end bound: true for "..=", false for "..<".
  bool inclusive;
};

struct AsmExpr : Expr {};

struct BreakExpr : Expr {};

struct ContinueExpr : Expr {};

// Statements

// The payload a `use` carries: the path it imports and the alias an
// `as` gave it. Item-level and block-scoped uses share it; only the
// item form can carry `pub`.
struct ItemUse {
  PathIdx path = PathIdx::invalid();
  bool has_alias;
  Ident alias;
};

enum class StmtKind : u8 {
  Decl,
  Reassign,
  Expr,
  // A block-scoped `use path [as alias]`: the names it imports bind
  // from this statement to the end of the enclosing block.
  Use,
};

struct Stmt {
  StmtKind kind;
  diag::Span span;
};

struct StmtDecl {
  PatternIdx pattern = PatternIdx::invalid();
  TypeIdx type = TypeIdx::invalid();
  ExprIdx init = ExprIdx::invalid();
  // `const x := expr`: the initializer is a compile-time value and the
  // binding is immutable.
  bool is_const = false;
  // The `for` desugar sets this on the cursor declaration it builds:
  // the declaration is not in the source, so a diagnostic about its
  // initializer names the loop instead.
  bool for_cursor = false;
};

struct StmtReassign {
  ExprIdx place = ExprIdx::invalid();
  bool compound;
  BinaryOp op;
  ExprIdx value = ExprIdx::invalid();
};

struct StmtExpr {
  ExprIdx value = ExprIdx::invalid();
};

struct StmtNode {
  StmtKind kind;
  diag::Span span;

  // Leaves members uninitialized; parsers set the active member
  // before pushing the node. A block-scoped use carries the same
  // payload an item-level one does, minus the visibility no block
  // binding can have.
  using StmtPayload = base::Union<StmtDecl, StmtReassign, StmtExpr, ItemUse>;
  StmtPayload payload;
};

struct DeclStmt : Stmt {
  const Pattern* pattern;
  // Null without a type ascription.
  const Type* type;
  const Expr* init;
};

struct ReassignStmt : Stmt {
  const Expr* place;
  // Plain "=" when false; otherwise the combined operator.
  bool compound;
  BinaryOp op;
  const Expr* value;
};

struct ExprStmt : Stmt {
  const Expr* value;
};

// Items

enum class ItemKind : u8 {
  Fn,
  Intrinsic,
  Extern,
  Struct,
  Enum,
  Impl,
  Spec,
  Static,
  Const,
  Use,
};

struct Item {
  ItemKind kind;
  diag::Span span;
  bool is_pub;
};

// One generic parameter: a type parameter, or a value parameter when
// the declaration annotates it (`N: usize`).
struct GenericParam {
  Ident name;
  // The annotation after `:`: a value parameter's type (`N: usize`) or
  // a bounded parameter's first bound (`T: Display`). Invalid when the
  // parameter writes none. A primitive scalar annotation is what makes
  // the parameter a value.
  TypeIdx type = TypeIdx::invalid();
  // The bounds after the first, from `T: A + B`; empty when the
  // annotation is the whole of it.
  std::span<const TypeIdx> bounds;
  // The type after `=`: what a use that spells no argument for this
  // trailing parameter instantiates instead. Invalid when the
  // parameter writes none.
  TypeIdx default_type = TypeIdx::invalid();
};

struct ItemFnParam {
  PatternIdx pattern = PatternIdx::invalid();
  TypeIdx type = TypeIdx::invalid();
  bool is_comp = false;
  // A parameter written `args: ..` or `args: T..` collects the call's
  // remaining arguments. `type` names the element type of a typed
  // variadic and is invalid for an untyped one. A variadic is always the
  // last parameter; only compiler-expanded and comp functions declare one.
  bool is_variadic = false;
};

// The optimization hint written as `#[inline(...)]`.
enum class InlineKind : u8 {
  None,
  Always,
  Hint,
  Never,
};

// The `#[mangle(...)]` setting: whether the linker-visible name is the
// encoded signature (the default) or the written name itself.
enum class MangleKind : u8 {
  Default,
  Never,
};

struct ItemFn {
  Ident name;
  // Generic parameters; empty for a non-generic function.
  std::span<const GenericParam> generic;
  std::span<const ItemFnParam> params;
  TypeIdx return_type = TypeIdx::invalid();
  BlockIdx body = BlockIdx::invalid();
  // An `unsafe fn`: calling it is an operation that needs the opt-in.
  bool is_unsafe = false;
  // A `comp fn`: the call is evaluated during compilation only
  bool is_comp = false;
  // A `#[test] fn`: a run gathers it as a test. Existence on a build is
  // decided by `#[when(testing)]`, not by this marker.
  bool is_test = false;
  // The `#[inline(...)]` hint, if any.
  InlineKind inline_kind = InlineKind::None;
  // An `extern "C" fn`: the definition carries the platform C ABI and,
  // when it is not generic, exports the written name.
  bool is_extern_c = false;
  // The `#[mangle(...)]` setting, if any.
  MangleKind mangle = MangleKind::Default;
};

// A compiler-provided function: signature without a body. Calls
// check like ordinary calls; lowering maps known names to runtime
// hooks or IR operations.
struct ItemIntrinsic {
  Ident name;
  // Generic parameters; empty for a non-generic intrinsic. A generic
  // intrinsic must admit exactly one binding per call, so its
  // parameters are recoverable from the argument types alone.
  std::span<const GenericParam> generic;
  std::span<const ItemFnParam> params;
  TypeIdx return_type = TypeIdx::invalid();
  // The precondition the compiler cannot check: the checker verifies
  // this against the intrinsic set the way it verifies the shape.
  bool is_unsafe = false;
};

// Values from `#[layout(...)]`, in bytes. Zero means the compiler
// chooses; `tag_size` is meaningful only on an enum.
struct LayoutSpec {
  u8 min_align = 0;
  u8 max_align = 0;
  u8 tag_size = 0;
};

// One `#[allow("rule", reason = "...")]` entry carried to a
// declaration: the rule it silences, the author's reason, and where
// the rule id was spelled, which is where an unknown rule or an
// unused entry is reported.
struct LintAllow {
  std::string_view rule;
  std::string_view reason;
  diag::Span span;
};

struct ItemStructField {
  Ident name;
  TypeIdx type = TypeIdx::invalid();
  // `pub` on the field; a field without it is private to the module
  // that declares the struct.
  bool is_pub = false;
  LayoutSpec layout;
  // The `#[allow(...)]` entries written on the field.
  std::span<const LintAllow> lint_allows;
};

// One declaration in an `extern "C"` block: signature without a body,
// and the name is the symbol the linker resolves.
struct ItemExternFn {
  Ident name;
  // Generic parameters; the checker refuses them (an extern function
  // is not generic), so this is carried only for the diagnostic.
  std::span<const GenericParam> generic;
  std::span<const ItemFnParam> params;
  TypeIdx return_type = TypeIdx::invalid();
};

// An `extern "C" { ... }` block. `convention` is the string the
// declaration spelled, without the quotes; only "C" parses.
struct ItemExtern {
  std::string_view convention;
  std::span<const ItemExternFn> fns;
};

struct ItemStruct {
  Ident name;
  std::span<const GenericParam> params;
  std::span<const ItemStructField> fields;
  LayoutSpec layout;
};

struct ItemEnumVariant {
  Ident name;
  std::span<const TypeIdx> fields;
};

struct ItemEnum {
  Ident name;
  std::span<const GenericParam> params;
  std::span<const ItemEnumVariant> variants;
  LayoutSpec layout;
};

struct ItemImpl {
  std::span<const GenericParam> params;
  TypeIdx type = TypeIdx::invalid();
  // The implemented spec, as a type path with arguments; invalid for
  // an inherent impl. `impl Display for Point` parses the spec side
  // through the same type grammar as the target.
  TypeIdx spec = TypeIdx::invalid();
  std::span<const ItemIdx> methods;
  // Associated constants of the block, in declaration order. A gate that
  // fails on this target removes the item before it reaches this list.
  std::span<const ItemIdx> consts;
  // The `unsafe` before `impl`: required when the block implements an
  // unsafe spec, whose implementor owes the soundness contract the
  // declarations cannot check.
  bool is_unsafe = false;
};

// One method signature of a spec declaration: a name with parameter
// and return types, but no body. Implementations supply bodies per
// type and are checked against these under the target.
struct SpecMethod {
  Ident name;
  std::span<const GenericParam> generic;
  std::span<const ItemFnParam> params;
  TypeIdx return_type = TypeIdx::invalid();
  bool is_unsafe = false;
};

// A named set of method signatures: `spec Iterator<T>`. Method
// signatures are data, not items, so no pass visits them as bodies.
// An intrinsic spec is compiler-owned: no impl may name it, and its
// witnesses are synthesized from the target's structure.
struct ItemSpec {
  Ident name;
  bool is_intrinsic = false;
  // The `unsafe` before `spec`: an implementation owes the soundness
  // contract the method signatures cannot state, and must be written
  // `unsafe impl`.
  bool is_unsafe = false;
  std::span<const GenericParam> params;
  // The super-spec this one refines (`spec Eq: PartialEq`), as a path
  // type, or an invalid index when absent..
  TypeIdx super = TypeIdx::invalid();
  std::span<const SpecMethod> methods;
};

struct ItemStatic {
  Ident name;
  TypeIdx type = TypeIdx::invalid();
  ExprIdx init = ExprIdx::invalid();
  // The `#[mangle(...)]` setting, if any.
  MangleKind mangle = MangleKind::Default;
};

struct ItemConst {
  Ident name;
  TypeIdx type = TypeIdx::invalid();
  ExprIdx init = ExprIdx::invalid();
};

struct ItemNode {
  ItemKind kind;
  diag::Span span;
  bool is_pub;
  // The `#[when(...)]` gate on the item, if any, failed on this target:
  // the item is kept nowhere, so the pipeline drops it before resolution
  // sees it. The parser sets the flag; the driver reads it.
  bool when_false = false;
  // The item was spelled from a dependency's summary rather than from
  // source. A builtin's inherent impl is legal in the project that owns
  // it, which a summary-derived block already is.
  bool from_summary = false;
  // The `#[repr(C)]` marker on a struct: the struct's shape is the
  // platform's C layout, fixed by that declaration whatever the
  // default was to spell and whatever it may become. Only meaningful
  // on a struct item.
  bool repr_c = false;
  // The doc comments written above the item, in source order, as spans
  // into the same bytes the item's span names. Empty when it carries
  // none; the parser is what collects them, and the site generator is
  // the reader they wait for.
  std::span<const diag::Span> docs;
  // The `#[allow(...)]` entries written on the item, inherited ones
  // included. The linter reads them; no other pass cares.
  std::span<const LintAllow> lint_allows;

  // Leaves members uninitialized; parsers set the active member
  // before pushing the node.
  using ItemPayload = base::Union<ItemFn,
                                  ItemIntrinsic,
                                  ItemExtern,
                                  ItemStruct,
                                  ItemEnum,
                                  ItemImpl,
                                  ItemSpec,
                                  ItemStatic,
                                  ItemConst,
                                  ItemUse>;
  ItemPayload payload;

  std::string_view name() const {
    using I = ItemKind;
    switch (kind) {
      case I::Struct: return payload.get<ItemStruct>().name.name;
      case I::Enum: return payload.get<ItemEnum>().name.name;
      case I::Spec: return payload.get<ItemSpec>().name.name;
      case I::Fn: return payload.get<ItemFn>().name.name;
      case I::Intrinsic: return payload.get<ItemIntrinsic>().name.name;
      case I::Static: return payload.get<ItemStatic>().name.name;
      case I::Const: return payload.get<ItemConst>().name.name;
      case I::Use:
      case I::Impl:
      default: return "unknown";
    }
  }
};

struct FnParam {
  const Pattern* pattern;
  const Type* type;
};

struct FnItem : Item {
  Ident name;
  std::span<const FnParam> params;
  // Null without a return type (means "()").
  const Type* return_type;
  const Block* body;
};

struct StructField {
  Ident name;
  const Type* type;
};

struct StructItem : Item {
  Ident name;
  std::span<const StructField> fields;
};

struct EnumVariant {
  Ident name;
  // Empty for unit variants.
  std::span<Type* const> fields;
};

struct EnumItem : Item {
  Ident name;
  std::span<const EnumVariant> variants;
};

struct ImplItem : Item {
  const Type* type;
  std::span<FnItem* const> methods;
};

struct StaticItem : Item {
  Ident name;
  const Type* type;
  const Expr* init;
};

struct ConstItem : Item {
  Ident name;
  const Type* type;
  const Expr* init;
};

struct UseItem : Item {
  const Path* path;
  bool has_alias;
  Ident alias;
};

// Arena of AST nodes: one table per node type, addressed by the
// index types above. Edges between nodes are indices, so passes
// never downcast. Span arrays and identifier spellings live in
// `spans`, reserved upfront; node tables own the nodes themselves.
//
// Every table and the span area refuse an append they cannot hold, so a
// package larger than the reservation is a diagnostic rather than a
// crash: `exhausted` says the tree being built is incomplete, and the
// parser stops.
struct AstArena {
  // What `spans` is reserved. On identifier-dense code it costs about
  // four bytes per source byte, so the previous mebibyte stopped an input
  // of about a quarter of a megabyte. It reserves address space and commits
  // pages as it hands them out, so a figure no single run reaches costs
  // address space rather than memory.
#if BUILD_FLAG(IS_ARCH_64_BITS)
  static constexpr usize DEFAULT_SPAN_CAPACITY = 64ull << 20;
#else
  static constexpr usize DEFAULT_SPAN_CAPACITY = 8ull << 20;
#endif

  // What the node tables are reserved between them. Measured on generated
  // modules, the whole costs about thirteen bytes per source byte - over
  // three times what `spans` costs for the same input - so a node
  // reservation of the same size would bound the input three times sooner
  // than the span reservation does. Each table takes the part of this that
  // its own share below names.
#if BUILD_FLAG(IS_ARCH_64_BITS)
  static constexpr usize DEFAULT_NODE_CAPACITY = 512ull << 20;
#else
  static constexpr usize DEFAULT_NODE_CAPACITY = 64ull << 20;
#endif

  // A table's share of the reservation, in parts per thousand. The
  // product runs in 64 bits: `capacity * parts` wraps a 32-bit `usize`
  // for the larger shares, and a wrapped share reserves a table far
  // smaller than the measured figure wants.
  [[nodiscard]] static constexpr usize node_share(usize capacity, u32 parts) {
    return static_cast<usize>((static_cast<u64>(capacity) * parts) / 1000u);
  }

  // The tables point at `exhausted_any_`, so an arena that moved would leave
  // them raising a flag nobody reads.
  AstArena(const AstArena&) = delete;
  AstArena& operator=(const AstArena&) = delete;
  AstArena(AstArena&&) = delete;
  AstArena& operator=(AstArena&&) = delete;

  // The capacity is a parameter so a caller - a case that has to spend it
  // - can say how much it wants rather than working around the default.
  explicit AstArena(usize span_capacity = DEFAULT_SPAN_CAPACITY) {
    spans.reserve(span_capacity);
    spans.share_exhaustion_with(&exhausted_any_);
    literals.share_exhaustion_with(&exhausted_any_);
    paths.share_exhaustion_with(&exhausted_any_);
    conds.share_exhaustion_with(&exhausted_any_);
    blocks.share_exhaustion_with(&exhausted_any_);
    types.share_exhaustion_with(&exhausted_any_);
    patterns.share_exhaustion_with(&exhausted_any_);
    exprs.share_exhaustion_with(&exhausted_any_);
    stmts.share_exhaustion_with(&exhausted_any_);
    items.share_exhaustion_with(&exhausted_any_);
  }

  // One table that is out of room or nearly so, with what it spent and what
  // it reserved. The diagnostic prints these rather than the one capacity
  // figure it would otherwise name: the shared flag does not say which table
  // raised it, and the answer is what the reader needs in order to do
  // anything about the refusal.
  struct TablePressure {
    const char* name;
    usize used_bytes;
    usize capacity_bytes;
    bool exhausted;
  };

  // Every table that is exhausted or nearly so, in member order. Empty when
  // nothing is under pressure, which is also what a refusal for a table that
  // fits reports when the caller raced the check - the caller asked not to
  // read the file, not because one table had already refused an append.
  [[nodiscard]] std::vector<TablePressure> pressured_tables() const {
    std::vector<TablePressure> out;
    const auto add = [&out](const char* name, bool exhausted, bool nearly,
                            usize used, usize capacity) {
      if (exhausted || nearly) {
        out.push_back({name, used, capacity, exhausted});
      }
    };
    add("spans", spans.exhausted(),
        reservation_nearly_full(spans.capacity(), spans.size()), spans.size(),
        spans.capacity());
    add("literals", literals.exhausted(), literals.nearly_full(),
        literals.used_bytes(), literals.capacity_bytes());
    add("paths", paths.exhausted(), paths.nearly_full(), paths.used_bytes(),
        paths.capacity_bytes());
    add("conds", conds.exhausted(), conds.nearly_full(), conds.used_bytes(),
        conds.capacity_bytes());
    add("blocks", blocks.exhausted(), blocks.nearly_full(), blocks.used_bytes(),
        blocks.capacity_bytes());
    add("types", types.exhausted(), types.nearly_full(), types.used_bytes(),
        types.capacity_bytes());
    add("patterns", patterns.exhausted(), patterns.nearly_full(),
        patterns.used_bytes(), patterns.capacity_bytes());
    add("exprs", exprs.exhausted(), exprs.nearly_full(), exprs.used_bytes(),
        exprs.capacity_bytes());
    add("stmts", stmts.exhausted(), stmts.nearly_full(), stmts.used_bytes(),
        stmts.capacity_bytes());
    add("items", items.exhausted(), items.nearly_full(), items.used_bytes(),
        items.capacity_bytes());
    return out;
  }

  // Whether the reservation is close enough to spent that the next file
  // should not be read. Every table answers for itself, and one of them
  // running out is enough.
  [[nodiscard]] bool nearly_full() const {
    return reservation_nearly_full(spans.capacity(), spans.size()) ||
           exprs.nearly_full() || items.nearly_full() || stmts.nearly_full() ||
           types.nearly_full() || patterns.nearly_full() ||
           blocks.nearly_full() || paths.nearly_full() ||
           literals.nearly_full() || conds.nearly_full();
  }

  // True once any append found its reservation short. What is in the arena
  // is not a tree that passes after it, so a caller refuses the file rather
  // than reading further. Every table raises the one flag, because a pass
  // asks this once per node it reads and ten answers are ten loads.
  [[nodiscard]] bool exhausted() const {
    return exhausted_any_.load(std::memory_order_relaxed);
  }

  // Whether a whole-arena verification passed on what this holds. Parsing is
  // the only writer, so the answer stays true once it is set: the passes that
  // follow read the tree and never append to it. A consumer that would repeat
  // the walk reads this instead of paying for it twice.
  void mark_verified() { verified_ = true; }

  [[nodiscard]] bool verified() const { return verified_; }

  // How many parsers may append at once, set once before parsing begins.
  // One is exact; more leaves each append room for the appends that may
  // race with it, since the check and the append are not one step.
  void set_parallel_slots(u32 jobs) {
    spans.set_parallel_slots(jobs);
    literals.set_parallel_slots(jobs);
    paths.set_parallel_slots(jobs);
    conds.set_parallel_slots(jobs);
    blocks.set_parallel_slots(jobs);
    types.set_parallel_slots(jobs);
    patterns.set_parallel_slots(jobs);
    exprs.set_parallel_slots(jobs);
    stmts.set_parallel_slots(jobs);
    items.set_parallel_slots(jobs);
  }

  // Both reservations are taken here, and an append into either is atomic, so
  // several parsers can fill one arena at once - which is what reading a
  // package on several threads means. `mem::Arena` would answer the second
  // half of that with corruption rather than with a wrong answer.
  SpanArena spans;

  // Each table's share of the node reservation, in parts per thousand,
  // measured on generated modules: expressions 7.4 bytes per source byte,
  // paths 1.8, items 0.9, types 0.8, patterns 0.8, statements 0.5,
  // literals 0.4, blocks 0.4, conditions 0.02. The shares are the measured
  // ones rounded to whole parts, and a source of a different shape moves
  // them around - which is what the reservation above is sized to absorb.
  NodeVec<Literal, LiteralIdx> literals{node_share(DEFAULT_NODE_CAPACITY, 31)};
  NodeVec<Path, PathIdx> paths{node_share(DEFAULT_NODE_CAPACITY, 136)};
  NodeVec<Cond, CondIdx> conds{node_share(DEFAULT_NODE_CAPACITY, 1)};
  NodeVec<Block, BlockIdx> blocks{node_share(DEFAULT_NODE_CAPACITY, 28)};
  NodeVec<TypeNode, TypeIdx> types{node_share(DEFAULT_NODE_CAPACITY, 65)};
  NodeVec<PatternNode, PatternIdx> patterns{
      node_share(DEFAULT_NODE_CAPACITY, 59)};
  NodeVec<ExprNode, ExprIdx> exprs{node_share(DEFAULT_NODE_CAPACITY, 571)};
  NodeVec<StmtNode, StmtIdx> stmts{node_share(DEFAULT_NODE_CAPACITY, 42)};
  NodeVec<ItemNode, ItemIdx> items{node_share(DEFAULT_NODE_CAPACITY, 67)};

  bool verified_ = false;
  // Raised by any table that refused an append; each keeps its own flag
  // saying the same, and `exhausted` reads this one.
  std::atomic<bool> exhausted_any_{false};
};

// The span an item's name occupies. An impl is named by its target type;
// items without a name (a use, an extern group) answer the
// whole item span.
diag::Span item_name_span(const AstArena& ast, const ItemNode& item);
diag::Span item_name_span(const AstArena& ast, ItemIdx item);

}  // namespace ast
