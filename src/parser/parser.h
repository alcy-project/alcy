// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "ast/ast.h"
#include "base/nesting.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "lexer/token.h"
#include "parser/attribute.h"
#include "source/source.h"

namespace parser {

// Marks a declaration head and its nested patterns so a bare name in it
// binds before name resolution can tell it from a unit variant.
void mark_binding_context(ast::AstArena& ast, ast::PatternIdx pattern);

// A function signature without its body, shared by `fn` items and
// spec method signatures (`fn f(...) -> T;`).
struct FnSignature {
  ast::Ident name;
  std::vector<ast::GenericParam> generic;
  std::vector<ast::ItemFnParam> params;
  ast::TypeIdx return_type = ast::TypeIdx::invalid();
};

// The checks this module reports: the token stream handed to the parser
// failed structural verification, the parsed arena did, nesting exceeded
// the language's budget so the descent stopped, and a range named an end
// without saying whether the end is included.

// Verifies that every node the arena holds points at nodes the arena
// holds, and reports `InvalidAst` when one does not.
//
// This is over the whole arena rather than over one file's nodes, so it
// belongs once per run and not once per file: a file's nodes are not a
// range of the arena once files are read on several threads, and walking
// the whole arena after each file verifies every node once per file that
// came before it. The caller runs it after the last file is parsed and
// desugared, before anything walks the tree.
base::Result<void, diag::Reported> verify_trees(ast::AstArena& ast,
                                                diag::DiagBag& bag);

// Reports the exceeded nesting budget, which both the parser and the
// desugarer walk under. Out of line because the message formats a string, and
// a copy of that would grow the frame of each walker's per-node step.
void emit_nesting_too_deep(diag::DiagBag& bag, diag::Span span, u32 limit);

// Reports the exceeded budget once - `reported` is the caller's
// once-only flag - and returns true when the caller must stop
// descending. Both walkers hold a guard and a flag and ask here.
inline bool nesting_exhausted(base::NestingGuard& guard,
                              bool& reported,
                              diag::Span span,
                              diag::DiagBag& bag) {
  if (!guard.exhausted()) {
    return false;
  }
  if (!reported) {
    reported = true;
    emit_nesting_too_deep(bag, span, guard.limit());
  }
  return true;
}

// What the parser asks of a token kind besides its grammar role, one byte
// per kind. The cursor tests the byte at every step and the statement-lead
// scan at every token it walks, so a table read and a mask replace a chain
// of comparisons that grows with the answer set.
enum TokenFlag : u8 {
  // Kinds the cursor never rests on: lexer errors (already diagnosed), doc
  // comments (trivia the item above claims), and reserved words, which the
  // skip diagnoses with guidance.
  TokenInsignificant = 1 << 0,
  TokenReserved = 1 << 1,
  // What the statement-lead scan looks for.
  TokenDeclLead = 1 << 2,
  TokenReassignLead = 1 << 3,
  // The compound assignment operators, which read as a reassignment.
  TokenCompoundAssign = 1 << 4,
  // A statement ends here: no lead precedes this token.
  TokenStmtEnd = 1 << 5,
  // Bracket depth, so a nested lead is not the construct's own.
  TokenOpens = 1 << 6,
  TokenCloses = 1 << 7,
};

constexpr std::array<u8, 256> token_flags() {
  std::array<u8, 256> flags{};
  const auto mark = [&flags](u8 bits, auto... kinds) {
    ((flags[static_cast<u8>(kinds)] |= bits), ...);
  };
  mark(TokenInsignificant, lexer::TokenKind::Error,
       lexer::TokenKind::DocComment);
  mark(TokenReserved | TokenInsignificant, lexer::TokenKind::Async,
       lexer::TokenKind::Await, lexer::TokenKind::Union,
       lexer::TokenKind::Register, lexer::TokenKind::Where,
       lexer::TokenKind::Dyn);
  mark(TokenDeclLead, lexer::TokenKind::ColonEq);
  mark(TokenReassignLead, lexer::TokenKind::Eq);
  mark(TokenCompoundAssign | TokenReassignLead, lexer::TokenKind::PlusEq,
       lexer::TokenKind::MinusEq, lexer::TokenKind::StarEq,
       lexer::TokenKind::SlashEq, lexer::TokenKind::PercentEq,
       lexer::TokenKind::StarStarEq, lexer::TokenKind::AmpEq,
       lexer::TokenKind::PipeEq, lexer::TokenKind::CaretEq,
       lexer::TokenKind::LessLessEq, lexer::TokenKind::GreaterGreaterEq);
  mark(TokenStmtEnd, lexer::TokenKind::Semicolon, lexer::TokenKind::Eof);
  mark(TokenStmtEnd | TokenCloses, lexer::TokenKind::RBrace);
  mark(TokenOpens, lexer::TokenKind::LParen, lexer::TokenKind::LBrace,
       lexer::TokenKind::LBracket);
  mark(TokenCloses, lexer::TokenKind::RParen, lexer::TokenKind::RBracket);
  return flags;
}

constexpr std::array<u8, 256> TOKEN_FLAGS = token_flags();

// The statement-lead scan's per-token step, folded from the flags above: every
// kind of a class takes the same action there, so one comparison replaces the
// four tests the answer set would otherwise need. The first four classes are
// the ones that answer the scan at depth zero; a kind that both ends a
// statement and closes a bracket has a class of its own, because which of the
// two it is depends on the depth the scan has reached.
enum LeadClass : u8 {
  LeadInsignificant,
  LeadDecl,
  LeadReassign,
  LeadStmtEnd,
  LeadOpens,
  LeadCloses,
  LeadRBrace,
  LeadOther,
};

constexpr std::array<u8, 256> token_lead_classes() {
  std::array<u8, 256> classes{};
  for (usize i = 0; i < classes.size(); ++i) {
    const u8 flags = TOKEN_FLAGS[i];
    u8 step = LeadOther;
    if ((flags & TokenInsignificant) != 0) {
      step = LeadInsignificant;
    } else if ((flags & TokenDeclLead) != 0) {
      step = LeadDecl;
    } else if ((flags & TokenReassignLead) != 0) {
      step = LeadReassign;
    } else if ((flags & TokenStmtEnd) != 0) {
      step = (flags & TokenCloses) != 0 ? LeadRBrace : LeadStmtEnd;
    } else if ((flags & TokenOpens) != 0) {
      step = LeadOpens;
    } else if ((flags & TokenCloses) != 0) {
      step = LeadCloses;
    }
    classes[i] = step;
  }
  return classes;
}

constexpr std::array<u8, 256> TOKEN_LEAD = token_lead_classes();

constexpr bool is_reserved(lexer::TokenKind kind) {
  return (TOKEN_FLAGS[static_cast<u8>(kind)] & TokenReserved) != 0;
}

constexpr bool is_insignificant(lexer::TokenKind kind) {
  return (TOKEN_FLAGS[static_cast<u8>(kind)] & TokenInsignificant) != 0;
}

// Hand-written recursive-descent parser over a token stream. Parsing is
// error-tolerant: failures report a diagnostic and synchronize at item,
// statement, or arm boundaries, so one bad construct never hides the
// rest of the file. The token cursor transparently skips lexer error
// tokens (already diagnosed), doc comments, and reserved words (diagnosed
// here with guidance); the grammar never observes them.
class Parser {
 public:
  Parser(std::span<const lexer::Token> tokens,
         std::string_view bytes,
         source::FileId file,
         ast::AstArena& arena,
         diag::DiagBag& bag,
         BuildFacts facts = BuildFacts{});

  // Parses a whole file into items. The token stream is verified on
  // entry, so a caller receives items the token stream accounted for;
  // a grammar error accumulates in the bag with the valid items
  // returned: erroneous constructs are simply absent.
  //
  // The arena is not verified here. `verify_trees` does that, once per run.
  base::Result<std::span<const ast::ItemIdx>, diag::Reported> parse();

 private:
  // Token cursor. Never rests on skipped kinds.
  //
  // The grammar tests the cursor at nearly every step - a lookahead in the
  // statement, expression, and type parsers is one - so the tests are
  // defined here and inline into their call sites. Only the walk over the
  // kinds a cursor never rests on, and the diagnostics it emits, stay out
  // of line.
  bool at_end() const {
    return pos_ >= tokens_.size() ||
           tokens_[pos_].kind == lexer::TokenKind::Eof;
  }
  lexer::TokenKind peek_kind() const { return peek().kind; }
  // The nth significant token after the cursor (0 is the cursor
  // itself), skipping what `skip_insignificant` skips.
  lexer::TokenKind peek_kind(usize ahead) const;
  // Whether the token at `pos` and the one after it are adjacent in the
  // source text. The adjacency is between the two operator tokens, so
  // `i--` and `i -- i` write the pair tight and read as an increment,
  // while `i - -i` spaces the two operators apart and stays the
  // subtraction it always was.
  bool doubled_text(usize pos) const;
  lexer::Token peek() const { return tokens_[pos_]; }
  lexer::Token previous() const { return tokens_[pos_ - 1]; }
  // Whether the token `ahead` past the cursor spells the contextual
  // word. Contextual words - the primitive type spellings, and the item
  // markers `comp`, `spec`, `intrinsic`, and `asm` - lex as identifiers;
  // their meaning comes from the position that reads them, so every
  // reader names the position and the spelling together (see
  // lexer/primitives.h).
  bool at_word(std::string_view word, usize ahead = 0) const;
  // Consumes the cursor's identifier when it spells the contextual
  // word, the way `match` consumes a keyword.
  bool match_word(std::string_view word);
  void advance() {
    previous_span_ = tokens_[pos_].span;
    ++pos_;
    if (pos_ < tokens_.size() && is_insignificant(tokens_[pos_].kind)) {
      skip_insignificant();
    }
  }
  void skip_insignificant();
  // An attribute list at the top of an item: `#[name(...)]` repeats on
  // its own lines. Each one is evaluated on this target as it is
  // parsed; `true` comes back when any `when` gate evaluated to false.
  // What one `#[...]` contributed on top of the item: the `when` gate's
  // verdict, and the `repr(C)` and `#[test]` markers.
  struct Attributes {
    bool when_false = false;
    bool repr_c = false;
    diag::Span repr_span;
    // `#[test]` marks a function the run gathers; existence on a build
    // is a separate question answered by a `#[when(EXPR)]` gate.
    bool is_test = false;
    diag::Span test_span;
    // `#[layout(...)]` settings carried to the declaration.
    ast::LayoutSpec layout;
    // The `#[inline(...)]` hint carried to a function declaration.
    ast::InlineKind inline_kind = ast::InlineKind::None;
    // The `#[mangle(...)]` setting carried to a function or a static.
    ast::MangleKind mangle_kind = ast::MangleKind::Default;
    // The `#[allow(...)]` entries carried to the declaration.
    std::vector<ast::LintAllow> lint_allows;

    // Folds another attribute's contributions into these. Used both by
    // a run of attributes on one item and by a group passing its gates
    // to its children, so the set of fields lives in one place.
    void merge_from(const Attributes& other) {
      when_false = when_false || other.when_false;
      if (other.is_test) {
        is_test = true;
        test_span = other.test_span;
      }
      if (other.repr_c) {
        repr_c = true;
        repr_span = other.repr_span;
      }
      if (other.layout.min_align != 0) {
        layout.min_align = other.layout.min_align;
      }
      if (other.layout.max_align != 0) {
        layout.max_align = other.layout.max_align;
      }
      if (other.layout.tag_size != 0) {
        layout.tag_size = other.layout.tag_size;
      }
      if (other.inline_kind != ast::InlineKind::None) {
        inline_kind = other.inline_kind;
      }
      if (other.mangle_kind != ast::MangleKind::Default) {
        mangle_kind = other.mangle_kind;
      }
      lint_allows.insert(lint_allows.end(), other.lint_allows.begin(),
                         other.lint_allows.end());
    }
  };

  Attributes parse_attribute_list();
  // One `#[name(...)]` starting at `#`. Returns what it contributed.
  Attributes parse_attribute();
  // `#[repr(C)]`, starting at the first argument.
  Attributes parse_repr_attribute(diag::Span name_span);
  Attributes parse_layout_attribute(diag::Span name_span);
  Attributes parse_inline_attribute(diag::Span name_span);
  Attributes parse_mangle_attribute(diag::Span name_span);
  Attributes parse_allow_attribute(diag::Span name_span);
  void validate_layout(const ast::LayoutSpec& layout, diag::Span span);
  // Skips to the end of an attribute on a malformed spelling, tracking
  // nesting so an inner `]` never ends the skip.
  void synchronize_attribute();
  bool check(lexer::TokenKind kind) const {
    return !at_end() && tokens_[pos_].kind == kind;
  }
  [[gnu::always_inline]] bool match(lexer::TokenKind kind) {
    if (!check(kind)) {
      return false;
    }
    advance();
    return true;
  }
  [[gnu::always_inline]] bool expect(lexer::TokenKind kind,
                                     std::string_view what) {
    if (match(kind)) {
      return true;
    }
    report_unexpected(what);
    return false;
  }
  // Whether what follows is separated from what was just read: a
  // semicolon the source or the lexer spelled, the closing brace or
  // end of file that ends the enclosing run, or the newline in front
  // of the next token. The lexer inserts a semicolon at most
  // newlines; this covers the endings it cannot prove (`>`, `!`), so
  // a statement or a bodyless item ends at either separator and a
  // semicolon carries no meaning beyond separating on one line.
  [[gnu::always_inline]] bool match_separator() {
    return match(lexer::TokenKind::Semicolon) || at_end() ||
           check(lexer::TokenKind::RBrace) || next_token_on_new_line();
  }
  [[gnu::always_inline]] bool expect_separator() {
    if (match_separator()) {
      return true;
    }
    report_unexpected("`;`");
    return false;
  }
  // Reports that the cursor is not on `what`, out of line for the sake of the
  // checks above, which inline at every step of the grammar.
  void report_unexpected(std::string_view what);
  [[gnu::always_inline]] diag::Span span_from(usize mark) const {
    const u32 start = tokens_[mark].span.offset;
    const u32 end = previous_span_.offset + previous_span_.length;
    if (end < start) {
      return diag::Span{file_, start, 0};
    }
    return diag::Span{file_, start, end - start};
  }

  // Error recovery: skips to a boundary token, tracking nesting so
  // inner closers never terminate the skip. Always consumes at least
  // one token, so recovery loops terminate -- except a `}` a caller
  // with `keep_closer` owns: that loop ends on the closer itself, and
  // stealing it would leave the enclosing block unclosed, dropping
  // every construct before the failed one.
  void synchronize(bool keep_closer = false);

  // Declaration vs reassignment vs expression disambiguation: scans for
  // ":="/"=" at bracket depth zero. Stops at block opens and
  // terminators without consuming.
  enum class StmtLead : u8 { None, Decl, Reassign };
  StmtLead scan_lead() const;

  // Closure disambiguation: scans for a capture list and parameter
  // list closed by `->` without consuming. A `:` at bracket depth
  // zero inside the parens, or an `->` right after the matching
  // `)`, means a closure; both are errors anywhere else, so no
  // valid program reads differently.
  bool scan_closure() const;

  // Items. Attributes already read at module level are passed in so a
  // conditional group can hand its gate to each item it contains.
  ast::ItemIdx parse_item(Attributes attributes);
  // One item with the doc comments written above it attached.
  ast::ItemIdx parse_documented_item(Attributes attributes);
  // Parses items until `terminator`, appending the ones whose gates pass.
  // The module loop and the conditional group share this shape; the group
  // passes its own terminator and inherited attributes here.
  void parse_items_until(std::optional<lexer::TokenKind> terminator,
                         const Attributes& inherited,
                         std::vector<ast::ItemIdx>& out);
  // A `#[when(...)] { ... }` group: parse its items into `out` with the
  // group's gate inherited. The group is only source-level grouping, so
  // it leaves no node of its own in the tree.
  void parse_conditional_group(const Attributes& inherited,
                               std::vector<ast::ItemIdx>& out);
  // Validates a `#[test]` marker on a parsed item and sets the marker on
  // the function. Returns false, having reported, when the shape cannot
  // be a test.
  bool apply_test_marker(ast::ItemIdx item, diag::Span span);
  // An item spelled like a neighboring language's keyword (`func`,
  // `trait`, `import`) is parsed as the item it meant; `mod` has no Alcy
  // form and is reported and skipped.
  std::optional<ast::ItemIdx> parse_spelled_item(bool is_pub,
                                                 bool is_unsafe,
                                                 bool is_comp);
  ast::ItemIdx parse_fn(bool is_pub,
                        bool is_unsafe,
                        bool is_comp,
                        bool keyword_consumed = false,
                        bool is_extern_c = false);
  ast::ItemIdx parse_intrinsic_fn(bool is_pub, bool is_unsafe);
  ast::ItemIdx parse_extern(bool is_pub,
                            bool is_unsafe = false,
                            bool is_comp = false);
  bool parse_fn_params(std::vector<ast::ItemFnParam>& params);
  // `&self` / `&mut self`: a receiver spelled as a reference. Alcy
  // writes `self: &Self` (`mut self: &mut Self` when exclusive); the
  // shape is recognized only to point at the spelling diagnostic.
  bool ref_self_parameter_shape() const;
  ast::TypeIdx ref_self_type(bool is_mut, diag::Span span);
  ast::ItemIdx parse_struct(bool is_pub, const Attributes& attrs);
  ast::ItemIdx parse_enum(bool is_pub, const Attributes& attrs);
  ast::ItemIdx parse_impl(bool is_pub, bool is_unsafe);
  ast::ItemIdx parse_spec(bool is_pub,
                          bool keyword_consumed = false,
                          bool is_intrinsic = false,
                          bool is_unsafe = false);
  bool parse_fn_signature(FnSignature& signature,
                          bool keyword_consumed = false);
  bool parse_spec_method(ast::SpecMethod& method);
  // Parses an optional `<T, N: usize, ...>` parameter list; empty when
  // absent. A parameter with an annotation is a value parameter.
  bool parse_generic_params(std::vector<ast::GenericParam>& params);
  // A `=` where a static or const item was meant: the shape is
  // recognized and the report names the declaration spelling.
  bool expect_static_const_equals();
  ast::ItemIdx parse_static(bool is_pub);
  ast::ItemIdx parse_const(bool is_pub);
  ast::ItemIdx parse_use(bool is_pub, bool keyword_consumed = false);

  // Types. parse_closed_type additionally rejects a dangling banked
  // ">" left over from splitting ">>" in nested argument lists.
  ast::TypeIdx parse_type();
  ast::TypeIdx parse_closed_type();
  // One argument of a `<...>` type-argument list: an integer literal
  // (optionally signed) becomes a value argument; everything else is a
  // type. Only argument lists read values, so parse_type stays closed.
  ast::TypeIdx parse_type_arg();
  // The shared tail of the owning function type spellings: the cursor
  // is on `fn`, and the product is `extern "C" fn(A) -> R` or
  // `fn(A) -> R` by `convention`.
  ast::TypeIdx parse_func_type_body(usize mark, ast::FnConvention convention);

  // Patterns and expressions (null on error, no recovery inside).
  ast::PatternIdx parse_pattern();
  ast::PatternIdx parse_or_pattern();
  ast::PatternIdx parse_primary_pattern();
  ast::ExprIdx parse_expr();
  ast::ExprIdx parse_range();
  ast::ExprIdx parse_binary(u8 min_prec, bool& compared);
  ast::ExprIdx parse_cast();
  ast::ExprIdx parse_unary();
  ast::ExprIdx parse_postfix();
  ast::ExprIdx parse_primary();
  ast::ExprIdx parse_paren_expr(usize mark);
  ast::ExprIdx parse_if(bool is_comp = false);
  ast::ExprIdx parse_match();
  ast::ExprIdx parse_loop();
  ast::ExprIdx parse_while();
  ast::ExprIdx parse_for(bool is_comp = false);
  ast::ExprIdx parse_block_expr();
  ast::ExprIdx parse_comp_block();
  ast::ExprIdx parse_unsafe_block();
  ast::ExprIdx parse_asm(usize mark);
  ast::ExprIdx parse_array_literal();
  ast::BlockIdx parse_block();
  // A block whose `{` belongs to a header: the brace must sit on that
  // header's line (grammar.md, "Block openers stay on their header
  // line"). The lexer's newline-to-`;` rule catches a header that
  // ends in an expression, but a header ending in a keyword or a
  // closing `>` needs the check spelled out.
  ast::BlockIdx parse_header_block();
  bool expect_header_lbrace();
  // Whether the next token begins on a later line than the last one
  // consumed. A newline inside a comment does not count, which is how
  // the grammar's scanner reads it.
  bool next_token_on_new_line() const;
  void check_header_brace();

  // Statements (recover at boundaries).
  ast::StmtIdx parse_stmt();
  ast::StmtIdx parse_use_stmt(usize mark);
  // A line spelled like a neighboring language's declaration or return
  // is parsed as the construct it meant, so the report is the spelling
  // and not a cascade. Nothing means the line is not that
  // shape and is parsed normally.
  std::optional<ast::StmtIdx> parse_spelled_declaration(usize mark);
  std::optional<ast::StmtIdx> parse_spelled_return(usize mark);
  // The `=` that ends a declaration spelled with `=` for `:=`, scanned
  // from the token at `first`: the flag says whether an ascription led
  // up to it. Brackets nest, and `;`, `}`, and `:=` end the scan. A
  // line that reaches no `=` has no value, and neither does one that
  // must carry an ascription but does not.
  std::optional<bool> spelled_equals(usize first,
                                     bool require_ascription) const;

  // A closure literal: an optional capture list, parameter list,
  // `->`, and body. The caller scanned the shape, so the brackets
  // are known to match.
  ast::ExprIdx parse_closure();

  // Small pieces.
  base::Result<ast::Ident, diag::Reported> parse_ident(std::string_view what);
  // Parses a decimal integer literal (digits and `_`) for array
  // lengths; the token must already be checked as Integer.
  bool parse_decimal_u64(u64* out);
  // Parses a dotted path. When `type_args` is given, a `::<...>` inside
  // the path is read as a turbofish and the path continues past it;
  // `type_args_segment` then receives the index of the segment it
  // followed.
  ast::PathIdx parse_path(std::vector<ast::TypeIdx>* type_args = nullptr,
                          u32* type_args_segment = nullptr);
  // Reads a turbofish argument list; `<` and its `::` are consumed.
  bool parse_turbofish(std::vector<ast::TypeIdx>& type_args);
  ast::CondIdx parse_cond();
  // `if PAT := EXPR` is a pattern condition; nothing means an
  // ordinary condition.
  std::optional<ast::CondIdx> parse_spelled_condition();
  bool consume_gt();

  std::span<const lexer::Token> tokens_;

  // Doc comments the cursor skipped since the last item took them. The
  // parser hands each item the list as it stood when the item began.
  std::vector<diag::Span> pending_docs_;
  std::string_view bytes_;
  source::FileId file_;
  BuildFacts facts_;
  ast::AstArena& ast_;
  diag::DiagBag& bag_;
  usize pos_ = 0;
  diag::Span previous_span_;
  // Banked ">" halves from splitting ">>" in nested type arguments.
  u32 banked_gt_ = 0;
  // Struct literals are disabled in scrutinee and condition positions
  // so their "{" reads as the body block (parenthesize to force a
  // struct there).
  bool allow_struct_lit_ = true;
  // A "{" never starts a range end in a `for` head, so `for i in 0..`
  // reads the head as the open range and the block as the body.
  // Parentheses lift the ban for a block-valued end.
  bool allow_brace_range_end_ = true;
  // Bounds the recursive descent; see base::MAX_NESTING.
  base::NestingGuard nesting_{base::MAX_NESTING};
  // Set once the budget is spent, so the many frames that then fail
  // report one diagnostic rather than one per level.
  bool reported_too_deep_ = false;
};

}  // namespace parser
