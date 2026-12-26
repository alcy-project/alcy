// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "parser/parser.h"

#include <charconv>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "ast/primitives.h"
#include "ast/verify.h"
#include "base/nesting.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "fpag/base/limits.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/messages.h"
#include "lexer/lexer.h"
#include "lexer/token.h"
#include "parser/attribute.h"
#include "parser/diag_code.h"
#include "source/source.h"
#include "text/suggest.h"

namespace parser {

namespace {

bool is_compound_assign(lexer::TokenKind kind) {
  return (TOKEN_FLAGS[static_cast<u8>(kind)] & TokenCompoundAssign) != 0;
}

ast::BinaryOp compound_op(lexer::TokenKind kind) {
  switch (kind) {
    case lexer::TokenKind::PlusEq: return ast::BinaryOp::Add;
    case lexer::TokenKind::MinusEq: return ast::BinaryOp::Sub;
    case lexer::TokenKind::StarEq: return ast::BinaryOp::Mul;
    case lexer::TokenKind::SlashEq: return ast::BinaryOp::Div;
    case lexer::TokenKind::PercentEq: return ast::BinaryOp::Mod;
    case lexer::TokenKind::StarStarEq: return ast::BinaryOp::Pow;
    case lexer::TokenKind::AmpEq: return ast::BinaryOp::BitAnd;
    case lexer::TokenKind::PipeEq: return ast::BinaryOp::BitOr;
    case lexer::TokenKind::CaretEq: return ast::BinaryOp::BitXor;
    case lexer::TokenKind::LessLessEq: return ast::BinaryOp::Shl;
    default: return ast::BinaryOp::Shr;
  }
}

bool is_path_segment(lexer::TokenKind kind) {
  switch (kind) {
    case lexer::TokenKind::Ident:
    case lexer::TokenKind::Self:
    case lexer::TokenKind::Package:
    case lexer::TokenKind::SelfType: return true;
    default: return false;
  }
}

}  // namespace

bool Parser::at_word(std::string_view word, usize ahead) const {
  usize i = pos_;
  while (i < tokens_.size()) {
    const lexer::Token token = tokens_[i];
    if (is_insignificant(token.kind)) {
      ++i;
      continue;
    }
    if (ahead != 0) {
      --ahead;
      ++i;
      continue;
    }
    if (token.kind != lexer::TokenKind::Ident) {
      return false;
    }
    return bytes_.substr(token.span.offset, token.span.length) == word;
  }
  return false;
}

bool Parser::match_word(std::string_view word) {
  if (!at_word(word)) {
    return false;
  }
  advance();
  return true;
}

namespace {

// A scalar spelling, which a path may open with: `i64::parse(text)`
// reaches a static member of the scalar.
}  // namespace
Parser::Parser(std::span<const lexer::Token> tokens,
               std::string_view bytes,
               source::FileId file,
               ast::AstArena& ast,
               diag::DiagBag& bag,
               BuildFacts facts)
    : tokens_(tokens),
      bytes_(bytes),
      file_(file),
      facts_(facts),
      ast_(ast),
      bag_(bag),
      previous_span_({file, 0, 0}) {
  skip_insignificant();
}

lexer::TokenKind Parser::peek_kind(usize ahead) const {
  usize i = pos_;
  while (i < tokens_.size()) {
    const lexer::TokenKind kind = tokens_[i].kind;
    if (!is_insignificant(kind)) {
      if (ahead == 0) {
        return kind;
      }
      --ahead;
    }
    ++i;
  }
  return lexer::TokenKind::Eof;
}

void Parser::skip_insignificant() {
  while (pos_ < tokens_.size()) {
    const lexer::TokenKind kind = tokens_[pos_].kind;
    if (kind == lexer::TokenKind::Error) {
      ++pos_;
      continue;
    }
    if (kind == lexer::TokenKind::DocComment) {
      // A doc comment is trivia, and the item it stands above claims
      // it: the parser copies the spans onto the node it opens.
      pending_docs_.push_back(tokens_[pos_].span);
      ++pos_;
      continue;
    }
    if (is_reserved(kind)) {
      const diag::Span span = tokens_[pos_].span;
      const std::string_view spelling = bytes_.substr(span.offset, span.length);
      const u32 index = bag_.emit<i18n::Key::ParserReservedName>(
          DiagCode::ReservedWord, span, spelling);
      (void)index;
      ++pos_;
      continue;
    }
    break;
  }
}

Parser::Attributes Parser::parse_attribute_list() {
  Attributes attributes;
  while (peek_kind() == lexer::TokenKind::Hash) {
    const Attributes one = parse_attribute();
    attributes.merge_from(one);
    // A newline after `#[...]` lexes as `;`; it terminates the
    // attribute's line, not the item, so the item sits on its own.
    while (match(lexer::TokenKind::Semicolon)) {}
  }
  return attributes;
}

void Parser::synchronize_attribute() {
  i32 depth = 0;
  while (!at_end()) {
    const lexer::TokenKind kind = peek_kind();
    if (kind == lexer::TokenKind::LBracket ||
        kind == lexer::TokenKind::LParen) {
      ++depth;
      advance();
      continue;
    }
    if (kind == lexer::TokenKind::RBracket) {
      if (depth == 0) {
        advance();
        return;
      }
      --depth;
      advance();
      continue;
    }
    if (kind == lexer::TokenKind::RParen) {
      if (depth > 0) {
        --depth;
      }
      advance();
      continue;
    }
    if (kind == lexer::TokenKind::Semicolon && depth == 0) {
      return;
    }
    advance();
  }
}

Parser::Attributes Parser::parse_attribute() {
  Attributes nothing;
  // The cursor rests on `#`.
  const lexer::Token hash = peek();
  advance();
  if (!match(lexer::TokenKind::LBracket)) {
    const u32 index = bag_.emit<i18n::Key::ParserWhenMalformed>(
        DiagCode::WhenMalformed, hash.span);
    (void)index;
    synchronize_attribute();
    return nothing;
  }
  const lexer::Token name = peek();
  if (name.kind != lexer::TokenKind::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserWhenMalformed>(
        DiagCode::WhenMalformed, peek().span);
    (void)index;
    synchronize_attribute();
    return nothing;
  }
  const std::string_view attr_name =
      bytes_.substr(name.span.offset, name.span.length);
  advance();
  if (attr_name == "test") {
    // A role marker, never a gate: `#[test]` stands alone and the
    // existence question belongs to `#[when(testing)]`.
    if (check(lexer::TokenKind::LParen)) {
      const u32 index = bag_.emit<i18n::Key::ParserTestMalformed>(
          DiagCode::TestMalformed, name.span);
      (void)index;
      synchronize_attribute();
      return nothing;
    }
    if (!match(lexer::TokenKind::RBracket)) {
      const u32 index = bag_.emit<i18n::Key::ParserTestMalformed>(
          DiagCode::TestMalformed, name.span);
      (void)index;
      synchronize_attribute();
      return nothing;
    }
    Attributes result;
    result.is_test = true;
    result.test_span = name.span;
    return result;
  }
  if (attr_name == "repr") {
    return parse_repr_attribute(name.span);
  }
  if (attr_name == "layout") {
    return parse_layout_attribute(name.span);
  }
  if (attr_name == "inline") {
    return parse_inline_attribute(name.span);
  }
  if (attr_name == "mangle") {
    return parse_mangle_attribute(name.span);
  }
  if (attr_name == "allow") {
    return parse_allow_attribute(name.span);
  }
  if (attr_name != "when") {
    constexpr std::string_view KNOWN_ATTRIBUTES[] = {
        "when", "repr", "layout", "inline", "test", "allow", "mangle"};
    const u32 index = diag::emit_did_you_mean<i18n::Key::ParserUnknownAttribute,
                                              i18n::Key::ParserDidYouMean>(
        bag_, DiagCode::UnknownAttribute, name.span,
        text::best_match(attr_name, KNOWN_ATTRIBUTES), name.span, attr_name);
    (void)index;
    synchronize_attribute();
    return nothing;
  }
  if (!expect(lexer::TokenKind::LParen, "`(` after `when`")) {
    synchronize_attribute();
    return nothing;
  }
  // The inside of the argument list, from the token after `(` to the
  // matching `)`. Parentheses nest, so a plain index walk with a depth
  // count finds the end.
  const usize start = pos_;
  i32 depth = 0;
  while (!at_end()) {
    const lexer::TokenKind kind = peek_kind();
    if (kind == lexer::TokenKind::LParen) {
      ++depth;
      advance();
      continue;
    }
    if (kind == lexer::TokenKind::RParen) {
      if (depth == 0) {
        break;
      }
      --depth;
      advance();
      continue;
    }
    advance();
  }
  const usize end = pos_;
  (void)hash;
  if (!expect(lexer::TokenKind::RParen, "`)` ending `when(...)`")) {
    synchronize_attribute();
    return nothing;
  }
  if (!match(lexer::TokenKind::RBracket)) {
    const lexer::Token here = peek();
    const u32 index = bag_.emit<i18n::Key::ParserWhenMalformed>(
        DiagCode::WhenMalformed, here.span);
    (void)index;
    synchronize_attribute();
    return nothing;
  }
  const std::span<const lexer::Token> inside(tokens_.data() + start,
                                             end - start);
  const parser::GateOutcome outcome =
      evaluate_when(inside, bytes_, facts_, bag_);
  Attributes result;
  result.when_false = outcome == GateOutcome::Drop;
  return result;
}

Parser::Attributes Parser::parse_repr_attribute(diag::Span name_span) {
  Attributes out;
  if (!expect(lexer::TokenKind::LParen, "`(` after `repr`")) {
    synchronize_attribute();
    return out;
  }
  const lexer::Token arg = peek();
  if (arg.kind != lexer::TokenKind::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserReprMalformed>(
        DiagCode::ReprMalformed, arg.span);
    (void)index;
    synchronize_attribute();
    return out;
  }
  const std::string_view spelling =
      bytes_.substr(arg.span.offset, arg.span.length);
  if (spelling != "C") {
    const u32 index = bag_.emit<i18n::Key::ParserReprUnknown>(
        DiagCode::ReprUnknown, arg.span, spelling);
    (void)index;
    synchronize_attribute();
    return out;
  }
  advance();  // `C`
  if (!match(lexer::TokenKind::RParen)) {
    const u32 index = bag_.emit<i18n::Key::ParserReprMalformed>(
        DiagCode::ReprMalformed, peek().span);
    (void)index;
    synchronize_attribute();
    return out;
  }
  if (!match(lexer::TokenKind::RBracket)) {
    const u32 index = bag_.emit<i18n::Key::ParserReprMalformed>(
        DiagCode::ReprMalformed, peek().span);
    (void)index;
    synchronize_attribute();
    return out;
  }
  out.repr_c = true;
  out.repr_span = name_span;
  return out;
}

void Parser::validate_layout(const ast::LayoutSpec& layout, diag::Span span) {
  if (layout.min_align != 0 && layout.max_align != 0 &&
      layout.min_align > layout.max_align) {
    const u32 index = bag_.emit<i18n::Key::ParserLayoutMinAboveMax>(
        DiagCode::UnknownAttribute, span);
    (void)index;
  }
}

Parser::Attributes Parser::parse_layout_attribute(diag::Span name_span) {
  Attributes out;
  if (!expect(lexer::TokenKind::LParen, "`(` after `layout`")) {
    synchronize_attribute();
    return out;
  }
  bool saw_min = false;
  bool saw_max = false;
  bool saw_tag = false;
  while (!check(lexer::TokenKind::RParen) && !at_end()) {
    const lexer::Token key = peek();
    if (key.kind != lexer::TokenKind::Ident) {
      const u32 index = bag_.emit<i18n::Key::ParserLayoutMalformed>(
          DiagCode::UnknownAttribute, key.span);
      (void)index;
      synchronize_attribute();
      return out;
    }
    advance();
    const std::string_view spelling =
        bytes_.substr(key.span.offset, key.span.length);
    if (!expect(lexer::TokenKind::Eq, "`=` after a layout setting")) {
      synchronize_attribute();
      return out;
    }
    const lexer::Token value = peek();
    if (value.kind != lexer::TokenKind::Integer) {
      const u32 index = bag_.emit<i18n::Key::ParserLayoutMalformed>(
          DiagCode::UnknownAttribute, value.span);
      (void)index;
      synchronize_attribute();
      return out;
    }
    advance();
    const std::string_view digits =
        bytes_.substr(value.span.offset, value.span.length);
    u64 number = 0;
    const auto parsed =
        std::from_chars(digits.data(), digits.data() + digits.size(), number);
    const bool is_tag_size = spelling == "tag_size";
    const bool power_of_two = number != 0 && (number & (number - 1)) == 0;
    const bool in_range =
        is_tag_size ? (number == 1 || number == 2 || number == 4 || number == 8)
                    : number <= 16;
    if (parsed.ec != std::errc{} ||
        parsed.ptr != digits.data() + digits.size() || !power_of_two ||
        !in_range) {
      if (!power_of_two) {
        const u32 index = bag_.emit<i18n::Key::ParserLayoutNotPowerOfTwo>(
            DiagCode::UnknownAttribute, value.span);
        (void)index;
      } else if (is_tag_size) {
        const u32 index = bag_.emit<i18n::Key::ParserLayoutTagTooLarge>(
            DiagCode::UnknownAttribute, value.span);
        (void)index;
      } else {
        const u32 index = bag_.emit<i18n::Key::ParserLayoutAlignTooLarge>(
            DiagCode::UnknownAttribute, value.span);
        (void)index;
      }
      if (!match(lexer::TokenKind::Comma)) {
        break;
      }
      continue;
    }
    u8* slot = nullptr;
    bool* seen = nullptr;
    if (spelling == "min_align") {
      slot = &out.layout.min_align;
      seen = &saw_min;
    } else if (spelling == "max_align") {
      slot = &out.layout.max_align;
      seen = &saw_max;
    } else if (spelling == "tag_size") {
      slot = &out.layout.tag_size;
      seen = &saw_tag;
    } else {
      constexpr std::string_view KNOWN_LAYOUT_KEYS[] = {
          "min_align", "max_align", "tag_size"};
      const u32 index =
          diag::emit_did_you_mean<i18n::Key::ParserLayoutUnknownKey,
                                  i18n::Key::ParserDidYouMean>(
              bag_, DiagCode::UnknownAttribute, key.span,
              text::best_match(spelling, KNOWN_LAYOUT_KEYS), key.span,
              spelling);
      (void)index;
      if (!match(lexer::TokenKind::Comma)) {
        break;
      }
      continue;
    }
    if (*seen) {
      const u32 index = bag_.emit<i18n::Key::ParserLayoutRepeatedKey>(
          DiagCode::UnknownAttribute, key.span, spelling);
      (void)index;
    } else {
      *seen = true;
      *slot = static_cast<u8>(number);
    }
    if (!match(lexer::TokenKind::Comma)) {
      break;
    }
  }
  if (!expect(lexer::TokenKind::RParen, "`)` after `layout`")) {
    synchronize_attribute();
    return out;
  }
  if (!match(lexer::TokenKind::RBracket)) {
    const u32 index = bag_.emit<i18n::Key::ParserLayoutMalformed>(
        DiagCode::UnknownAttribute, name_span);
    (void)index;
    synchronize_attribute();
    return out;
  }
  return out;
}

Parser::Attributes Parser::parse_inline_attribute(diag::Span name_span) {
  Attributes out;
  if (!expect(lexer::TokenKind::LParen, "`(` after `inline`")) {
    synchronize_attribute();
    return out;
  }
  const lexer::Token setting = peek();
  if (setting.kind != lexer::TokenKind::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserInlineMalformed>(
        DiagCode::InlineMalformed, setting.span);
    (void)index;
    synchronize_attribute();
    return out;
  }
  advance();
  const std::string_view spelling =
      bytes_.substr(setting.span.offset, setting.span.length);
  if (spelling == "always") {
    out.inline_kind = ast::InlineKind::Always;
  } else if (spelling == "hint") {
    out.inline_kind = ast::InlineKind::Hint;
  } else if (spelling == "never") {
    out.inline_kind = ast::InlineKind::Never;
  } else {
    constexpr std::string_view KNOWN_INLINE_SETTINGS[] = {"always", "hint",
                                                          "never"};
    const u32 index = diag::emit_did_you_mean<i18n::Key::ParserInlineUnknown,
                                              i18n::Key::ParserDidYouMean>(
        bag_, DiagCode::InlineUnknown, setting.span,
        text::best_match(spelling, KNOWN_INLINE_SETTINGS), setting.span,
        spelling);
    (void)index;
  }
  if (!expect(lexer::TokenKind::RParen, "`)` after `inline`")) {
    synchronize_attribute();
    return out;
  }
  if (!match(lexer::TokenKind::RBracket)) {
    const u32 index = bag_.emit<i18n::Key::ParserInlineMalformed>(
        DiagCode::InlineMalformed, name_span);
    (void)index;
    synchronize_attribute();
  }
  return out;
}

Parser::Attributes Parser::parse_mangle_attribute(diag::Span name_span) {
  Attributes out;
  if (!expect(lexer::TokenKind::LParen, "`(` after `mangle`")) {
    synchronize_attribute();
    return out;
  }
  const lexer::Token setting = peek();
  if (setting.kind != lexer::TokenKind::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserMangleMalformed>(
        DiagCode::MangleMalformed, setting.span);
    (void)index;
    synchronize_attribute();
    return out;
  }
  advance();
  const std::string_view spelling =
      bytes_.substr(setting.span.offset, setting.span.length);
  if (spelling == "never") {
    out.mangle_kind = ast::MangleKind::Never;
  } else {
    constexpr std::string_view KNOWN_MANGLE_SETTINGS[] = {"never"};
    const u32 index = diag::emit_did_you_mean<i18n::Key::ParserMangleUnknown,
                                              i18n::Key::ParserDidYouMean>(
        bag_, DiagCode::MangleUnknown, setting.span,
        text::best_match(spelling, KNOWN_MANGLE_SETTINGS), setting.span,
        spelling);
    (void)index;
  }
  if (!expect(lexer::TokenKind::RParen, "`)` after `mangle`")) {
    synchronize_attribute();
    return out;
  }
  if (!match(lexer::TokenKind::RBracket)) {
    const u32 index = bag_.emit<i18n::Key::ParserMangleMalformed>(
        DiagCode::MangleMalformed, name_span);
    (void)index;
    synchronize_attribute();
  }
  return out;
}

Parser::Attributes Parser::parse_allow_attribute(diag::Span name_span) {
  Attributes out;
  if (!expect(lexer::TokenKind::LParen, "`(` after `allow`")) {
    synchronize_attribute();
    return out;
  }
  std::vector<ast::LintAllow> entries;
  std::string_view reason;
  bool saw_reason = false;
  const auto malformed = [&](diag::Span span) {
    const u32 index = bag_.emit<i18n::Key::ParserAllowMalformed>(
        DiagCode::AllowMalformed, span);
    (void)index;
  };
  const auto string_inner = [&](const lexer::Token& token) {
    const std::string_view raw =
        bytes_.substr(token.span.offset, token.span.length);
    if (raw.size() < 2) {
      return std::string_view{};
    }
    return raw.substr(1, raw.size() - 2);
  };
  while (!check(lexer::TokenKind::RParen) && !at_end()) {
    if (check(lexer::TokenKind::String)) {
      const lexer::Token token = peek();
      advance();
      const std::string_view rule = string_inner(token);
      if (rule.empty()) {
        malformed(token.span);
      } else {
        entries.push_back(ast::LintAllow{rule, {}, token.span});
      }
    } else if (check(lexer::TokenKind::Ident)) {
      const lexer::Token key = peek();
      const std::string_view spelling =
          bytes_.substr(key.span.offset, key.span.length);
      if (spelling != "reason" || saw_reason) {
        malformed(key.span);
        synchronize_attribute();
        return out;
      }
      advance();
      if (!expect(lexer::TokenKind::Eq, "`=` after `reason`")) {
        synchronize_attribute();
        return out;
      }
      if (!check(lexer::TokenKind::String)) {
        malformed(peek().span);
        synchronize_attribute();
        return out;
      }
      reason = string_inner(peek());
      saw_reason = true;
      advance();
    } else {
      malformed(peek().span);
      synchronize_attribute();
      return out;
    }
    if (!match(lexer::TokenKind::Comma)) {
      break;
    }
  }
  if (!expect(lexer::TokenKind::RParen, "`)` after `allow`")) {
    synchronize_attribute();
    return out;
  }
  if (!match(lexer::TokenKind::RBracket)) {
    malformed(name_span);
    synchronize_attribute();
    return out;
  }
  if (entries.empty()) {
    malformed(name_span);
    return out;
  }
  const auto blank = [](std::string_view text) {
    for (const char c : text) {
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        return false;
      }
    }
    return true;
  };
  if (!saw_reason || blank(reason)) {
    const u32 index = bag_.emit<i18n::Key::ParserAllowReasonRequired>(
        DiagCode::AllowReasonRequired, name_span);
    (void)index;
    return out;
  }
  for (ast::LintAllow& entry : entries) {
    entry.reason = reason;
  }
  out.lint_allows = std::move(entries);
  return out;
}

bool Parser::doubled_text(usize pos) const {
  if (pos + 1 >= tokens_.size()) {
    return false;
  }
  const diag::Span first = tokens_[pos].span;
  const diag::Span second = tokens_[pos + 1].span;
  return first.offset + first.length == second.offset;
}

void Parser::report_unexpected(std::string_view what) {
  if (at_end()) {
    const u32 index = bag_.emit<i18n::Key::ParserExpectedFoundEndOfFile>(
        DiagCode::UnexpectedToken, span_from(pos_), what);
    (void)index;
    return;
  }
  const diag::Span span = peek().span;
  const u32 index = bag_.emit<i18n::Key::ParserExpectedFound>(
      DiagCode::UnexpectedToken, span, what,
      bytes_.substr(span.offset, span.length));
  (void)index;
}

void Parser::synchronize(bool keep_closer) {
  const usize start = pos_;
  i32 depth = 0;
  while (!at_end()) {
    const lexer::TokenKind kind = peek_kind();
    if (depth == 0 &&
        (kind == lexer::TokenKind::Semicolon ||
         kind == lexer::TokenKind::Comma || kind == lexer::TokenKind::RBrace ||
         kind == lexer::TokenKind::RBracket ||
         kind == lexer::TokenKind::RParen)) {
      break;
    }
    if (kind == lexer::TokenKind::LBrace ||
        kind == lexer::TokenKind::LBracket ||
        kind == lexer::TokenKind::LParen) {
      ++depth;
    } else if ((kind == lexer::TokenKind::RBrace ||
                kind == lexer::TokenKind::RBracket ||
                kind == lexer::TokenKind::RParen) &&
               depth > 0) {
      --depth;
    }
    advance();
  }
  // Boundary tokens are left for the enclosing construct, but recovery
  // must always make progress: stealing one token beats looping forever
  // on pathological input. A `}` the caller's own loop ends on is left
  // alone when asked: the loop consumes it, which is progress enough,
  // and stealing it would report the block unclosed and drop the
  // constructs before the failed one.
  if (pos_ == start && !at_end() &&
      !(keep_closer && peek_kind() == lexer::TokenKind::RBrace)) {
    advance();
  } else if (!at_end() && (peek_kind() == lexer::TokenKind::Semicolon ||
                           peek_kind() == lexer::TokenKind::Comma)) {
    advance();
  }
}

Parser::StmtLead Parser::scan_lead() const {
  i32 depth = 0;
  const usize count = tokens_.size();
  for (usize i = pos_; i < count;) {
    const u8 step = TOKEN_LEAD[static_cast<u8>(tokens_[i].kind)];
    ++i;
    if (step == LeadOther) {
      continue;
    }
    if (step <= LeadStmtEnd) {
      if (step == LeadInsignificant) {
        continue;
      }
      if (depth == 0) {
        return step == LeadDecl       ? StmtLead::Decl
               : step == LeadReassign ? StmtLead::Reassign
                                      : StmtLead::None;
      }
      continue;
    }
    // A `{` is not a boundary by itself: a struct pattern in a
    // declaration or a condition carries one before the `:=`, so
    // braces count as nesting here like parens and brackets.
    if (step == LeadRBrace) {
      if (depth == 0) {
        return StmtLead::None;
      }
      --depth;
      continue;
    }
    if (step == LeadOpens) {
      ++depth;
    } else if (depth > 0) {
      --depth;
    }
  }
  return StmtLead::None;
}

bool Parser::scan_closure() const {
  using K = lexer::TokenKind;
  usize i = pos_;
  if (i < tokens_.size() && tokens_[i].kind == K::LBracket) {
    // A capture list: match the brackets, then a parameter list
    // must follow.
    i32 depth = 1;
    ++i;
    while (i < tokens_.size()) {
      const lexer::TokenKind kind = tokens_[i].kind;
      if (kind == K::Error || kind == K::DocComment || is_reserved(kind)) {
        ++i;
        continue;
      }
      if (kind == K::Semicolon || kind == K::RBrace || kind == K::Eof) {
        return false;
      }
      if (kind == K::LBracket || kind == K::LBrace || kind == K::LParen) {
        ++depth;
      } else if (kind == K::RBracket || kind == K::RBrace ||
                 kind == K::RParen) {
        --depth;
        if (depth == 0) {
          ++i;
          break;
        }
      }
      ++i;
    }
  }
  // The token cursor skips lexer errors, doc comments, and reserved
  // words, so the scan has to as well: a doc comment between the
  // capture list and the parameters is not a boundary.
  while (i < tokens_.size()) {
    const lexer::TokenKind kind = tokens_[i].kind;
    if (kind == K::Error || kind == K::DocComment || is_reserved(kind)) {
      ++i;
      continue;
    }
    break;
  }
  if (i >= tokens_.size() || tokens_[i].kind != K::LParen) {
    return false;
  }
  // The parameter list: a `:` at depth zero can only ascribe a
  // closure parameter, and an `->` after the matching `)` can
  // only open a closure body.
  i32 depth = 1;
  ++i;
  while (i < tokens_.size()) {
    const lexer::TokenKind kind = tokens_[i].kind;
    if (kind == K::Error || kind == K::DocComment || is_reserved(kind)) {
      ++i;
      continue;
    }
    if (kind == K::Semicolon || kind == K::RBrace || kind == K::Eof) {
      return false;
    }
    if (depth == 0) {
      return kind == K::Arrow;
    }
    // A `:` at the group's own depth can only ascribe a closure
    // parameter: struct fields nest a level deeper, and `::` is
    // its own token.
    if (kind == K::Colon && depth == 1) {
      return true;
    }
    if (kind == K::LBracket || kind == K::LBrace || kind == K::LParen) {
      ++depth;
    } else if (kind == K::RBracket || kind == K::RBrace || kind == K::RParen) {
      --depth;
    }
    ++i;
  }
  return false;
}

base::Result<std::span<const ast::ItemIdx>, diag::Reported> Parser::parse() {
  if (base::Result<void, lexer::TokenStreamError> verified =
          lexer::verify_token_stream(tokens_, file_, bytes_);
      verified.is_err()) {
    const u32 index = bag_.emit<i18n::Key::ParserInvalidTokenStream>(
        DiagCode::InvalidTokenStream,
        lexer::describe_token_stream_error(std::move(verified).unwrap_err()));
    (void)index;
    return base::make_err(diag::Reported{});
  }
  std::vector<ast::ItemIdx> items;
  parse_items_until(std::nullopt, Attributes{}, items);
  return base::make_ok(
      std::span<const ast::ItemIdx>(ast::copy_to_arena(ast_.spans, items)));
}

base::Result<void, diag::Reported> verify_trees(ast::AstArena& ast,
                                                diag::DiagBag& bag) {
  if (base::Result<void, ast::VerificationError> verified =
          ast::verify_file(ast);
      verified.is_err()) {
    const u32 index = bag.emit<i18n::Key::ParserInvalidSyntaxTree>(
        DiagCode::InvalidAst,
        ast::describe_verification_error(std::move(verified).unwrap_err()));
    (void)index;
    return base::make_err(diag::Reported{});
  }
  ast.mark_verified();
  return base::make_ok();
}

std::optional<ast::ItemIdx> Parser::parse_spelled_item(bool is_pub,
                                                       bool is_unsafe,
                                                       bool is_comp) {
  using K = lexer::TokenKind;
  const lexer::Token start = peek();
  if (start.kind != K::Ident) {
    return std::nullopt;
  }
  const std::string_view word =
      bytes_.substr(start.span.offset, start.span.length);
  if ((word == "func" || word == "def" || word == "function") &&
      peek_kind(1) == K::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserFnItemSpelling>(
        DiagCode::Spelling, start.span);
    (void)index;
    advance();
    return parse_fn(is_pub, is_unsafe, is_comp, /*keyword_consumed=*/true);
  }
  if (word == "trait" && peek_kind(1) == K::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserSpecItemSpelling>(
        DiagCode::Spelling, start.span);
    (void)index;
    advance();
    return parse_spec(is_pub, /*keyword_consumed=*/true,
                      /*is_intrinsic=*/false, is_unsafe);
  }
  if (word == "import" && peek_kind(1) == K::Ident) {
    const u32 index = bag_.emit<i18n::Key::ParserUseItemSpelling>(
        DiagCode::Spelling, start.span);
    (void)index;
    advance();
    return parse_use(is_pub, /*keyword_consumed=*/true);
  }
  if (word == "mod") {
    const u32 index = bag_.emit<i18n::Key::ParserModuleFromManifest>(
        DiagCode::Spelling, start.span);
    (void)index;
    while (!at_end() && !check(K::Semicolon) && !check(K::RBrace)) {
      advance();
    }
    match(K::Semicolon);
    return ast::ItemIdx::invalid();
  }
  return std::nullopt;
}

void Parser::parse_items_until(std::optional<lexer::TokenKind> terminator,
                               const Attributes& inherited,
                               std::vector<ast::ItemIdx>& out) {
  using K = lexer::TokenKind;
  while (!at_end()) {
    if (terminator.has_value() && check(*terminator)) {
      break;
    }
    if (match(K::Semicolon)) {
      continue;
    }
    Attributes attributes = inherited;
    bool has_attributes = false;
    if (peek_kind() == K::Hash) {
      const Attributes own = parse_attribute_list();
      has_attributes = true;
      attributes.merge_from(own);
    }
    // A brace opens a group only behind an attribute. A bare brace is
    // not an item, and reads as a parse error the way tree-sitter does.
    if (has_attributes && peek_kind() == K::LBrace) {
      parse_conditional_group(attributes, out);
      continue;
    }
    ast::ItemIdx item = parse_documented_item(attributes);
    if (!item.is_valid()) {
      if (ast_.exhausted()) {
        break;
      }
      synchronize(terminator.has_value());
      continue;
    }
    // An item the gate dropped exists nowhere. The module loop sees
    // gates in `attributes`; a group passes its own gate through
    // `inherited`, so both paths land here.
    if (ast_.items[item].when_false) {
      continue;
    }
    out.push_back(item);
  }
}

void Parser::parse_conditional_group(const Attributes& inherited,
                                     std::vector<ast::ItemIdx>& out) {
  Attributes attributes = inherited;
  using K = lexer::TokenKind;
  if (ast_.exhausted()) {
    return;
  }
  if (nesting_exhausted(nesting_, reported_too_deep_, peek().span, bag_)) {
    return;
  }
  const base::NestingScope scope(nesting_);
  // A group has no AST node of its own. Doc comments written above it
  // belong to no item, so drop them rather than let the first child
  // claim them.
  pending_docs_.clear();
  // A group is a gate, not an item. A role or layout marker written on
  // the brace would otherwise reach every function or struct inside it.
  // Refuse it here and keep it from the children.
  if (attributes.is_test) {
    const u32 index = bag_.emit<i18n::Key::ParserTestOnlyOnFunctions>(
        DiagCode::UnexpectedToken, attributes.test_span);
    (void)index;
    attributes.is_test = false;
  }
  if (attributes.repr_c) {
    const u32 index = bag_.emit<i18n::Key::ParserReprNotOnStruct>(
        DiagCode::ReprNotOnStruct, attributes.repr_span);
    (void)index;
    attributes.repr_c = false;
  }
  if (attributes.layout.min_align != 0 || attributes.layout.max_align != 0 ||
      attributes.layout.tag_size != 0) {
    const u32 index = bag_.emit<i18n::Key::ParserLayoutNotOnItem>(
        DiagCode::UnknownAttribute, peek().span);
    (void)index;
    attributes.layout = {};
  }
  if (!expect(K::LBrace, "`{`")) {
    return;
  }
  parse_items_until(K::RBrace, attributes, out);
  if (!expect(K::RBrace, "`}`")) {
    return;
  }
}

ast::ItemIdx Parser::parse_documented_item(Attributes attributes) {
  // The doc comments above the item are the item's own; the ones the
  // parse skips inside it wait for the next item.
  skip_insignificant();
  const usize docs = pending_docs_.size();
  ast::ItemIdx item = parse_item(std::move(attributes));
  if (!item.is_valid()) {
    pending_docs_.erase(pending_docs_.begin(), pending_docs_.begin() + docs);
    return item;
  }
  const std::span<const diag::Span> spans = ast::copy_to_arena(
      ast_.spans, std::span<const diag::Span>(pending_docs_.data(), docs));
  pending_docs_.erase(pending_docs_.begin(), pending_docs_.begin() + docs);
  ast_.items[item].docs = spans;
  return item;
}

bool Parser::apply_test_marker(ast::ItemIdx item, diag::Span span) {
  ast::ItemNode& node = ast_.items[item];
  if (node.kind != ast::ItemKind::Fn) {
    const u32 index = bag_.emit<i18n::Key::ParserTestOnlyOnFunctions>(
        DiagCode::UnexpectedToken, span);
    (void)index;
    return false;
  }
  const ast::ItemFn& fn = node.payload.get<ast::ItemFn>();
  if (fn.params.size() != 0) {
    const u32 index = bag_.emit<i18n::Key::ParserTestTakesNoArguments>(
        DiagCode::UnexpectedToken, span);
    (void)index;
    return false;
  }
  if (!fn.generic.empty()) {
    const u32 index = bag_.emit<i18n::Key::ParserTestHasTypeParameters>(
        DiagCode::UnexpectedToken, span);
    (void)index;
    return false;
  }
  // The driver calls a test with a plain call at runtime, so neither
  // opt-in fits one. Refuse here rather than reporting against code the
  // run generated for the caller.
  if (fn.is_unsafe) {
    const u32 index = bag_.emit<i18n::Key::ParserTestOnUnsafe>(
        DiagCode::UnexpectedToken, span);
    (void)index;
    return false;
  }
  if (fn.is_comp) {
    const u32 index =
        bag_.emit<i18n::Key::ParserTestOnComp>(DiagCode::UnexpectedToken, span);
    (void)index;
    return false;
  }
  ast::ItemFn marked = fn;
  marked.is_test = true;
  node.payload.set(marked);
  return true;
}

ast::ItemIdx Parser::parse_item(Attributes attributes) {
  // A spent arena builds nothing further: what it refused would leave a
  // node half made and a diagnostic about the wrong thing.
  if (ast_.exhausted()) {
    return ast::ItemIdx::invalid();
  }
  const auto finish = [&](ast::ItemIdx item) {
    if (item.is_valid()) {
      ast::ItemNode& node = ast_.items[item];
      node.when_false = attributes.when_false;
      node.lint_allows = ast::copy_to_arena(ast_.spans, attributes.lint_allows);
      if (attributes.is_test && !apply_test_marker(item, node.span)) {
        return ast::ItemIdx::invalid();
      }
      if (attributes.inline_kind != ast::InlineKind::None) {
        if (node.kind == ast::ItemKind::Fn) {
          ast::ItemFn fn = node.payload.get<ast::ItemFn>();
          if (fn.is_comp) {
            const u32 index = bag_.emit<i18n::Key::ParserInlineNotOnFunction>(
                DiagCode::InlineNotOnFunction, node.span);
            (void)index;
          } else {
            fn.inline_kind = attributes.inline_kind;
            node.payload.set(fn);
          }
        } else {
          const u32 index = bag_.emit<i18n::Key::ParserInlineNotOnFunction>(
              DiagCode::InlineNotOnFunction, node.span);
          (void)index;
        }
      }
      if (attributes.mangle_kind != ast::MangleKind::Default) {
        if (node.kind == ast::ItemKind::Fn &&
            !node.payload.get<ast::ItemFn>().is_comp) {
          ast::ItemFn fn = node.payload.get<ast::ItemFn>();
          fn.mangle = attributes.mangle_kind;
          node.payload.set(fn);
        } else if (node.kind == ast::ItemKind::Static) {
          ast::ItemStatic statik = node.payload.get<ast::ItemStatic>();
          statik.mangle = attributes.mangle_kind;
          node.payload.set(statik);
        } else {
          const u32 index = bag_.emit<i18n::Key::ParserMangleNotApplicable>(
              DiagCode::MangleNotApplicable, node.span);
          (void)index;
        }
      }
      if ((attributes.layout.min_align != 0 ||
           attributes.layout.max_align != 0 ||
           attributes.layout.tag_size != 0) &&
          node.kind != ast::ItemKind::Struct &&
          node.kind != ast::ItemKind::Enum) {
        const u32 index = bag_.emit<i18n::Key::ParserLayoutNotOnItem>(
            DiagCode::UnknownAttribute, node.span);
        (void)index;
      }
      if (attributes.repr_c) {
        if (node.kind != ast::ItemKind::Struct) {
          const u32 index = bag_.emit<i18n::Key::ParserReprNotOnStruct>(
              DiagCode::ReprNotOnStruct, attributes.repr_span);
          (void)index;
        } else if (node.payload.get<ast::ItemStruct>().fields.empty()) {
          const u32 index = bag_.emit<i18n::Key::ParserReprEmpty>(
              DiagCode::ReprEmpty, attributes.repr_span);
          (void)index;
        } else {
          node.repr_c = true;
        }
      }
    }
    return item;
  };
  const bool is_pub = match(lexer::TokenKind::Pub);
  const bool is_unsafe = match(lexer::TokenKind::Unsafe);
  // `comp` in item position marks a free function ; a
  // receiver method keeps the marker for a later slice. The two
  // markers do not combine yet, in either spelling order.
  const lexer::Token comp_token = peek();
  const bool is_comp = match_word("comp");
  const auto refuse_comp_unsafe = [&] {
    const u32 index = bag_.emit<i18n::Key::ParserCompUnsafeCombination>(
        DiagCode::UnexpectedToken, comp_token.span);
    (void)index;
    return finish(ast::ItemIdx::invalid());
  };
  if (is_unsafe && is_comp) {
    return finish(refuse_comp_unsafe());
  }
  if (is_comp && peek_kind() == lexer::TokenKind::Unsafe) {
    advance();
    return finish(refuse_comp_unsafe());
  }
  // An item keyword from a neighboring language is parsed as the item
  // it meant.
  if (const std::optional<ast::ItemIdx> spelled =
          parse_spelled_item(is_pub, is_unsafe, is_comp)) {
    return finish(*spelled);
  }
  if (is_comp && peek_kind() != lexer::TokenKind::Fn) {
    const u32 index = bag_.emit<i18n::Key::ParserCompOnlyOnFunctions>(
        DiagCode::UnexpectedToken, comp_token.span);
    (void)index;
    return finish(ast::ItemIdx::invalid());
  }
  // `unsafe` marks an operation, and only functions declare one, so
  // it is refused anywhere else rather than read past.
  const auto only_functions = [&] {
    if (!is_unsafe) {
      return true;
    }
    const u32 index = bag_.emit<i18n::Key::ParserUnsafeOnlyOnFunctions>(
        DiagCode::UnexpectedToken, peek().span);
    (void)index;
    return false;
  };
  switch (peek_kind()) {
    case lexer::TokenKind::Fn:
      return finish(parse_fn(is_pub, is_unsafe, is_comp));
    case lexer::TokenKind::Ident:
      // The contextual item markers are identifiers the item position
      // reads by spelling; any other identifier starts no item.
      // `intrinsic` marks a compiler-owned declaration. It prefixes
      // either a function signature or a spec; the token after it
      // decides which.
      if (at_word("intrinsic")) {
        if (at_word("spec", 1)) {
          return finish(parse_spec(is_pub, /*keyword_consumed=*/false,
                                   /*is_intrinsic=*/true, is_unsafe));
        }
        return finish(parse_intrinsic_fn(is_pub, is_unsafe));
      }
      if (at_word("spec")) {
        return finish(parse_spec(is_pub, /*keyword_consumed=*/false,
                                 /*is_intrinsic=*/false, is_unsafe));
      }
      break;
    case lexer::TokenKind::Extern: {
      only_functions();
      return finish(parse_extern(is_pub, is_unsafe, is_comp));
    }
    case lexer::TokenKind::Struct:
      only_functions();
      return finish(parse_struct(is_pub, attributes));
    case lexer::TokenKind::Enum:
      only_functions();
      return finish(parse_enum(is_pub, attributes));
    case lexer::TokenKind::Impl: return finish(parse_impl(is_pub, is_unsafe));
    case lexer::TokenKind::Static:
      only_functions();
      return finish(parse_static(is_pub));
    case lexer::TokenKind::Const:
      only_functions();
      return finish(parse_const(is_pub));
    case lexer::TokenKind::Use:
      only_functions();
      return finish(parse_use(is_pub));
    default: break;
  }
  if (at_end()) {
    const u32 index = bag_.emit<i18n::Key::ParserExpectedItemFoundEndOfFile>(
        DiagCode::UnexpectedToken, span_from(pos_));
    (void)index;
    return finish(ast::ItemIdx::invalid());
  }
  const diag::Span span = peek().span;
  const u32 index = bag_.emit<i18n::Key::ParserExpectedItemFound>(
      DiagCode::UnexpectedToken, span, bytes_.substr(span.offset, span.length));
  (void)index;
  return ast::ItemIdx::invalid();
}

base::Result<ast::Ident, diag::Reported> Parser::parse_ident(
    std::string_view what) {
  if (peek_kind() != lexer::TokenKind::Ident) {
    expect(lexer::TokenKind::Ident, what);
    return base::make_err(diag::Reported{});
  }
  const diag::Span span = peek().span;
  ast::Ident id{bytes_.substr(span.offset, span.length), span};
  advance();
  return base::make_ok(id);
}

ast::PathIdx Parser::parse_path(std::vector<ast::TypeIdx>* type_args,
                                u32* type_args_segment) {
  const usize mark = pos_;
  // Nine paths in ten are one segment with nothing after it, and the walk
  // below spends a step of the frame, the spill test, and the loop on the
  // one. That shape is answered here, and everything else goes the long
  // way.
  if (is_path_segment(peek_kind()) &&
      (pos_ + 1 >= tokens_.size() ||
       tokens_[pos_ + 1].kind != lexer::TokenKind::ColonColon)) {
    const diag::Span span = peek().span;
    const ast::Ident only{bytes_.substr(span.offset, span.length), span};
    advance();
    ast::Path one;
    one.segments =
        ast::copy_to_arena(ast_.spans, std::span<const ast::Ident>(&only, 1));
    one.span = span_from(mark);
    return ast_.paths.push_back(one);
  }
  // A longer path. The segments live on the frame because a turbofish
  // argument list may parse another path before this one is copied, so the
  // storage cannot be the parser's; a path that outgrows the frame spills
  // once.
  constexpr usize INLINE_PATH_SEGMENTS = 4;
  ast::Ident inline_segments[INLINE_PATH_SEGMENTS];
  std::vector<ast::Ident> spilled_segments;
  usize segment_count = 0;
  const auto push_segment = [&](const ast::Ident segment) {
    if (segment_count >= INLINE_PATH_SEGMENTS && spilled_segments.empty()) {
      spilled_segments.assign(inline_segments,
                              inline_segments + INLINE_PATH_SEGMENTS);
    }
    if (spilled_segments.empty()) {
      inline_segments[segment_count] = segment;
    } else {
      spilled_segments.push_back(segment);
    }
    ++segment_count;
  };
  while (true) {
    const lexer::TokenKind kind = peek_kind();
    if (!is_path_segment(kind)) {
      if (segment_count == 0) {
        expect(lexer::TokenKind::Ident, "path");
        return ast::PathIdx::invalid();
      }
      break;
    }
    const diag::Span span = peek().span;
    push_segment(ast::Ident{bytes_.substr(span.offset, span.length), span});
    advance();
    if (peek_kind() != lexer::TokenKind::ColonColon) {
      break;
    }
    // `::<` is a turbofish type-argument list rather than another
    // segment. Only an expression path can carry one, so a type path
    // stops here and its caller reads the arguments.
    if (pos_ + 1 >= tokens_.size() ||
        tokens_[pos_ + 1].kind != lexer::TokenKind::Less) {
      advance();
      if (at_end()) {
        expect(lexer::TokenKind::Ident, "path segment");
        return ast::PathIdx::invalid();
      }
      continue;
    }
    if (type_args == nullptr || !type_args->empty()) {
      break;
    }
    advance();
    if (type_args_segment != nullptr) {
      *type_args_segment = static_cast<u32>(segment_count - 1);
    }
    if (!match(lexer::TokenKind::Less)) {
      expect(lexer::TokenKind::Less, "`<`");
      return ast::PathIdx::invalid();
    }
    if (!parse_turbofish(*type_args)) {
      return ast::PathIdx::invalid();
    }
    // `Name::<T>::member` continues with the member segment.
    if (peek_kind() != lexer::TokenKind::ColonColon) {
      break;
    }
    advance();
    if (at_end()) {
      expect(lexer::TokenKind::Ident, "path segment");
      return ast::PathIdx::invalid();
    }
  }
  const std::span<const ast::Ident> segments =
      spilled_segments.empty()
          ? std::span<const ast::Ident>(inline_segments, segment_count)
          : std::span<const ast::Ident>(spilled_segments);
  ast::Path path;
  path.segments = ast::copy_to_arena(ast_.spans, segments);
  path.span = span_from(mark);
  return ast_.paths.push_back(path);
}

bool Parser::parse_turbofish(std::vector<ast::TypeIdx>& type_args) {
  while (!check(lexer::TokenKind::Greater) &&
         !check(lexer::TokenKind::GreaterGreater) && !at_end()) {
    ast::TypeIdx arg = parse_type_arg();
    if (!arg.is_valid()) {
      return false;
    }
    type_args.push_back(arg);
    // A nested generic argument absorbs the `>` that closes the list as
    // part of its own `>>`; `consume_gt` drains the banked one.
    if (banked_gt_ > 0) {
      break;
    }
    if (!match(lexer::TokenKind::Comma)) {
      break;
    }
  }
  if (!consume_gt()) {
    expect(lexer::TokenKind::Greater, "`>`");
    return false;
  }
  return true;
}

bool Parser::parse_fn_signature(FnSignature& signature, bool keyword_consumed) {
  if (!keyword_consumed && !expect(lexer::TokenKind::Fn, "function")) {
    return false;
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("function name");
  if (name.is_err()) {
    return false;
  }
  signature.name = std::move(name).unwrap();
  if (!parse_generic_params(signature.generic)) {
    return false;
  }
  if (!expect(lexer::TokenKind::LParen, "`(`")) {
    return false;
  }
  if (!parse_fn_params(signature.params)) {
    return false;
  }
  if (!expect(lexer::TokenKind::RParen, "`)`")) {
    return false;
  }
  if (match(lexer::TokenKind::Arrow)) {
    signature.return_type = parse_closed_type();
    if (!signature.return_type.is_valid()) {
      return false;
    }
  }
  return true;
}

ast::ItemIdx Parser::parse_fn(bool is_pub,
                              bool is_unsafe,
                              bool is_comp,
                              bool keyword_consumed,
                              bool is_extern_c) {
  const usize mark = pos_;
  FnSignature signature;
  if (!parse_fn_signature(signature, keyword_consumed)) {
    return ast::ItemIdx::invalid();
  }
  ast::BlockIdx body = parse_header_block();
  if (!body.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Fn;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemFn{
      .name = signature.name,
      .generic = ast::copy_to_arena(ast_.spans, signature.generic),
      .params = ast::copy_to_arena(ast_.spans, signature.params),
      .return_type = signature.return_type,
      .body = body,
      .is_unsafe = is_unsafe,
      .is_comp = is_comp,
      .is_extern_c = is_extern_c,
  });
  return ast_.items.push_back(node);
}

// Marks a declaration head so a bare name in it binds even before name
// resolution. Nested patterns inherit the role: `(x, y) := p` binds
// both names, and `Some(x) := p` still names a refutable constructor.
void mark_binding_context(ast::AstArena& ast, ast::PatternIdx pattern) {
  if (!pattern.is_valid() || ast.exhausted()) {
    return;
  }
  ast::PatternNode& node = ast.patterns[pattern];
  if (node.binding_context) {
    return;
  }
  node.binding_context = true;
  switch (node.kind) {
    case ast::PatternKind::Or:
      for (ast::PatternIdx alt : node.payload.or_pat.alternatives) {
        mark_binding_context(ast, alt);
      }
      break;
    case ast::PatternKind::Tuple:
      for (ast::PatternIdx element : node.payload.tuple.elements) {
        mark_binding_context(ast, element);
      }
      break;
    case ast::PatternKind::Struct:
      for (const ast::FieldPattern& field : node.payload.strukt.fields) {
        mark_binding_context(ast, field.pattern);
      }
      break;
    case ast::PatternKind::Ref:
      mark_binding_context(ast, node.payload.ref.inner);
      break;
    default: break;
  }
}

bool Parser::parse_fn_params(std::vector<ast::ItemFnParam>& params) {
  if (!check(lexer::TokenKind::RParen)) {
    while (true) {
      // A parameter may carry its own `comp` marker: the compile-time
      // parameters the checker reads beside the function's.
      const bool is_comp = match_word("comp");
      ast::PatternIdx pattern = ast::PatternIdx::invalid();
      ast::TypeIdx type = ast::TypeIdx::invalid();
      bool is_variadic = false;
      if (ref_self_parameter_shape()) {
        const lexer::Token amp = peek();
        const u32 index = bag_.emit<i18n::Key::ParserRefSelfParameter>(
            DiagCode::Spelling, amp.span);
        (void)index;
        advance();  // `&`
        const bool is_mut = peek_kind() == lexer::TokenKind::Mut;
        pattern = parse_pattern();  // `mut self` or `self`
        if (!pattern.is_valid()) {
          return false;
        }
        mark_binding_context(ast_, pattern);
        type = ref_self_type(is_mut, amp.span);
      } else {
        pattern = parse_pattern();
        if (!pattern.is_valid()) {
          return false;
        }
        mark_binding_context(ast_, pattern);
        if (!expect(lexer::TokenKind::Colon, "`:`")) {
          return false;
        }
        if (check(lexer::TokenKind::DotDot)) {
          // `args: ..` collects the call's remaining arguments; the
          // name binds them and only the compiler expands the call.
          ast::PatternNode& named = ast_.patterns[pattern];
          if (named.kind == ast::PatternKind::Name &&
              ast_.paths[named.payload.name.path].segments.size() == 1) {
            const ast::Ident only =
                ast_.paths[named.payload.name.path].segments[0];
            named.kind = ast::PatternKind::Ident;
            named.payload.ident = ast::PatternIdent{.name = only};
          }
          if (named.kind != ast::PatternKind::Ident) {
            const u32 index = bag_.emit<i18n::Key::ParserVariadicParameter>(
                DiagCode::UnexpectedToken, named.span);
            (void)index;
            return false;
          }
          advance();
          is_variadic = true;
        } else {
          type = parse_closed_type();
          if (!type.is_valid()) {
            return false;
          }
          // A typed variadic spells the element type before the dots:
          // `args: T..`. An untyped one wrote `args: ..` above.
          if (check(lexer::TokenKind::DotDot)) {
            advance();
            is_variadic = true;
          }
        }
      }
      params.push_back(ast::ItemFnParam{pattern, type, is_comp, is_variadic});
      if (is_variadic) {
        if (check(lexer::TokenKind::Comma)) {
          const u32 index = bag_.emit<i18n::Key::ParserVariadicParameter>(
              DiagCode::UnexpectedToken, ast_.patterns[pattern].span);
          (void)index;
          return false;
        }
        break;
      }
      if (!match(lexer::TokenKind::Comma)) {
        break;
      }
      if (check(lexer::TokenKind::RParen)) {
        break;
      }
    }
  }
  return true;
}

bool Parser::ref_self_parameter_shape() const {
  using K = lexer::TokenKind;
  if (peek_kind() != K::Amp) {
    return false;
  }
  const K next = peek_kind(1);
  if (next == K::Self) {
    const K after = peek_kind(2);
    return after == K::Comma || after == K::RParen;
  }
  if (next == K::Mut && peek_kind(2) == K::Self) {
    const K after = peek_kind(3);
    return after == K::Comma || after == K::RParen;
  }
  return false;
}

ast::TypeIdx Parser::ref_self_type(bool is_mut, diag::Span span) {
  std::vector<ast::Ident> segments;
  segments.push_back(ast::Ident{"Self", span});
  ast::Path path;
  path.segments = ast::copy_to_arena(ast_.spans, segments);
  path.span = span;
  ast::TypeNode path_type;
  path_type.kind = ast::TypeKind::Path;
  path_type.span = span;
  path_type.payload.set(ast::TypePath{
      .path = ast_.paths.push_back(path),
      .args = {},
  });
  const ast::TypeIdx self_type = ast_.types.push_back(path_type);
  ast::TypeNode ref_type;
  ref_type.kind = ast::TypeKind::Ref;
  ref_type.span = span;
  ref_type.payload.set(ast::TypeRef{
      .is_mut = is_mut,
      .inner = self_type,
  });
  return ast_.types.push_back(ref_type);
}

ast::ItemIdx Parser::parse_intrinsic_fn(bool is_pub, bool is_unsafe) {
  const usize mark = pos_;
  if (!match_word("intrinsic")) {
    report_unexpected("`intrinsic`");
    return ast::ItemIdx::invalid();
  }
  if (!expect(lexer::TokenKind::Fn, "function")) {
    return ast::ItemIdx::invalid();
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("function name");
  if (name.is_err()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::GenericParam> generic;
  if (!parse_generic_params(generic)) {
    return ast::ItemIdx::invalid();
  }
  if (!expect(lexer::TokenKind::LParen, "`(`")) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::ItemFnParam> params;
  if (!parse_fn_params(params)) {
    return ast::ItemIdx::invalid();
  }
  if (!expect(lexer::TokenKind::RParen, "`)`")) {
    return ast::ItemIdx::invalid();
  }
  ast::TypeIdx return_type = ast::TypeIdx::invalid();
  if (match(lexer::TokenKind::Arrow)) {
    return_type = parse_closed_type();
    if (!return_type.is_valid()) {
      return ast::ItemIdx::invalid();
    }
  }
  // Intrinsic declarations carry no body: the signature ends here.
  if (!expect_separator()) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Intrinsic;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemIntrinsic{
      .name = std::move(name).unwrap(),
      .generic = ast::copy_to_arena(ast_.spans, generic),
      .params = ast::copy_to_arena(ast_.spans, params),
      .return_type = return_type,
      .is_unsafe = is_unsafe,
  });
  return ast_.items.push_back(node);
}

ast::ItemIdx Parser::parse_extern(bool is_pub, bool is_unsafe, bool is_comp) {
  const usize mark = pos_;
  if (!expect(lexer::TokenKind::Extern, "`extern`")) {
    return ast::ItemIdx::invalid();
  }
  if (!check(lexer::TokenKind::String)) {
    const u32 index = bag_.emit<i18n::Key::ParserExternNeedsConvention>(
        DiagCode::UnexpectedToken, peek().span);
    (void)index;
    return ast::ItemIdx::invalid();
  }
  const diag::Span convention_span = peek().span;
  const std::string_view raw =
      bytes_.substr(convention_span.offset, convention_span.length);
  advance();
  if (raw != "\"C\"") {
    const u32 index = bag_.emit<i18n::Key::ParserExternConvention>(
        DiagCode::UnexpectedToken, convention_span);
    (void)index;
    return ast::ItemIdx::invalid();
  }
  if (is_comp) {
    const u32 index = bag_.emit<i18n::Key::ParserExternConvention>(
        DiagCode::UnexpectedToken, convention_span);
    (void)index;
    return ast::ItemIdx::invalid();
  }
  if (check(lexer::TokenKind::Fn)) {
    // An `extern "C" fn` is a definition: alcy code with the platform
    // C ABI, visible to foreign callers under the written name.
    return parse_fn(is_pub, is_unsafe, /*is_comp=*/false,
                    /*keyword_consumed=*/false, /*is_extern_c=*/true);
  }
  // `unsafe extern "C" { ... }` keeps the marker and the block: the
  // unsafe marks the calls inside, carried by the declarations, not
  // the block itself.
  if (!expect_header_lbrace()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::ItemExternFn> fns;
  while (!check(lexer::TokenKind::RBrace) && !at_end()) {
    if (match(lexer::TokenKind::Semicolon)) {
      continue;
    }
    FnSignature signature;
    if (!parse_fn_signature(signature)) {
      synchronize(true);
      continue;
    }
    // A declaration carries no body: the signature ends here.
    if (!expect_separator()) {
      synchronize(true);
      continue;
    }
    fns.push_back(ast::ItemExternFn{
        .name = signature.name,
        .generic = ast::copy_to_arena(ast_.spans, signature.generic),
        .params = ast::copy_to_arena(ast_.spans, signature.params),
        .return_type = signature.return_type,
    });
  }
  if (!expect(lexer::TokenKind::RBrace, "`}`")) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode block;
  block.kind = ast::ItemKind::Extern;
  block.span = span_from(mark);
  block.is_pub = is_pub;
  block.payload.set(ast::ItemExtern{
      .convention = raw.substr(1, raw.size() - 2),
      .fns = ast::copy_to_arena(ast_.spans, fns),
  });
  return ast_.items.push_back(block);
}

ast::ItemIdx Parser::parse_struct(bool is_pub, const Attributes& attrs) {
  const usize mark = pos_;
  validate_layout(attrs.layout, span_from(mark));
  if (attrs.layout.tag_size != 0) {
    const u32 index = bag_.emit<i18n::Key::ParserLayoutTagOnStruct>(
        DiagCode::UnknownAttribute, span_from(mark));
    (void)index;
  }
  if (!expect(lexer::TokenKind::Struct, "struct")) {
    return ast::ItemIdx::invalid();
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("struct name");
  if (name.is_err()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::GenericParam> params;
  if (!parse_generic_params(params)) {
    return ast::ItemIdx::invalid();
  }
  if (!expect_header_lbrace()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::ItemStructField> fields;
  while (!check(lexer::TokenKind::RBrace) && !at_end()) {
    Attributes field_attrs;
    if (peek_kind() == lexer::TokenKind::Hash) {
      const diag::Span field_span = peek().span;
      field_attrs = parse_attribute_list();
      if (field_attrs.repr_c) {
        const u32 index = bag_.emit<i18n::Key::ParserAttributeNotOnField>(
            DiagCode::UnknownAttribute, field_span, "repr");
        (void)index;
      }
      if (field_attrs.is_test) {
        const u32 index = bag_.emit<i18n::Key::ParserAttributeNotOnField>(
            DiagCode::UnknownAttribute, field_span, "test");
        (void)index;
      }
      if (field_attrs.when_false) {
        const u32 index = bag_.emit<i18n::Key::ParserAttributeNotOnField>(
            DiagCode::UnknownAttribute, field_span, "when");
        (void)index;
      }
      if (field_attrs.layout.tag_size != 0) {
        const u32 index = bag_.emit<i18n::Key::ParserLayoutTagOnField>(
            DiagCode::UnknownAttribute, peek().span);
        (void)index;
        field_attrs.layout.tag_size = 0;
      }
      validate_layout(field_attrs.layout, peek().span);
    }
    const bool field_pub = match(lexer::TokenKind::Pub);
    base::Result<ast::Ident, diag::Reported> field_name =
        parse_ident("field name");
    if (field_name.is_err()) {
      return ast::ItemIdx::invalid();
    }
    if (!expect(lexer::TokenKind::Colon, "`:`")) {
      return ast::ItemIdx::invalid();
    }
    ast::TypeIdx type = parse_closed_type();
    if (!type.is_valid()) {
      return ast::ItemIdx::invalid();
    }
    fields.push_back(ast::ItemStructField{
        std::move(field_name).unwrap(), type, field_pub, field_attrs.layout,
        ast::copy_to_arena(ast_.spans, field_attrs.lint_allows)});
    if (!match(lexer::TokenKind::Comma)) {
      break;
    }
  }
  if (!expect(lexer::TokenKind::RBrace, "`}`")) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Struct;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemStruct{
      .name = std::move(name).unwrap(),
      .params = ast::copy_to_arena(ast_.spans, params),
      .fields = ast::copy_to_arena(ast_.spans, fields),
      .layout = attrs.layout,
  });
  return ast_.items.push_back(node);
}

ast::ItemIdx Parser::parse_enum(bool is_pub, const Attributes& attrs) {
  const usize mark = pos_;
  validate_layout(attrs.layout, span_from(mark));
  if (!expect(lexer::TokenKind::Enum, "enum")) {
    return ast::ItemIdx::invalid();
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("enum name");
  if (name.is_err()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::GenericParam> params;
  if (!parse_generic_params(params)) {
    return ast::ItemIdx::invalid();
  }
  if (!expect_header_lbrace()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::ItemEnumVariant> variants;
  while (!check(lexer::TokenKind::RBrace) && !at_end()) {
    base::Result<ast::Ident, diag::Reported> variant_name =
        parse_ident("variant name");
    if (variant_name.is_err()) {
      return ast::ItemIdx::invalid();
    }
    std::vector<ast::TypeIdx> fields;
    if (match(lexer::TokenKind::LParen)) {
      if (!check(lexer::TokenKind::RParen)) {
        while (true) {
          ast::TypeIdx field = parse_type();
          if (!field.is_valid()) {
            return ast::ItemIdx::invalid();
          }
          fields.push_back(field);
          if (!match(lexer::TokenKind::Comma)) {
            break;
          }
          if (check(lexer::TokenKind::RParen)) {
            break;
          }
        }
      }
      if (!expect(lexer::TokenKind::RParen, "`)`")) {
        return ast::ItemIdx::invalid();
      }
    }
    variants.push_back(
        ast::ItemEnumVariant{std::move(variant_name).unwrap(),
                             ast::copy_to_arena(ast_.spans, fields)});
    if (!match(lexer::TokenKind::Comma)) {
      break;
    }
  }
  if (!expect(lexer::TokenKind::RBrace, "`}`")) {
    return ast::ItemIdx::invalid();
  }
  // An eight-byte tag can name every representable variant index; a
  // smaller one has a hard limit that a 64-bit shift would wrap past.
  const u64 tag_limit = attrs.layout.tag_size == 8
                            ? ~u64{0}
                            : (1ull << (attrs.layout.tag_size * 8ull));
  if (attrs.layout.tag_size != 0 && variants.size() > tag_limit) {
    const u32 index = bag_.emit<i18n::Key::ParserLayoutTagTooSmall>(
        DiagCode::UnknownAttribute, span_from(mark));
    (void)index;
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Enum;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemEnum{
      .name = std::move(name).unwrap(),
      .params = ast::copy_to_arena(ast_.spans, params),
      .variants = ast::copy_to_arena(ast_.spans, variants),
      .layout = attrs.layout,
  });
  return ast_.items.push_back(node);
}

bool Parser::parse_generic_params(std::vector<ast::GenericParam>& params) {
  if (!match(lexer::TokenKind::Less)) {
    return true;
  }
  bool closed = false;
  // A parameter that writes a default pins every parameter after it to
  // write one too: an omitted argument fills from the tail, so a hole
  // in the middle would leave the filling undefined.
  bool defaulted = false;
  while (!check(lexer::TokenKind::Greater) && !at_end()) {
    base::Result<ast::Ident, diag::Reported> param =
        parse_ident("type parameter");
    if (param.is_err()) {
      return false;
    }
    ast::Ident name = std::move(param).unwrap();
    for (const ast::GenericParam& existing : params) {
      if (existing.name.name == name.name) {
        const u32 index = bag_.emit<i18n::Key::ParserDuplicateTypeParameter>(
            DiagCode::UnexpectedToken, name.span, name.name);
        (void)index;
        return false;
      }
    }
    // The primitive spellings name the primitive types in type
    // position, so a parameter under one would shadow nothing: every
    // read of the spelling is the primitive.
    if (ast::is_primitive_spelling(name.name)) {
      const u32 index = bag_.emit<i18n::Key::ParserPrimitiveTypeName>(
          DiagCode::UnexpectedToken, name.span, name.name);
      (void)index;
      return false;
    }
    ast::TypeIdx type = ast::TypeIdx::invalid();
    std::vector<ast::TypeIdx> extra_bounds;
    if (match(lexer::TokenKind::Colon)) {
      type = parse_type();
      if (!type.is_valid()) {
        return false;
      }
      // `T: A + B`: the annotations after the first are bounds too.
      while (match(lexer::TokenKind::Plus)) {
        const ast::TypeIdx bound = parse_type();
        if (!bound.is_valid()) {
          return false;
        }
        extra_bounds.push_back(bound);
      }
    }
    ast::TypeIdx default_type = ast::TypeIdx::invalid();
    if (match(lexer::TokenKind::Eq)) {
      default_type = parse_type();
      if (!default_type.is_valid()) {
        return false;
      }
    } else if (defaulted) {
      const u32 index =
          bag_.emit<i18n::Key::ParserDefaultTypeParameterTrailing>(
              DiagCode::UnexpectedToken, name.span, name.name);
      (void)index;
      return false;
    }
    defaulted = defaulted || default_type.is_valid();
    params.push_back(ast::GenericParam{
        name, type, ast::copy_to_arena(ast_.spans, extra_bounds),
        default_type});
    // A nested generic annotation absorbs the `>` that closes the list
    // as part of its own `>>`; the banked half is that closer.
    if (banked_gt_ > 0) {
      consume_gt();
      closed = true;
      break;
    }
    if (!match(lexer::TokenKind::Comma)) {
      break;
    }
  }
  if (!closed && !expect(lexer::TokenKind::Greater, "`>`")) {
    return false;
  }
  return true;
}

ast::ItemIdx Parser::parse_impl(bool is_pub, bool is_unsafe) {
  const usize mark = pos_;
  if (!expect(lexer::TokenKind::Impl, "impl")) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::GenericParam> params;
  if (!parse_generic_params(params)) {
    return ast::ItemIdx::invalid();
  }
  ast::TypeIdx type = parse_closed_type();
  if (!type.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  ast::TypeIdx spec = ast::TypeIdx::invalid();
  if (match(lexer::TokenKind::For)) {
    // `impl S for T`: the type just parsed is the spec side, so it
    // must be a plain path. Spec arguments (`Iterator<T>`) ride the
    // same type grammar as the target.
    if (ast_.types[type].kind != ast::TypeKind::Path) {
      const diag::Span span = ast_.types[type].span;
      const u32 index = bag_.emit<i18n::Key::ParserExpectedFound>(
          DiagCode::UnexpectedToken, span, "a spec",
          bytes_.substr(span.offset, span.length));
      (void)index;
      return ast::ItemIdx::invalid();
    }
    spec = type;
    type = parse_closed_type();
    if (!type.is_valid()) {
      return ast::ItemIdx::invalid();
    }
  }
  if (!expect_header_lbrace()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::ItemIdx> methods;
  std::vector<ast::ItemIdx> consts;
  while (!check(lexer::TokenKind::RBrace) && !at_end()) {
    if (match(lexer::TokenKind::Semicolon)) {
      continue;
    }
    // `#[when(...)]` gates a method the same way it gates a free item:
    // a gate that evaluates to false on this target removes the method
    // from the block before anything downstream sees it.
    Attributes attributes;
    if (peek_kind() == lexer::TokenKind::Hash) {
      const diag::Span attribute_span = peek().span;
      attributes = parse_attribute_list();
      if (attributes.repr_c) {
        const u32 index = bag_.emit<i18n::Key::ParserReprNotOnStruct>(
            DiagCode::ReprNotOnStruct, attributes.repr_span);
        (void)index;
      }
      // A run gathers tests from module items, so a method cannot be one.
      // Without this the marker would be read and then dropped in silence.
      if (attributes.is_test) {
        const u32 index = bag_.emit<i18n::Key::ParserTestNotOnMethod>(
            DiagCode::UnexpectedToken, attribute_span);
        (void)index;
      }
    }
    // The two `match`es read the one token stream in order, so they are
    // statements and not arguments: a build that evaluates arguments
    // right to left reads `unsafe` while it is still at `pub`, and the
    // method arrives at `parse_fn` a token early.
    const bool is_pub = match(lexer::TokenKind::Pub);
    const diag::Span unsafe_span = peek().span;
    const bool is_unsafe = match(lexer::TokenKind::Unsafe);
    const bool is_const = check(lexer::TokenKind::Const);
    if (is_const && is_unsafe) {
      const u32 index = bag_.emit<i18n::Key::ParserUnsafeOnlyOnFunctions>(
          DiagCode::UnexpectedToken, unsafe_span);
      (void)index;
    }
    ast::ItemIdx member =
        is_const ? parse_const(is_pub) : parse_fn(is_pub, is_unsafe, false);
    if (!member.is_valid()) {
      synchronize(true);
      continue;
    }
    ast::ItemNode& node = ast_.items[member];
    node.when_false = attributes.when_false;
    node.lint_allows = ast::copy_to_arena(ast_.spans, attributes.lint_allows);
    if (attributes.inline_kind != ast::InlineKind::None &&
        node.kind == ast::ItemKind::Fn) {
      ast::ItemFn fn = node.payload.get<ast::ItemFn>();
      fn.inline_kind = attributes.inline_kind;
      node.payload.set(fn);
    } else if (attributes.inline_kind != ast::InlineKind::None) {
      const u32 index = bag_.emit<i18n::Key::ParserInlineNotOnFunction>(
          DiagCode::InlineNotOnFunction, node.span);
      (void)index;
    }
    if (attributes.mangle_kind != ast::MangleKind::Default) {
      const u32 index = bag_.emit<i18n::Key::ParserMangleNotApplicable>(
          DiagCode::MangleNotApplicable, node.span);
      (void)index;
    }
    if (!attributes.when_false) {
      if (is_const) {
        consts.push_back(member);
      } else {
        methods.push_back(member);
      }
    }
  }
  if (!expect(lexer::TokenKind::RBrace, "`}`")) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Impl;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemImpl{
      .params = ast::copy_to_arena(ast_.spans, params),
      .type = type,
      .spec = spec,
      .methods = ast::copy_to_arena(ast_.spans, methods),
      .consts = ast::copy_to_arena(ast_.spans, consts),
      .is_unsafe = is_unsafe,
  });
  return ast_.items.push_back(node);
}

bool Parser::parse_spec_method(ast::SpecMethod& method) {
  const bool is_unsafe = match(lexer::TokenKind::Unsafe);
  FnSignature signature;
  if (!parse_fn_signature(signature)) {
    return false;
  }
  // No default bodies in v1: a spec declares signatures, and every
  // implementation supplies each one.
  if (!expect_separator()) {
    return false;
  }
  method = ast::SpecMethod{
      .name = signature.name,
      .generic = ast::copy_to_arena(ast_.spans, signature.generic),
      .params = ast::copy_to_arena(ast_.spans, signature.params),
      .return_type = signature.return_type,
      .is_unsafe = is_unsafe,
  };
  return true;
}

ast::ItemIdx Parser::parse_spec(bool is_pub,
                                bool keyword_consumed,
                                bool is_intrinsic,
                                bool is_unsafe) {
  const usize mark = pos_;
  if (is_intrinsic && !match_word("intrinsic")) {
    report_unexpected("`intrinsic`");
    return ast::ItemIdx::invalid();
  }
  if (!keyword_consumed && !match_word("spec")) {
    report_unexpected("spec");
    return ast::ItemIdx::invalid();
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("spec name");
  if (name.is_err()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::GenericParam> params;
  if (!parse_generic_params(params)) {
    return ast::ItemIdx::invalid();
  }
  // `spec Eq: PartialEq` refines a super-spec: a path the
  // checker resolves to another spec, whose implementation every
  // implementation of this one then requires.
  ast::TypeIdx super = ast::TypeIdx::invalid();
  if (match(lexer::TokenKind::Colon)) {
    super = parse_closed_type();
    if (!super.is_valid()) {
      return ast::ItemIdx::invalid();
    }
  }
  if (!expect_header_lbrace()) {
    return ast::ItemIdx::invalid();
  }
  std::vector<ast::SpecMethod> methods;
  while (!check(lexer::TokenKind::RBrace) && !at_end()) {
    if (match(lexer::TokenKind::Semicolon)) {
      continue;
    }
    if (match(lexer::TokenKind::Pub)) {
      // Method visibility is not checked; accept the marker for
      // consistency with inherent impl blocks.
    }
    ast::SpecMethod method;
    if (!parse_spec_method(method)) {
      synchronize(true);
      continue;
    }
    methods.push_back(method);
  }
  if (!expect(lexer::TokenKind::RBrace, "`}`")) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Spec;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemSpec{
      .name = std::move(name).unwrap(),
      .is_intrinsic = is_intrinsic,
      .is_unsafe = is_unsafe,
      .params = ast::copy_to_arena(ast_.spans, params),
      .super = super,
      .methods = ast::copy_to_arena(ast_.spans, methods),
  });
  return ast_.items.push_back(node);
}

bool Parser::expect_static_const_equals() {
  if (peek_kind() == lexer::TokenKind::Eq) {
    const lexer::Token eq = peek();
    (void)bag_.emit<i18n::Key::ParserStaticConstSpelling>(DiagCode::Spelling,
                                                          eq.span);
    match(lexer::TokenKind::Eq);
    return true;
  }
  return expect(lexer::TokenKind::ColonEq, "`:=`");
}

ast::ItemIdx Parser::parse_static(bool is_pub) {
  const usize mark = pos_;
  if (!expect(lexer::TokenKind::Static, "static")) {
    return ast::ItemIdx::invalid();
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("static name");
  if (name.is_err()) {
    return ast::ItemIdx::invalid();
  }
  if (!expect(lexer::TokenKind::Colon, "`:`")) {
    return ast::ItemIdx::invalid();
  }
  ast::TypeIdx type = parse_closed_type();
  if (!type.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  if (!expect_static_const_equals()) {
    return ast::ItemIdx::invalid();
  }
  ast::ExprIdx init = parse_expr();
  if (!init.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Static;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemStatic{
      .name = std::move(name).unwrap(),
      .type = type,
      .init = init,
  });
  return ast_.items.push_back(node);
}

ast::ItemIdx Parser::parse_const(bool is_pub) {
  const usize mark = pos_;
  if (!expect(lexer::TokenKind::Const, "const")) {
    return ast::ItemIdx::invalid();
  }
  base::Result<ast::Ident, diag::Reported> name = parse_ident("const name");
  if (name.is_err()) {
    return ast::ItemIdx::invalid();
  }
  if (!expect(lexer::TokenKind::Colon, "`:`")) {
    return ast::ItemIdx::invalid();
  }
  ast::TypeIdx type = parse_closed_type();
  if (!type.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  if (!expect_static_const_equals()) {
    return ast::ItemIdx::invalid();
  }
  ast::ExprIdx init = parse_expr();
  if (!init.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Const;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemConst{
      .name = std::move(name).unwrap(),
      .type = type,
      .init = init,
  });
  return ast_.items.push_back(node);
}

ast::ItemIdx Parser::parse_use(bool is_pub, bool keyword_consumed) {
  const usize mark = pos_;
  if (!keyword_consumed && !expect(lexer::TokenKind::Use, "use")) {
    return ast::ItemIdx::invalid();
  }
  ast::PathIdx path = parse_path();
  if (!path.is_valid()) {
    return ast::ItemIdx::invalid();
  }
  ast::ItemNode node;
  node.kind = ast::ItemKind::Use;
  node.span = span_from(mark);
  node.is_pub = is_pub;
  node.payload.set(ast::ItemUse{
      .path = path,
      .has_alias = false,
      .alias = ast::Ident{},
  });
  if (match(lexer::TokenKind::As)) {
    base::Result<ast::Ident, diag::Reported> alias = parse_ident("alias");
    if (alias.is_err()) {
      return ast::ItemIdx::invalid();
    }
    node.payload.set(ast::ItemUse{
        .path = node.payload.get<ast::ItemUse>().path,
        .has_alias = true,
        .alias = std::move(alias).unwrap(),
    });
  }
  if (!expect_separator()) {
    return ast::ItemIdx::invalid();
  }
  return ast_.items.push_back(node);
}

bool Parser::consume_gt() {
  if (banked_gt_ > 0) {
    --banked_gt_;
    return true;
  }
  if (check(lexer::TokenKind::Greater)) {
    advance();
    return true;
  }
  if (check(lexer::TokenKind::GreaterGreater)) {
    advance();
    banked_gt_ = 1;
    return true;
  }
  return false;
}

bool Parser::parse_decimal_u64(u64* out) {
  const diag::Span span = peek().span;
  const std::string_view spelling = bytes_.substr(span.offset, span.length);
  u64 value = 0;
  for (char c : spelling) {
    if (c == '_') {
      continue;
    }
    if (c < '0' || c > '9') {
      const u32 index = bag_.emit<i18n::Key::ParserArrayLengthNotDecimal>(
          DiagCode::UnexpectedToken, span);
      (void)index;
      return false;
    }
    // Reject rather than wrap: a wrapped length would silently become a
    // smaller array, or zero.
    const u64 digit = static_cast<u64>(c - '0');
    if (value > (U64_MAX - digit) / 10) {
      const u32 index = bag_.emit<i18n::Key::ParserArrayLengthTooLarge>(
          DiagCode::UnexpectedToken, span);
      (void)index;
      return false;
    }
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

void emit_nesting_too_deep(diag::DiagBag& bag, diag::Span span, u32 limit) {
  const u32 index =
      bag.emit<i18n::Key::ParserNestingTooDeep>(DiagCode::TooDeep, span, limit);
  (void)index;
}

ast::BlockIdx Parser::parse_header_block() {
  check_header_brace();
  return parse_block();
}

bool Parser::expect_header_lbrace() {
  check_header_brace();
  return expect(lexer::TokenKind::LBrace, "`{`");
}

void Parser::check_header_brace() {
  if (peek_kind() != lexer::TokenKind::LBrace || !next_token_on_new_line()) {
    return;
  }
  const u32 index = bag_.emit<i18n::Key::ParserBlockBraceOnHeader>(
      DiagCode::UnexpectedToken, peek().span);
  (void)index;
}

bool Parser::next_token_on_new_line() const {
  if (at_end()) {
    return false;
  }
  usize at = static_cast<usize>(previous_span_.offset) + previous_span_.length;
  const usize end = peek().span.offset;
  if (end > bytes_.size() || at > end) {
    return false;
  }
  // Only whitespace and comments may stand in the gap; a newline
  // outside a comment is what breaks the line. A block comment may
  // span lines without ending the brace's line, which is how the
  // scanner reads it too.
  while (at < end) {
    const char c = bytes_[at];
    if (c == '\n') {
      return true;
    }
    if (c == ' ' || c == '\t' || c == '\r') {
      ++at;
      continue;
    }
    if (c == '/' && at + 1 < end && bytes_[at + 1] == '/') {
      at += 2;
      while (at < end && bytes_[at] != '\n') {
        ++at;
      }
      continue;
    }
    if (c == '/' && at + 1 < end && bytes_[at + 1] == '*') {
      u32 depth = 1;
      at += 2;
      while (at < end && depth > 0) {
        if (bytes_[at] == '/' && at + 1 < end && bytes_[at + 1] == '*') {
          ++depth;
          at += 2;
        } else if (bytes_[at] == '*' && at + 1 < end && bytes_[at + 1] == '/') {
          --depth;
          at += 2;
        } else {
          ++at;
        }
      }
      continue;
    }
    // Something else stands in the gap, so the line cannot be judged
    // here; the parser's own error is the better report.
    return false;
  }
  return false;
}

ast::BlockIdx Parser::parse_block() {
  if (ast_.exhausted()) {
    return ast::BlockIdx::invalid();
  }
  if (nesting_exhausted(nesting_, reported_too_deep_, peek().span, bag_)) {
    return ast::BlockIdx::invalid();
  }
  const base::NestingScope scope(nesting_);
  const usize mark = pos_;
  if (!expect(lexer::TokenKind::LBrace, "`{`")) {
    return ast::BlockIdx::invalid();
  }
  std::vector<ast::StmtIdx> statements;
  ast::ExprIdx value = ast::ExprIdx::invalid();
  while (!check(lexer::TokenKind::RBrace) && !at_end()) {
    if (match(lexer::TokenKind::Semicolon)) {
      continue;
    }
    ast::StmtIdx stmt = parse_stmt();
    if (!stmt.is_valid()) {
      if (ast_.exhausted()) {
        break;
      }
      synchronize(true);
      continue;
    }
    if (ast_.stmts[stmt].kind == ast::StmtKind::Expr &&
        (check(lexer::TokenKind::RBrace) || at_end() ||
         (check(lexer::TokenKind::Semicolon) &&
          (pos_ + 1 >= tokens_.size() ||
           tokens_[pos_ + 1].kind == lexer::TokenKind::RBrace ||
           tokens_[pos_ + 1].kind == lexer::TokenKind::Eof)))) {
      value = ast_.stmts[stmt].payload.get<ast::StmtExpr>().value;
      match(lexer::TokenKind::Semicolon);
      break;
    }
    statements.push_back(stmt);
    if (!match_separator()) {
      const u32 index = bag_.emit<i18n::Key::ParserExpectedSemicolon>(
          DiagCode::UnexpectedToken, peek().span);
      (void)index;
      synchronize(true);
    }
  }
  if (!expect(lexer::TokenKind::RBrace, "`}`") && !at_end()) {
    return ast::BlockIdx::invalid();
  }
  // A buffer that ends mid-block is an editor typing the body: the
  // statements parsed so far still name their declarations, so the
  // block stands and the missing closer stays the one report.
  ast::Block block;
  block.span = span_from(mark);
  block.statements = ast::copy_to_arena(ast_.spans, statements);
  block.value = value;
  return ast_.blocks.push_back(block);
}

std::optional<bool> Parser::spelled_equals(usize first,
                                           bool require_ascription) const {
  using K = lexer::TokenKind;
  bool ascription = false;
  i32 depth = 0;
  for (usize ahead = first;; ++ahead) {
    const K kind = peek_kind(ahead);
    if (kind == K::Eof) {
      break;
    }
    if (depth == 0) {
      if (kind == K::Semicolon || kind == K::RBrace || kind == K::ColonEq) {
        break;
      }
      if (kind == K::Eq) {
        if (require_ascription && !ascription) {
          break;
        }
        return ascription;
      }
      if (kind == K::Colon) {
        ascription = true;
      }
    }
    if (kind == K::LParen || kind == K::LBracket || kind == K::LBrace) {
      ++depth;
    } else if ((kind == K::RParen || kind == K::RBracket ||
                kind == K::RBrace) &&
               depth > 0) {
      --depth;
    }
  }
  return std::nullopt;
}

std::optional<ast::StmtIdx> Parser::parse_spelled_declaration(usize mark) {
  using K = lexer::TokenKind;
  const lexer::Token start = peek();
  const std::string_view word =
      bytes_.substr(start.span.offset, start.span.length);
  bool keyword = false;     // `let`/`var`, consumed before the pattern
  bool type_first = false;  // the type token leads the line
  bool matched = false;
  if (start.kind == K::Ident && (word == "let" || word == "var")) {
    // `let a ...` / `var a ...`: a binding named let/var has a
    // separator next, not a pattern.
    const K after = peek_kind(1);
    if (after == K::Mut || after == K::Ident || after == K::Underscore) {
      if (word == "let") {
        const u32 index = bag_.emit<i18n::Key::ParserLetSpelling>(
            DiagCode::Spelling, start.span);
        (void)index;
      } else {
        const u32 index = bag_.emit<i18n::Key::ParserVarSpelling>(
            DiagCode::Spelling, start.span);
        (void)index;
      }
      keyword = true;
      matched = true;
    }
  } else if (start.kind == K::Mut && peek_kind(1) == K::Ident) {
    // `mut a = ...` and `mut a: T = ...`: the mutable spelling wrote
    // `=` for `:=`, with or without an ascription of its own. The
    // ascription decides which form of the declaration to name.
    const std::optional<bool> ascription = spelled_equals(2, false);
    if (ascription.has_value()) {
      if (*ascription) {
        const u32 index = bag_.emit<i18n::Key::ParserTypedDeclarationSpelling>(
            DiagCode::Spelling, start.span);
        (void)index;
      } else {
        const u32 index = bag_.emit<i18n::Key::ParserMutDeclarationSpelling>(
            DiagCode::Spelling, start.span);
        (void)index;
      }
      matched = true;
    }
  } else if (start.kind == K::Ident && peek_kind(1) == K::Ident &&
             (peek_kind(2) == K::Eq || peek_kind(2) == K::ColonEq) &&
             ast::is_primitive_spelling(word)) {
    const u32 index = bag_.emit<i18n::Key::ParserTypeFirstDeclarationSpelling>(
        DiagCode::Spelling, start.span);
    (void)index;
    matched = true;
    type_first = true;
  } else if (start.kind == K::Ident) {
    // `a: T = ...`: a typed declaration that wrote `=` for `:=`. A
    // plain `a = ...` has no ascription and stays an ordinary
    // reassignment for the analyzer to judge.
    if (spelled_equals(1, true).has_value()) {
      const u32 index = bag_.emit<i18n::Key::ParserTypedDeclarationSpelling>(
          DiagCode::Spelling, start.span);
      (void)index;
      matched = true;
    }
  }
  if (!matched) {
    return std::nullopt;
  }
  if (keyword) {
    advance();  // `let`/`var`
  }
  ast::TypeIdx type = ast::TypeIdx::invalid();
  if (type_first) {
    type = parse_closed_type();
    if (!type.is_valid()) {
      return ast::StmtIdx::invalid();
    }
  }
  const ast::PatternIdx pattern = parse_pattern();
  if (!pattern.is_valid()) {
    return ast::StmtIdx::invalid();
  }
  if (!type_first && match(K::Colon)) {
    type = parse_closed_type();
    if (!type.is_valid()) {
      return ast::StmtIdx::invalid();
    }
  }
  if (!match(K::ColonEq) && !match(K::Eq)) {
    expect(K::ColonEq, "`:=`");
    return ast::StmtIdx::invalid();
  }
  const ast::ExprIdx init = parse_expr();
  if (!init.is_valid()) {
    return ast::StmtIdx::invalid();
  }
  ast::StmtNode node;
  node.kind = ast::StmtKind::Decl;
  node.span = span_from(mark);
  node.payload.set(ast::StmtDecl{
      .pattern = pattern,
      .type = type,
      .init = init,
      .is_const = false,
  });
  return ast_.stmts.push_back(node);
}

std::optional<ast::StmtIdx> Parser::parse_spelled_return(usize mark) {
  using K = lexer::TokenKind;
  const lexer::Token start = peek();
  if (start.kind != K::Ident ||
      bytes_.substr(start.span.offset, start.span.length) != "return") {
    return std::nullopt;
  }
  switch (peek_kind(1)) {
    case K::Integer:
    case K::Float:
    case K::String:
    case K::Char:
    case K::True:
    case K::False:
    case K::Ident:
    case K::If:
    case K::Match:
    case K::Loop:
    case K::While:
    case K::For:
    case K::Ret:
    case K::Unsafe: break;
    default: return std::nullopt;
  }
  const u32 index = bag_.emit<i18n::Key::ParserReturnSpelling>(
      DiagCode::Spelling, start.span);
  (void)index;
  advance();  // `return`
  const ast::ExprIdx value = parse_expr();
  if (!value.is_valid()) {
    return ast::StmtIdx::invalid();
  }
  ast::ExprNode ret_node;
  ret_node.kind = ast::ExprKind::Return;
  ret_node.span = span_from(mark);
  ret_node.payload.set(ast::ExprReturn{
      .value = value,
  });
  const ast::ExprIdx ret_expr = ast_.exprs.push_back(ret_node);
  ast::StmtNode node;
  node.kind = ast::StmtKind::Expr;
  node.span = span_from(mark);
  node.payload.set(ast::StmtExpr{
      .value = ret_expr,
  });
  return ast_.stmts.push_back(node);
}

// A block-scoped `use`: the item form without the `pub` no block
// binding can carry. The names it imports bind from this statement to
// the end of the enclosing block (docs/spec/modules.md).
ast::StmtIdx Parser::parse_use_stmt(usize mark) {
  if (!expect(lexer::TokenKind::Use, "use")) {
    return ast::StmtIdx::invalid();
  }
  ast::PathIdx path = parse_path();
  if (!path.is_valid()) {
    return ast::StmtIdx::invalid();
  }
  ast::ItemUse payload{
      .path = path,
      .has_alias = false,
      .alias = ast::Ident{},
  };
  if (match(lexer::TokenKind::As)) {
    base::Result<ast::Ident, diag::Reported> alias = parse_ident("alias");
    if (alias.is_err()) {
      return ast::StmtIdx::invalid();
    }
    payload.has_alias = true;
    payload.alias = std::move(alias).unwrap();
  }
  // The separator is the block's to enforce, the way every other
  // statement's is: parse_block reads it after the statement returns.
  ast::StmtNode node;
  node.kind = ast::StmtKind::Use;
  node.span = span_from(mark);
  node.payload.set(payload);
  return ast_.stmts.push_back(node);
}

ast::StmtIdx Parser::parse_stmt() {
  if (ast_.exhausted()) {
    return ast::StmtIdx::invalid();
  }
  const usize mark = pos_;
  if (peek_kind() == lexer::TokenKind::Use) {
    return parse_use_stmt(mark);
  }
  // `pub` and the item attributes mark module items; a use in a block
  // binds locally, and neither has a block form. The use parses without
  // them, so the report is the spelling and the block still reads.
  if (peek_kind() == lexer::TokenKind::Pub &&
      peek_kind(1) == lexer::TokenKind::Use) {
    const u32 index = bag_.emit<i18n::Key::ParserPubOnBlockUse>(
        DiagCode::Spelling, peek().span);
    (void)index;
    advance();
    return parse_use_stmt(mark);
  }
  if (peek_kind() == lexer::TokenKind::Hash) {
    const Attributes attributes = parse_attribute_list();
    const u32 index = bag_.emit<i18n::Key::ParserAttributeOnBlockUse>(
        DiagCode::UnknownAttribute, peek().span);
    (void)index;
    (void)attributes;
    if (peek_kind() == lexer::TokenKind::Use) {
      return parse_use_stmt(mark);
    }
  }
  // A line spelled like a neighboring language's construct is parsed as
  // the construct it meant, so the report is the spelling and not a
  // cascade.
  if (const std::optional<ast::StmtIdx> spelled =
          parse_spelled_declaration(mark)) {
    return *spelled;
  }
  if (const std::optional<ast::StmtIdx> spelled = parse_spelled_return(mark)) {
    return *spelled;
  }
  // Control-flow heads own their `:=` (if-let/while-let conditions);
  // scanning for a declaration lead would misread them as patterns, and
  // the scan would walk the construct only for the answer to be dropped.
  StmtLead lead = StmtLead::None;
  switch (peek_kind()) {
    case lexer::TokenKind::If:
    case lexer::TokenKind::While:
    case lexer::TokenKind::Loop:
    case lexer::TokenKind::Match:
    case lexer::TokenKind::For: break;
    default: lead = scan_lead(); break;
  }
  if (lead == StmtLead::Decl) {
    // `comp` never declares a value. Parse the line as the
    // const declaration it should have been, so the report is the
    // spelling and not a cascade. A `comp` the `:=` does not follow
    // (`comp := 3`) is a variable of its own, and the declaration
    // below reads it as one.
    const lexer::Token comp_token = peek();
    const bool comp_decl =
        at_word("comp") && peek_kind(1) != lexer::TokenKind::ColonEq;
    if (comp_decl) {
      match_word("comp");
      const u32 index = bag_.emit<i18n::Key::ParserCompDeclarationSpelling>(
          DiagCode::Spelling, comp_token.span);
      (void)index;
    }
    const bool is_const = match(lexer::TokenKind::Const) || comp_decl;
    const ast::PatternIdx pattern = parse_pattern();
    if (!pattern.is_valid()) {
      return ast::StmtIdx::invalid();
    }
    mark_binding_context(ast_, pattern);
    ast::TypeIdx type = ast::TypeIdx::invalid();
    if (match(lexer::TokenKind::Colon)) {
      type = parse_closed_type();
      if (!type.is_valid()) {
        return ast::StmtIdx::invalid();
      }
    }
    if (!expect(lexer::TokenKind::ColonEq, "`:=`")) {
      return ast::StmtIdx::invalid();
    }
    const ast::ExprIdx init = parse_expr();
    if (!init.is_valid()) {
      return ast::StmtIdx::invalid();
    }
    ast::StmtNode node;
    node.kind = ast::StmtKind::Decl;
    node.span = span_from(mark);
    node.payload.set(ast::StmtDecl{
        .pattern = pattern,
        .type = type,
        .init = init,
        .is_const = is_const,
    });
    return ast_.stmts.push_back(node);
  }
  if (lead == StmtLead::Reassign) {
    ast::ExprIdx place = parse_expr();
    if (!place.is_valid()) {
      return ast::StmtIdx::invalid();
    }
    ast::BinaryOp op = ast::BinaryOp::Add;
    bool compound = false;
    if (match(lexer::TokenKind::Eq)) {
      compound = false;
    } else if (is_compound_assign(peek_kind())) {
      op = compound_op(peek_kind());
      compound = true;
      advance();
    } else {
      expect(lexer::TokenKind::Eq, "`=`");
      return ast::StmtIdx::invalid();
    }
    ast::ExprIdx value = parse_expr();
    if (!value.is_valid()) {
      return ast::StmtIdx::invalid();
    }
    ast::StmtNode node;
    node.kind = ast::StmtKind::Reassign;
    node.span = span_from(mark);
    node.payload.set(ast::StmtReassign{
        .place = place,
        .compound = compound,
        .op = op,
        .value = value,
    });
    return ast_.stmts.push_back(node);
  }
  ast::ExprIdx value = parse_expr();
  if (!value.is_valid()) {
    return ast::StmtIdx::invalid();
  }
  ast::StmtNode node;
  node.kind = ast::StmtKind::Expr;
  node.span = span_from(mark);
  node.payload.set(ast::StmtExpr{
      .value = value,
  });
  return ast_.stmts.push_back(node);
}

}  // namespace parser
