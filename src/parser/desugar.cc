// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "parser/desugar.h"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "base/hash.h"
#include "base/name.h"
#include "base/nesting.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/messages.h"
#include "parser/diag_code.h"
#include "parser/parser.h"

namespace parser {

namespace {

bool is_keyword_name(std::string_view name) {
  return name == "self" || name == "package" || name == "Self";
}

// The scope width above which a name is settled on its key: below it a
// walk reads so few names that a key of the name sought costs more than
// the names it saves.
constexpr usize SCOPE_KEY_LIMIT = 32;

class Desugarer {
 public:
  struct Binding {
    Binding(std::string_view orig, std::string_view fresh)
        : orig(orig), fresh(fresh) {}

    std::string_view orig;
    std::string_view fresh;
    // Pre-seeded from a sibling or-pattern alternative: reuse without
    // declaring, and track whether the name actually reappears.
    bool preseeded = false;
    bool seen = false;
  };

  // The names of a wide scope, settled on their keys. A use inside a long
  // body then reads the few bindings that can spell it rather than every
  // binding declared before it.
  struct ScopeIndex {
    std::unordered_map<u64, std::vector<u32>> by_key;
    // How many of the scope's bindings `by_key` covers.
    usize indexed = 0;
    // The scope this view was settled for; see `scope_serials`.
    u64 serial = 0;
  };

  // A scope and the number that tells it apart from the next scope to take
  // its depth over; see `push_scope`.
  struct Scope {
    std::vector<Binding> bindings;
    u64 serial = 0;
  };

  ast::AstArena& ast;
  diag::DiagBag& bag;
  u32 counter = 0;
  std::vector<Scope> scopes;
  u64 serial_counter = 0;
  // The keyed view of the scope at each depth, once it is wide enough to pay
  // for one. Blocks open and close around a wide body on every statement it
  // holds, so a view settled for a scope has to outlive the blocks inside it
  // and still tell itself apart from the scope that takes the depth over.
  std::vector<std::unique_ptr<ScopeIndex>> scope_keys;
  std::vector<ast::Ident> path_scratch;
  // Bounds the tree walk; see base::MAX_NESTING.
  base::NestingGuard nesting_{base::MAX_NESTING};
  bool reported_too_deep_ = false;

  Desugarer(ast::AstArena& ast, diag::DiagBag& bag) : ast(ast), bag(bag) {}

  void push_scope() {
    scopes.emplace_back();
    scopes.back().serial = ++serial_counter;
  }

  void pop_scope() { scopes.pop_back(); }

  std::vector<Binding>& current() { return scopes.back().bindings; }

  // The keyed view of scope `depth`, settling the bindings appended since
  // it was last asked for.
  const ScopeIndex& keyed(usize depth) {
    if (depth >= scope_keys.size()) {
      scope_keys.resize(depth + 1);
    }
    std::unique_ptr<ScopeIndex>& slot = scope_keys[depth];
    Scope& scope = scopes[depth];
    if (!slot) {
      slot = std::make_unique<ScopeIndex>();
    }
    if (slot->serial != scope.serial || slot->indexed > scope.bindings.size()) {
      // Another scope took this depth over, or the or-pattern walk moved a
      // scope's bindings out from under it.
      slot->by_key.clear();
      slot->indexed = 0;
      slot->serial = scope.serial;
    }
    for (usize i = slot->indexed; i < scope.bindings.size(); ++i) {
      slot->by_key[base::hash64(scope.bindings[i].orig)].push_back(
          static_cast<u32>(i));
    }
    slot->indexed = scope.bindings.size();
    return *slot;
  }

  // Where in scope `depth` the binding of `name` sits, if it sits there.
  // Only the bindings its key names are read.
  std::optional<u32> find_keyed(usize depth, std::string_view name) {
    const ScopeIndex& keys = keyed(depth);
    const auto found = keys.by_key.find(base::hash64(name));
    if (found == keys.by_key.end()) {
      return std::nullopt;
    }
    const std::vector<Binding>& scope = scopes[depth].bindings;
    for (const u32 index : found->second) {
      if (base::same_name(scope[index].orig, name)) {
        return index;
      }
    }
    return std::nullopt;
  }

  std::string_view lookup(std::string_view name) {
    if (is_keyword_name(name)) {
      return name;
    }
    for (usize depth = scopes.size(); depth-- > 0;) {
      const std::vector<Binding>& scope = scopes[depth].bindings;
      if (scope.size() > SCOPE_KEY_LIMIT) {
        if (const std::optional<u32> at = find_keyed(depth, name)) {
          return scope[*at].fresh;
        }
        continue;
      }
      for (const Binding& binding : scope) {
        if (base::same_name(binding.orig, name)) {
          return binding.fresh;
        }
      }
    }
    return name;
  }

  std::string_view fresh_name(std::string_view orig) {
    std::string spelled = std::string(orig) + "$" + std::to_string(counter);
    ++counter;
    char* const owned = static_cast<char*>(ast.spans.alloc(spelled.size(), 1));
    if (owned == nullptr) {
      // The arena is spent, so the file is refused and no name it mints
      // is read; keeping the original spelling says what the name was.
      return orig;
    }
    spelled.copy(owned, spelled.size());
    return std::string_view(owned, spelled.size());
  }

  // Declares one pattern-bound name, returning the spelling to store.
  // A name bound nowhere keeps its spelling so diagnostics stay clean;
  // only a shadowed name mints a suffixed one.
  std::string_view declare_named(const ast::Ident& ident) {
    if (is_keyword_name(ident.name)) {
      return ident.name;
    }
    std::vector<Binding>& inner = scopes.back().bindings;
    std::optional<u32> existing;
    if (inner.size() > SCOPE_KEY_LIMIT) {
      existing = find_keyed(scopes.size() - 1, ident.name);
    } else {
      for (usize i = 0; i < inner.size(); ++i) {
        if (inner[i].orig == ident.name) {
          existing = static_cast<u32>(i);
          break;
        }
      }
    }
    if (existing) {
      Binding& binding = inner[*existing];
      if (binding.preseeded) {
        binding.seen = true;
        return binding.fresh;
      }
      const u32 index = bag.emit<i18n::Key::ParserNameAlreadyBound>(
          DiagCode::AlreadyBound, ident.span, ident.name);
      (void)index;
      return ident.name;
    }
    bool shadowed = false;
    for (usize i = 0; i + 1 < scopes.size() && !shadowed; ++i) {
      const std::vector<Binding>& scope = scopes[i].bindings;
      if (scope.size() > SCOPE_KEY_LIMIT) {
        shadowed = find_keyed(i, ident.name).has_value();
        continue;
      }
      for (const Binding& binding : scope) {
        if (binding.orig == ident.name) {
          shadowed = true;
          break;
        }
      }
    }
    if (!shadowed) {
      current().emplace_back(ident.name, ident.name);
      return ident.name;
    }
    const std::string_view fresh = fresh_name(ident.name);
    current().emplace_back(ident.name, fresh);
    return fresh;
  }

  void run(std::span<const ast::ItemIdx> items) {
    push_scope();
    for (ast::ItemIdx item : items) {
      visit_item(item);
    }
    pop_scope();
  }

  void visit_item(ast::ItemIdx item) {
    // An index the parser never built names no node, and a spent arena
    // means what it built is not a tree; either way there is nothing here
    // to walk.
    if (!item.is_valid() || ast.exhausted()) {
      return;
    }
    const ast::ItemNode& node = ast.items[item];
    switch (node.kind) {
      case ast::ItemKind::Fn: {
        push_scope();
        for (const ast::ItemFnParam& param :
             node.payload.get<ast::ItemFn>().params) {
          visit_pattern(param.pattern);
        }
        visit_block(node.payload.get<ast::ItemFn>().body);
        pop_scope();
        break;
      }
      case ast::ItemKind::Intrinsic: {
        // Bodiless signatures: rename parameter patterns for
        // uniformity, though nothing references them.
        push_scope();
        for (const ast::ItemFnParam& param :
             node.payload.get<ast::ItemIntrinsic>().params) {
          visit_pattern(param.pattern);
        }
        pop_scope();
        break;
      }
      case ast::ItemKind::Extern: {
        // Bodiless signatures: rename parameter patterns for
        // uniformity, though nothing references them.
        for (const ast::ItemExternFn& fn :
             node.payload.get<ast::ItemExtern>().fns) {
          push_scope();
          for (const ast::ItemFnParam& param : fn.params) {
            visit_pattern(param.pattern);
          }
          pop_scope();
        }
        break;
      }
      case ast::ItemKind::Static: {
        push_scope();
        visit_expr(node.payload.get<ast::ItemStatic>().init);
        pop_scope();
        break;
      }
      case ast::ItemKind::Const: {
        push_scope();
        visit_expr(node.payload.get<ast::ItemConst>().init);
        pop_scope();
        break;
      }
      case ast::ItemKind::Impl: {
        const ast::ItemImpl& impl = node.payload.get<ast::ItemImpl>();
        for (ast::ItemIdx method : impl.methods) {
          visit_item(method);
        }
        for (ast::ItemIdx constant : impl.consts) {
          visit_item(constant);
        }
        break;
      }
      case ast::ItemKind::Spec: {
        // Signatures carry patterns but no bodies; renaming inside
        // them keeps the pass uniform with `Fn`.
        for (const ast::SpecMethod& method :
             node.payload.get<ast::ItemSpec>().methods) {
          push_scope();
          for (const ast::ItemFnParam& param : method.params) {
            visit_pattern(param.pattern);
          }
          pop_scope();
        }
        break;
      }
      case ast::ItemKind::Struct:
      case ast::ItemKind::Enum:
      case ast::ItemKind::Use: break;
    }
  }

  void visit_block(ast::BlockIdx block) {
    if (!block.is_valid() || ast.exhausted()) {
      return;
    }
    if (nesting_exhausted(nesting_, reported_too_deep_, ast.blocks[block].span,
                          bag)) {
      return;
    }
    const base::NestingScope scope(nesting_);
    const ast::Block& node = ast.blocks[block];
    push_scope();
    for (ast::StmtIdx stmt : node.statements) {
      visit_stmt(stmt);
    }
    if (node.value.is_valid()) {
      visit_expr(node.value);
    }
    pop_scope();
  }

  void visit_stmt(ast::StmtIdx stmt) {
    if (!stmt.is_valid() || ast.exhausted()) {
      return;
    }
    const ast::StmtNode& node = ast.stmts[stmt];
    switch (node.kind) {
      case ast::StmtKind::Decl: {
        // Initializers evaluate before the bindings they introduce, so
        // `x := x` reads the outer `x`.
        visit_expr(node.payload.get<ast::StmtDecl>().init);
        visit_pattern(node.payload.get<ast::StmtDecl>().pattern);
        break;
      }
      case ast::StmtKind::Reassign: {
        // `x op= y` reads the place once and stores the operation's
        // result, so its place is visited once.
        const ast::StmtReassign& reassign =
            node.payload.get<ast::StmtReassign>();
        visit_expr(reassign.place);
        visit_expr(reassign.value);
        break;
      }
      case ast::StmtKind::Expr: {
        visit_expr(node.payload.get<ast::StmtExpr>().value);
        break;
      }
      // A use imports names; nothing in it desugars.
      case ast::StmtKind::Use: {
        break;
      }
    }
  }

  void visit_pattern(ast::PatternIdx pattern) {
    if (!pattern.is_valid() || ast.exhausted()) {
      return;
    }
    if (nesting_exhausted(nesting_, reported_too_deep_,
                          ast.patterns[pattern].span, bag)) {
      return;
    }
    const base::NestingScope scope(nesting_);
    const ast::PatternNode& node = ast.patterns[pattern];
    switch (node.kind) {
      case ast::PatternKind::Wildcard: break;
      case ast::PatternKind::Name:
        // A qualified bare name names a variant; the parser makes every
        // single-segment binding an Ident already.
        break;
      case ast::PatternKind::Ident: {
        ast::PatternNode& target = ast.patterns[pattern];
        target.payload.ident.name.name =
            declare_named(target.payload.ident.name);
        break;
      }
      case ast::PatternKind::MutIdent: {
        ast::PatternNode& target = ast.patterns[pattern];
        target.payload.mut_ident.name.name =
            declare_named(target.payload.mut_ident.name);
        break;
      }
      case ast::PatternKind::Literal:
      case ast::PatternKind::Range: break;
      case ast::PatternKind::Tuple: {
        for (ast::PatternIdx element : node.payload.tuple.elements) {
          visit_pattern(element);
        }
        break;
      }
      case ast::PatternKind::Struct: {
        for (const ast::FieldPattern& field : node.payload.strukt.fields) {
          visit_pattern(field.pattern);
        }
        break;
      }
      case ast::PatternKind::Ref: {
        visit_pattern(node.payload.ref.inner);
        break;
      }
      case ast::PatternKind::Or: visit_or(pattern); break;
    }
  }

  void visit_or(ast::PatternIdx or_pattern) {
    if (!or_pattern.is_valid() || ast.exhausted()) {
      return;
    }
    const ast::PatternNode& node = ast.patterns[or_pattern];
    // The first alternative establishes the scope; the rest reuse its
    // mapping and must bind the identical set. Afterwards the mapping
    // merges into the current scope so siblings and bodies resolve.
    push_scope();
    visit_pattern(node.payload.or_pat.alternatives[0]);
    std::vector<Binding> first = std::move(current());
    pop_scope();
    for (usize i = 1; i < node.payload.or_pat.alternatives.size(); ++i) {
      push_scope();
      for (Binding binding : first) {
        binding.seen = false;
        binding.preseeded = true;
        current().push_back(binding);
      }
      visit_pattern(node.payload.or_pat.alternatives[i]);
      bool mismatch = current().size() != first.size();
      if (!mismatch) {
        for (const Binding& binding : current()) {
          if (binding.preseeded && !binding.seen) {
            mismatch = true;
            break;
          }
        }
      }
      if (mismatch) {
        const u32 index =
            bag.emit<i18n::Key::ParserOrPatternBindsDifferentNames>(
                DiagCode::OrPatternMismatch, node.span);
        (void)index;
      }
      pop_scope();
    }
    for (const Binding& binding : first) {
      bool clash = false;
      for (const Binding& existing : current()) {
        if (existing.orig == binding.orig && !existing.preseeded) {
          clash = true;
          break;
        }
      }
      if (clash) {
        const u32 index = bag.emit<i18n::Key::ParserNameAlreadyBound>(
            DiagCode::AlreadyBound, node.span, binding.orig);
        (void)index;
        continue;
      }
      current().push_back(binding);
    }
  }

  // Replaces every arm whose pattern nests an or-pattern with one arm
  // per disjunct: (A | B, x) => ... becomes (A, x) => ... and
  // (B, x) => .... The visit above already checked that alternatives
  // bind the same names, so the copies share their bindings.
  void distribute_match_arms(ast::ExprIdx expr) {
    ast::ExprMatch match = ast.exprs[expr].payload.get<ast::ExprMatch>();
    std::vector<ast::ExprMatchArm> arms;
    for (const ast::ExprMatchArm& arm : match.arms) {
      if (ast.patterns[arm.pattern].kind == ast::PatternKind::Or) {
        // A top-level alternative keeps its sibling expansion; only a
        // pattern nested inside a part is distributed here.
        arms.push_back(arm);
        continue;
      }
      std::vector<ast::PatternIdx> disjuncts;
      pattern_disjuncts(arm.pattern, disjuncts);
      for (ast::PatternIdx pattern : disjuncts) {
        arms.push_back(ast::ExprMatchArm{pattern, arm.body, arm.guard});
      }
    }
    match.arms = ast::copy_to_arena(ast.spans, arms);
    ast.exprs[expr].payload.set(match);
  }

  // The alternatives a pattern denotes once nested or-patterns are
  // distributed: the pattern itself when it has none, and the
  // cartesian product of its parts otherwise.
  void pattern_disjuncts(ast::PatternIdx pattern,
                         std::vector<ast::PatternIdx>& out) {
    const ast::PatternNode& node = ast.patterns[pattern];
    switch (node.kind) {
      case ast::PatternKind::Or: {
        for (ast::PatternIdx alt : node.payload.or_pat.alternatives) {
          pattern_disjuncts(alt, out);
        }
        return;
      }
      case ast::PatternKind::Ref: {
        std::vector<ast::PatternIdx> inner;
        pattern_disjuncts(node.payload.ref.inner, inner);
        if (inner.size() == 1 && inner[0] == node.payload.ref.inner) {
          out.push_back(pattern);
          return;
        }
        for (ast::PatternIdx d : inner) {
          ast::PatternNode copy = node;
          copy.payload.ref.inner = d;
          out.push_back(ast.patterns.push_back(copy));
        }
        return;
      }
      case ast::PatternKind::Tuple: {
        std::vector<std::vector<ast::PatternIdx>> choices;
        bool nested = false;
        for (ast::PatternIdx element : node.payload.tuple.elements) {
          std::vector<ast::PatternIdx> options;
          pattern_disjuncts(element, options);
          nested = nested || options.size() > 1;
          choices.push_back(std::move(options));
        }
        if (!nested) {
          out.push_back(pattern);
          return;
        }
        std::vector<ast::PatternIdx> combo(node.payload.tuple.elements.size(),
                                           ast::PatternIdx::invalid());
        combine_tuple(node, choices, 0, combo, out);
        return;
      }
      case ast::PatternKind::Struct: {
        std::vector<std::vector<ast::PatternIdx>> choices;
        bool nested = false;
        for (const ast::FieldPattern& field : node.payload.strukt.fields) {
          std::vector<ast::PatternIdx> options;
          pattern_disjuncts(field.pattern, options);
          nested = nested || options.size() > 1;
          choices.push_back(std::move(options));
        }
        if (!nested) {
          out.push_back(pattern);
          return;
        }
        std::vector<ast::FieldPattern> combo(node.payload.strukt.fields.begin(),
                                             node.payload.strukt.fields.end());
        combine_struct(node, choices, 0, combo, out);
        return;
      }
      default: out.push_back(pattern); return;
    }
  }

  void combine_tuple(const ast::PatternNode& base,
                     const std::vector<std::vector<ast::PatternIdx>>& choices,
                     usize index,
                     std::vector<ast::PatternIdx>& combo,
                     std::vector<ast::PatternIdx>& out) {
    if (index == choices.size()) {
      ast::PatternNode copy = base;
      copy.payload.tuple.elements = ast::copy_to_arena(ast.spans, combo);
      out.push_back(ast.patterns.push_back(copy));
      return;
    }
    for (ast::PatternIdx option : choices[index]) {
      combo[index] = option;
      combine_tuple(base, choices, index + 1, combo, out);
    }
  }

  void combine_struct(const ast::PatternNode& base,
                      const std::vector<std::vector<ast::PatternIdx>>& choices,
                      usize index,
                      std::vector<ast::FieldPattern>& combo,
                      std::vector<ast::PatternIdx>& out) {
    if (index == choices.size()) {
      ast::PatternNode copy = base;
      copy.payload.strukt.fields = ast::copy_to_arena(ast.spans, combo);
      out.push_back(ast.patterns.push_back(copy));
      return;
    }
    for (ast::PatternIdx option : choices[index]) {
      combo[index].pattern = option;
      combine_struct(base, choices, index + 1, combo, out);
    }
  }

  void visit_cond(ast::CondIdx cond, bool* pushed) {
    if (!cond.is_valid() || ast.exhausted()) {
      return;
    }
    const ast::Cond& node = ast.conds[cond];
    // Initializers evaluate outside the bindings they introduce.
    if (node.is_pattern) {
      visit_expr(node.init);
      push_scope();
      visit_pattern(node.pattern);
      *pushed = true;
      return;
    }
    *pushed = false;
    visit_expr(node.value);
  }

  void visit_expr(ast::ExprIdx expr) {
    if (!expr.is_valid() || ast.exhausted()) {
      return;
    }
    if (nesting_exhausted(nesting_, reported_too_deep_, ast.exprs[expr].span,
                          bag)) {
      return;
    }
    const base::NestingScope scope(nesting_);
    const ast::ExprNode& node = ast.exprs[expr];
    switch (node.kind) {
      case ast::ExprKind::Literal: break;
      case ast::ExprKind::Path: {
        const ast::PathIdx path = node.payload.get<ast::ExprPath>().idx;
        if (ast.paths[path].segments.size() == 1) {
          const ast::Ident& first = ast.paths[path].segments[0];
          const std::string_view resolved = lookup(first.name);
          if (resolved != first.name) {
            path_scratch.clear();
            for (const ast::Ident& segment : ast.paths[path].segments) {
              path_scratch.push_back(segment);
            }
            path_scratch[0].name = resolved;
            ast::Path renamed;
            renamed.segments = ast::copy_to_arena(ast.spans, path_scratch);
            renamed.span = ast.paths[path].span;
            ast.exprs[expr].payload.set(ast::ExprPath{
                .idx = ast.paths.push_back(renamed),
                .type_args =
                    ast.exprs[expr].payload.get<ast::ExprPath>().type_args,
                .type_args_segment = ast.exprs[expr]
                                         .payload.get<ast::ExprPath>()
                                         .type_args_segment,
            });
          }
        }
        break;
      }
      case ast::ExprKind::Struct: {
        for (const ast::ExprFieldInit& field :
             node.payload.get<ast::ExprStruct>().init) {
          visit_expr(field.value);
        }
        if (node.payload.get<ast::ExprStruct>().base_expr.is_valid()) {
          visit_expr(node.payload.get<ast::ExprStruct>().base_expr);
        }
        break;
      }
      case ast::ExprKind::Tuple: {
        for (ast::ExprIdx element :
             node.payload.get<ast::ExprTuple>().elements) {
          visit_expr(element);
        }
        break;
      }
      case ast::ExprKind::Array: {
        const ast::ExprArray& array = node.payload.get<ast::ExprArray>();
        for (ast::ExprIdx element : array.elements) {
          visit_expr(element);
        }
        if (array.repeat.is_valid()) {
          visit_expr(array.repeat);
        }
        break;
      }
      case ast::ExprKind::Unary: {
        visit_expr(node.payload.get<ast::ExprUnary>().inner);
        break;
      }
      case ast::ExprKind::Borrow: {
        visit_expr(node.payload.get<ast::ExprBorrow>().inner);
        break;
      }
      case ast::ExprKind::Deref: {
        visit_expr(node.payload.get<ast::ExprDeref>().inner);
        break;
      }
      case ast::ExprKind::Binary: {
        visit_expr(node.payload.get<ast::ExprBinary>().lhs);
        visit_expr(node.payload.get<ast::ExprBinary>().rhs);
        break;
      }
      case ast::ExprKind::Cast: {
        visit_expr(node.payload.get<ast::ExprCast>().inner);
        break;
      }
      case ast::ExprKind::Call: {
        visit_expr(node.payload.get<ast::ExprCall>().callee);
        for (ast::ExprIdx arg : node.payload.get<ast::ExprCall>().args) {
          visit_expr(arg);
        }
        break;
      }
      case ast::ExprKind::MethodCall: {
        visit_expr(node.payload.get<ast::ExprMethodCall>().receiver);
        for (ast::ExprIdx arg : node.payload.get<ast::ExprMethodCall>().args) {
          visit_expr(arg);
        }
        break;
      }
      case ast::ExprKind::Field: {
        visit_expr(node.payload.get<ast::ExprField>().receiver);
        break;
      }
      case ast::ExprKind::Index: {
        visit_expr(node.payload.get<ast::ExprIndex>().receiver);
        visit_expr(node.payload.get<ast::ExprIndex>().index);
        break;
      }
      case ast::ExprKind::Question: {
        visit_expr(node.payload.get<ast::ExprQuestion>().inner);
        break;
      }
      case ast::ExprKind::If: {
        bool pushed = false;
        visit_cond(node.payload.get<ast::ExprIf>().cond, &pushed);
        visit_block(node.payload.get<ast::ExprIf>().then_block);
        if (pushed) {
          pop_scope();
        }
        if (node.payload.get<ast::ExprIf>().else_block.is_valid()) {
          visit_block(node.payload.get<ast::ExprIf>().else_block);
        }
        break;
      }
      case ast::ExprKind::Match: {
        visit_expr(node.payload.get<ast::ExprMatch>().scrutinee);
        for (const ast::ExprMatchArm& arm :
             node.payload.get<ast::ExprMatch>().arms) {
          push_scope();
          visit_pattern(arm.pattern);
          visit_expr(arm.body);
          pop_scope();
        }
        distribute_match_arms(expr);
        break;
      }
      case ast::ExprKind::Loop: {
        visit_block(node.payload.get<ast::ExprLoop>().body);
        break;
      }
      case ast::ExprKind::While: {
        bool pushed = false;
        visit_cond(node.payload.get<ast::ExprWhile>().cond, &pushed);
        visit_block(node.payload.get<ast::ExprWhile>().body);
        if (pushed) {
          pop_scope();
        }
        break;
      }
      case ast::ExprKind::Asm: {
        const ast::ExprAsm& asm_expr = node.payload.get<ast::ExprAsm>();
        for (const ast::AsmOperand& operand : asm_expr.operands) {
          if (operand.value.is_valid()) {
            visit_expr(operand.value);
          }
        }
        break;
      }
      case ast::ExprKind::Block: {
        visit_block(node.payload.get<ast::ExprBlock>().block);
        break;
      }
      case ast::ExprKind::Return: {
        visit_expr(node.payload.get<ast::ExprReturn>().value);
        break;
      }
      case ast::ExprKind::Range: {
        visit_expr(node.payload.get<ast::ExprRange>().start);
        visit_expr(node.payload.get<ast::ExprRange>().end);
        break;
      }
      case ast::ExprKind::Closure: {
        // Captures resolve like uses do: a shadowed binding answers to
        // its fresh spelling, so the list is rewritten the same way,
        // before the closure's own scope opens. A capture names a
        // local that already exists, so nothing is declared here.
        for (ast::Capture& capture :
             node.payload.get<ast::ExprClosure>().captures) {
          capture.name.name = lookup(capture.name.name);
        }
        // Parameters bind like `fn` parameters. A wildcard binds
        // nothing, so two of them never collide.
        push_scope();
        for (ast::ClosureParam& param :
             node.payload.get<ast::ExprClosure>().params) {
          if (param.is_wildcard) {
            continue;
          }
          ast::Ident name = param.name;
          name.name = declare_named(param.name);
          param.name = name;
        }
        visit_expr(node.payload.get<ast::ExprClosure>().body);
        pop_scope();
        break;
      }
      case ast::ExprKind::Break:
      case ast::ExprKind::Continue: break;
    }
  }
};

}  // namespace

void desugar_shadowing(std::span<const ast::ItemIdx> items,
                       ast::AstArena& ast,
                       diag::DiagBag& bag) {
  Desugarer desugar{ast, bag};
  desugar.run(items);
}

}  // namespace parser
