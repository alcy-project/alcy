// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "base/nesting.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "i18n/messages.h"
#include "lexer/token.h"
#include "parser/diag_code.h"
#include "parser/parser.h"

namespace parser {

ast::TypeIdx Parser::parse_func_type_body(usize mark,
                                          ast::FnConvention convention) {
  const lexer::TokenKind fn = lexer::TokenKind::Fn;
  if (!expect(fn, "`fn`")) {
    return ast::TypeIdx::invalid();
  }
  if (!expect(lexer::TokenKind::LParen, "`(`")) {
    return ast::TypeIdx::invalid();
  }
  std::vector<ast::TypeIdx> params;
  if (!check(lexer::TokenKind::RParen) && !at_end()) {
    while (true) {
      ast::TypeIdx param = parse_type();
      if (!param.is_valid()) {
        return ast::TypeIdx::invalid();
      }
      params.push_back(param);
      if (!match(lexer::TokenKind::Comma)) {
        break;
      }
    }
  }
  if (!expect(lexer::TokenKind::RParen, "`)`")) {
    return ast::TypeIdx::invalid();
  }
  if (!expect(lexer::TokenKind::Arrow, "`->`")) {
    return ast::TypeIdx::invalid();
  }
  ast::TypeIdx ret = parse_type();
  if (!ret.is_valid()) {
    return ast::TypeIdx::invalid();
  }
  ast::TypeNode node;
  node.kind = ast::TypeKind::OwnFunc;
  node.span = span_from(mark);
  node.payload.set(ast::TypeFunc{
      .params = ast::copy_to_arena(ast_.spans, params),
      .ret = ret,
      .convention = convention,
  });
  return ast_.types.push_back(node);
}

ast::TypeIdx Parser::parse_type_arg() {
  const usize mark = pos_;
  const bool signed_integer =
      peek_kind() == lexer::TokenKind::Minus && pos_ + 1 < tokens_.size() &&
      tokens_[pos_ + 1].kind == lexer::TokenKind::Integer;
  if (peek_kind() == lexer::TokenKind::Integer || signed_integer) {
    if (signed_integer) {
      advance();
    }
    const diag::Span span = peek().span;
    const ast::LiteralIdx value = ast_.literals.push_back(
        ast::Literal{.kind = ast::LiteralKind::Integer,
                     .span = span,
                     .spelling = bytes_.substr(span.offset, span.length),
                     .is_negative = signed_integer});
    advance();
    ast::TypeNode node;
    node.kind = ast::TypeKind::Value;
    node.span = span_from(mark);
    node.payload.set(ast::TypeValue{.literal = value});
    return ast_.types.push_back(node);
  }
  return parse_type();
}

ast::TypeIdx Parser::parse_type() {
  if (ast_.exhausted()) {
    return ast::TypeIdx::invalid();
  }
  if (nesting_exhausted(nesting_, reported_too_deep_, peek().span, bag_)) {
    return ast::TypeIdx::invalid();
  }
  const base::NestingScope scope(nesting_);
  const usize mark = pos_;
  switch (peek_kind()) {
    using T = lexer::TokenKind;
    case T::Extern: {
      // `extern "C" fn(params) -> ret`: a C ABI function pointer.
      advance();
      if (!check(T::String)) {
        const u32 index = bag_.emit<i18n::Key::ParserExternNeedsConvention>(
            DiagCode::UnexpectedToken, peek().span);
        (void)index;
        return ast::TypeIdx::invalid();
      }
      const diag::Span convention_span = peek().span;
      const std::string_view raw =
          bytes_.substr(convention_span.offset, convention_span.length);
      advance();
      if (raw != "\"C\"") {
        const u32 index = bag_.emit<i18n::Key::ParserExternConvention>(
            DiagCode::UnexpectedToken, convention_span);
        (void)index;
        return ast::TypeIdx::invalid();
      }
      if (!check(T::Fn)) {
        const u32 index = bag_.emit<i18n::Key::ParserExternConvention>(
            DiagCode::UnexpectedToken, peek().span);
        (void)index;
        return ast::TypeIdx::invalid();
      }
      return parse_func_type_body(mark, ast::FnConvention::C);
    }
    case T::Fn: {
      // `fn(params) -> ret`: an owning function type. The parameter
      // list mirrors the structural spelling's, including the empty
      // and one-parameter forms.
      return parse_func_type_body(mark, ast::FnConvention::Alcy);
    }
    case T::LParen: {
      advance();
      if (match(T::RParen)) {
        if (match(T::Arrow)) {
          // `() -> R`: a function type with no parameters.
          ast::TypeIdx ret = parse_type();
          if (!ret.is_valid()) {
            return ast::TypeIdx::invalid();
          }
          ast::TypeNode node;
          node.kind = ast::TypeKind::Func;
          node.span = span_from(mark);
          node.payload.set(ast::TypeFunc{
              .params = {},
              .ret = ret,
          });
          return ast_.types.push_back(node);
        }
        ast::TypeNode node;
        node.kind = ast::TypeKind::Unit;
        node.span = span_from(mark);
        return ast_.types.push_back(node);
      }
      ast::TypeIdx first = parse_type();
      if (!first.is_valid()) {
        return ast::TypeIdx::invalid();
      }
      std::vector<ast::TypeIdx> elements;
      elements.push_back(first);
      // The comma is what makes the parens a type of their own: `(A)`
      // is `A`, and `(A,)` is the one-element tuple the value syntax
      // can spell.
      const bool saw_comma = match(T::Comma);
      if (saw_comma) {
        while (!check(T::RParen) && !at_end()) {
          ast::TypeIdx element = parse_type();
          if (!element.is_valid()) {
            return ast::TypeIdx::invalid();
          }
          elements.push_back(element);
          if (!match(T::Comma)) {
            break;
          }
        }
      }
      if (!expect(T::RParen, "`)`")) {
        return ast::TypeIdx::invalid();
      }
      if (match(T::Arrow)) {
        // `(A, B) -> R`: a structural function type. A single
        // type in parens reads as one parameter, so `(A) -> R`
        // is a function type while a bare `(A)` stays `A`.
        ast::TypeIdx ret = parse_type();
        if (!ret.is_valid()) {
          return ast::TypeIdx::invalid();
        }
        ast::TypeNode node;
        node.kind = ast::TypeKind::Func;
        node.span = span_from(mark);
        node.payload.set(ast::TypeFunc{
            .params = ast::copy_to_arena(ast_.spans, elements),
            .ret = ret,
        });
        return ast_.types.push_back(node);
      }
      if (!saw_comma) {
        return first;
      }
      ast::TypeNode node;
      node.kind = ast::TypeKind::Tuple;
      node.span = span_from(mark);
      node.payload.set(ast::TypeTuple{
          .elements = ast::copy_to_arena(ast_.spans, elements),
      });
      return ast_.types.push_back(node);
    }
    case T::Bang: {
      advance();
      ast::TypeNode node;
      node.kind = ast::TypeKind::Never;
      node.span = span_from(mark);
      return ast_.types.push_back(node);
    }
    case T::Amp: {
      advance();
      const bool is_mut = match(T::Mut);
      ast::TypeIdx inner = parse_type();
      if (!inner.is_valid()) {
        return ast::TypeIdx::invalid();
      }
      ast::TypeNode node;
      node.kind = ast::TypeKind::Ref;
      node.span = span_from(mark);
      node.payload.set(ast::TypeRef{
          .is_mut = is_mut,
          .inner = inner,
      });
      return ast_.types.push_back(node);
    }
    case T::Star:
    case T::StarStar: {
      const bool paired = peek_kind() == T::StarStar;
      advance();
      // `**T` lexes as the power token; a type position has no power,
      // so the pair is two raw pointers. The outer star is shared and
      // a `mut` after the pair binds to the inner one, which is what
      // `*(*mut T)` would say spelled out.
      const bool is_mut = !paired && match(T::Mut);
      const bool inner_is_mut = paired && match(T::Mut);
      ast::TypeIdx inner = parse_type();
      if (!inner.is_valid()) {
        return ast::TypeIdx::invalid();
      }
      if (paired) {
        ast::TypeNode middle;
        middle.kind = ast::TypeKind::RawPtr;
        middle.span = span_from(mark);
        middle.payload.set(ast::TypeRawPtr{
            .is_mut = inner_is_mut,
            .inner = inner,
        });
        inner = ast_.types.push_back(middle);
      }
      ast::TypeNode node;
      node.kind = ast::TypeKind::RawPtr;
      node.span = span_from(mark);
      node.payload.set(ast::TypeRawPtr{
          .is_mut = is_mut,
          .inner = inner,
      });
      return ast_.types.push_back(node);
    }
    case T::Str: {
      advance();
      ast::TypeNode node;
      node.kind = ast::TypeKind::Str;
      node.span = span_from(mark);
      return ast_.types.push_back(node);
    }
    case T::LBracket: {
      advance();
      ast::TypeIdx element = parse_type();
      if (!element.is_valid()) {
        return ast::TypeIdx::invalid();
      }
      if (peek_kind() == T::RBracket) {
        // No `; count`: an unsized slice, valid only behind a
        // reference. The analyzer rejects a bare `[T]`.
        advance();
        ast::TypeNode node;
        node.kind = ast::TypeKind::Slice;
        node.span = span_from(mark);
        node.payload.set(ast::TypeSlice{.element = element});
        return ast_.types.push_back(node);
      }
      if (!expect(T::Semicolon, "`;`")) {
        return ast::TypeIdx::invalid();
      }
      // The length is a literal or a path to a `const` integer value
      // ; the analyzer resolves the path.
      u64 count = 0;
      ast::PathIdx length_path = ast::PathIdx::invalid();
      if (peek_kind() == T::Integer) {
        if (!parse_decimal_u64(&count)) {
          return ast::TypeIdx::invalid();
        }
        advance();
      } else {
        length_path = parse_path();
        if (!length_path.is_valid()) {
          return ast::TypeIdx::invalid();
        }
      }
      if (!expect(T::RBracket, "`]`")) {
        return ast::TypeIdx::invalid();
      }
      ast::TypeNode node;
      node.kind = ast::TypeKind::Array;
      node.span = span_from(mark);
      node.payload.set(ast::TypeArray{
          .element = element,
          .count = count,
          .length_path = length_path,
      });
      return ast_.types.push_back(node);
    }
    case T::I8:
    case T::I16:
    case T::I32:
    case T::I64:
    case T::I128:
    case T::Isize:
    case T::U8:
    case T::U16:
    case T::U32:
    case T::U64:
    case T::U128:
    case T::Usize:
    case T::F32:
    case T::F64:
    case T::Bool:
    case T::CharType:
    case T::RuneType: {
      const T kind = peek_kind();
      advance();
      ast::TypeNode node;
      node.kind = ast::TypeKind::Primitive;
      node.span = span_from(mark);

      using P = ast::PrimitiveKind;
      P type_kind = P::I8;
      switch (kind) {
        case T::I8: type_kind = P::I8; break;
        case T::I16: type_kind = P::I16; break;
        case T::I32: type_kind = P::I32; break;
        case T::I64: type_kind = P::I64; break;
        case T::I128: type_kind = P::I128; break;
        case T::Isize: type_kind = P::Isize; break;
        case T::U8: type_kind = P::U8; break;
        case T::U16: type_kind = P::U16; break;
        case T::U32: type_kind = P::U32; break;
        case T::U64: type_kind = P::U64; break;
        case T::U128: type_kind = P::U128; break;
        case T::Usize: type_kind = P::Usize; break;
        case T::F32: type_kind = P::F32; break;
        case T::F64: type_kind = P::F64; break;
        case T::CharType: type_kind = P::Char; break;
        case T::RuneType: type_kind = P::Rune; break;
        default: type_kind = P::Bool; break;
      }
      node.payload.set(ast::TypePrimitive{
          .primitive = type_kind,
      });
      return ast_.types.push_back(node);
    }
    default: break;
  }
  ast::PathIdx path = parse_path();
  if (!path.is_valid()) {
    return ast::TypeIdx::invalid();
  }
  ast::TypeNode node;
  node.kind = ast::TypeKind::Path;
  const ast::PathIdx path_idx = path;
  if (match(lexer::TokenKind::Less)) {
    std::vector<ast::TypeIdx> args;
    if (!check(lexer::TokenKind::Greater) &&
        !check(lexer::TokenKind::GreaterGreater) && !at_end()) {
      while (true) {
        ast::TypeIdx arg = parse_type_arg();
        if (!arg.is_valid()) {
          return ast::TypeIdx::invalid();
        }
        args.push_back(arg);
        // A nested generic argument absorbs the `>` that closes the
        // list as part of its own `>>`; `consume_gt` drains the banked
        // one, and a comma after it belongs to the caller.
        if (banked_gt_ > 0) {
          break;
        }
        if (!match(lexer::TokenKind::Comma)) {
          break;
        }
        if (check(lexer::TokenKind::Greater) ||
            check(lexer::TokenKind::GreaterGreater) || at_end()) {
          break;
        }
      }
    }
    if (!consume_gt()) {
      expect(lexer::TokenKind::Greater, "`>`");
      return ast::TypeIdx::invalid();
    }
    node.payload.set(ast::TypePath{
        .path = path_idx,
        .args = ast::copy_to_arena(ast_.spans, args),
    });
  } else {
    node.payload.set(ast::TypePath{
        .path = path_idx,
        .args = {},
    });
  }
  node.span = span_from(mark);
  return ast_.types.push_back(node);
}

ast::TypeIdx Parser::parse_closed_type() {
  ast::TypeIdx type = parse_type();
  if (!type.is_valid()) {
    return ast::TypeIdx::invalid();
  }
  if (banked_gt_ > 0) {
    banked_gt_ = 0;
    expect(lexer::TokenKind::Greater, "`>`");
    return ast::TypeIdx::invalid();
  }
  return type;
}

ast::PatternIdx Parser::parse_pattern() {
  if (ast_.exhausted()) {
    return ast::PatternIdx::invalid();
  }
  return parse_or_pattern();
}

ast::PatternIdx Parser::parse_or_pattern() {
  const usize mark = pos_;
  ast::PatternIdx first = parse_primary_pattern();
  if (!first.is_valid()) {
    return ast::PatternIdx::invalid();
  }
  if (!match(lexer::TokenKind::Pipe)) {
    return first;
  }
  std::vector<ast::PatternIdx> alternatives;
  alternatives.push_back(first);
  while (true) {
    ast::PatternIdx alternative = parse_primary_pattern();
    if (!alternative.is_valid()) {
      return ast::PatternIdx::invalid();
    }
    alternatives.push_back(alternative);
    if (!match(lexer::TokenKind::Pipe)) {
      break;
    }
  }
  ast::PatternNode node;
  node.kind = ast::PatternKind::Or;
  node.span = span_from(mark);
  node.payload.or_pat.alternatives =
      ast::copy_to_arena(ast_.spans, alternatives);
  return ast_.patterns.push_back(node);
}

ast::PatternIdx Parser::parse_primary_pattern() {
  if (nesting_exhausted(nesting_, reported_too_deep_, peek().span, bag_)) {
    return ast::PatternIdx::invalid();
  }
  const base::NestingScope scope(nesting_);
  const usize mark = pos_;
  switch (peek_kind()) {
    case lexer::TokenKind::Underscore: {
      advance();
      ast::PatternNode node;
      node.kind = ast::PatternKind::Wildcard;
      node.span = span_from(mark);
      return ast_.patterns.push_back(node);
    }
    case lexer::TokenKind::Mut: {
      advance();
      // `mut self` receivers spell the name with the module keyword;
      // accept it like an identifier.
      if (peek_kind() == lexer::TokenKind::Self) {
        const diag::Span span = peek().span;
        advance();
        ast::PatternNode node;
        node.kind = ast::PatternKind::MutIdent;
        node.span = span_from(mark);
        node.payload.mut_ident.name = ast::Ident{"self", span};
        return ast_.patterns.push_back(node);
      }
      base::Result<ast::Ident, diag::Reported> name =
          parse_ident("pattern name");
      if (name.is_err()) {
        return ast::PatternIdx::invalid();
      }
      ast::PatternNode node;
      node.kind = ast::PatternKind::MutIdent;
      node.span = span_from(mark);
      node.payload.mut_ident.name = std::move(name).unwrap();
      return ast_.patterns.push_back(node);
    }
    case lexer::TokenKind::Integer:
    case lexer::TokenKind::Float:
    case lexer::TokenKind::String:
    case lexer::TokenKind::Char:
    case lexer::TokenKind::True:
    case lexer::TokenKind::False: {
      ast::LiteralKind kind = ast::LiteralKind::Integer;
      switch (peek_kind()) {
        case lexer::TokenKind::Integer: kind = ast::LiteralKind::Integer; break;
        case lexer::TokenKind::Float: kind = ast::LiteralKind::Float; break;
        case lexer::TokenKind::String: kind = ast::LiteralKind::String; break;
        case lexer::TokenKind::Char: kind = ast::LiteralKind::Char; break;
        default: kind = ast::LiteralKind::Bool; break;
      }
      const diag::Span span = peek().span;
      const ast::LiteralIdx value = ast_.literals.push_back(
          ast::Literal{kind, span, bytes_.substr(span.offset, span.length)});
      advance();
      ast::PatternNode node;
      node.span = span_from(mark);
      const bool inclusive = peek_kind() == lexer::TokenKind::DotDotEq;
      if (inclusive || peek_kind() == lexer::TokenKind::DotDotLess) {
        advance();
        if (peek_kind() != lexer::TokenKind::Char &&
            peek_kind() != lexer::TokenKind::Integer) {
          expect(lexer::TokenKind::Char, "a range endpoint");
          return ast::PatternIdx::invalid();
        }
        const lexer::TokenKind end_kind = peek_kind();
        const diag::Span end_span = peek().span;
        const ast::LiteralIdx end = ast_.literals.push_back(ast::Literal{
            end_kind == lexer::TokenKind::Char ? ast::LiteralKind::Char
                                               : ast::LiteralKind::Integer,
            end_span, bytes_.substr(end_span.offset, end_span.length)});
        advance();
        node.kind = ast::PatternKind::Range;
        node.payload.range = ast::PatternRange{
            .start = value, .end = end, .inclusive = inclusive};
        return ast_.patterns.push_back(node);
      }
      node.kind = ast::PatternKind::Literal;
      node.payload.literal.value = value;
      return ast_.patterns.push_back(node);
    }
    case lexer::TokenKind::Minus: {
      advance();
      if (peek_kind() != lexer::TokenKind::Integer &&
          peek_kind() != lexer::TokenKind::Float) {
        expect(lexer::TokenKind::Integer, "number literal");
        return ast::PatternIdx::invalid();
      }
      const bool is_float = peek_kind() == lexer::TokenKind::Float;
      const diag::Span span = peek().span;
      const ast::LiteralIdx value = ast_.literals.push_back(
          ast::Literal{.kind = is_float ? ast::LiteralKind::Float
                                        : ast::LiteralKind::Integer,
                       .span = span,
                       .spelling = bytes_.substr(span.offset, span.length),
                       .is_negative = true});
      advance();
      ast::PatternNode node;
      node.kind = ast::PatternKind::Literal;
      node.span = span_from(mark);
      node.payload.literal.value = value;
      return ast_.patterns.push_back(node);
    }
    case lexer::TokenKind::Amp: {
      advance();
      const bool is_mut = match(lexer::TokenKind::Mut);
      ast::PatternIdx inner = parse_primary_pattern();
      if (!inner.is_valid()) {
        return ast::PatternIdx::invalid();
      }
      ast::PatternNode node;
      node.kind = ast::PatternKind::Ref;
      node.span = span_from(mark);
      node.payload.ref.is_mut = is_mut;
      node.payload.ref.inner = inner;
      return ast_.patterns.push_back(node);
    }
    case lexer::TokenKind::LParen: {
      advance();
      ast::PatternIdx first = parse_pattern();
      if (!first.is_valid()) {
        return ast::PatternIdx::invalid();
      }
      if (!match(lexer::TokenKind::Comma)) {
        if (!expect(lexer::TokenKind::RParen, "`)`")) {
          return ast::PatternIdx::invalid();
        }
        return first;
      }
      std::vector<ast::PatternIdx> elements;
      elements.push_back(first);
      while (!check(lexer::TokenKind::RParen) && !at_end()) {
        ast::PatternIdx element = parse_pattern();
        if (!element.is_valid()) {
          return ast::PatternIdx::invalid();
        }
        elements.push_back(element);
        if (!match(lexer::TokenKind::Comma)) {
          break;
        }
      }
      if (!expect(lexer::TokenKind::RParen, "`)`")) {
        return ast::PatternIdx::invalid();
      }
      ast::PatternNode node;
      node.kind = ast::PatternKind::Tuple;
      node.span = span_from(mark);
      node.payload.tuple.path = ast::PathIdx::invalid();
      node.payload.tuple.elements = ast::copy_to_arena(ast_.spans, elements);
      return ast_.patterns.push_back(node);
    }
    default: break;
  }
  ast::PathIdx path = parse_path();
  if (!path.is_valid()) {
    return ast::PatternIdx::invalid();
  }
  if (match(lexer::TokenKind::LParen)) {
    std::vector<ast::PatternIdx> elements;
    if (!check(lexer::TokenKind::RParen)) {
      while (true) {
        ast::PatternIdx element = parse_pattern();
        if (!element.is_valid()) {
          return ast::PatternIdx::invalid();
        }
        elements.push_back(element);
        if (!match(lexer::TokenKind::Comma)) {
          break;
        }
        if (check(lexer::TokenKind::RParen)) {
          break;
        }
      }
    }
    if (!expect(lexer::TokenKind::RParen, "`)`")) {
      return ast::PatternIdx::invalid();
    }
    ast::PatternNode node;
    node.kind = ast::PatternKind::Tuple;
    node.span = span_from(mark);
    node.payload.tuple.path = path;
    node.payload.tuple.elements = ast::copy_to_arena(ast_.spans, elements);
    return ast_.patterns.push_back(node);
  }
  if (match(lexer::TokenKind::LBrace)) {
    std::vector<ast::FieldPattern> fields;
    while (!check(lexer::TokenKind::RBrace) && !at_end()) {
      base::Result<ast::Ident, diag::Reported> name = parse_ident("field name");
      if (name.is_err()) {
        return ast::PatternIdx::invalid();
      }
      ast::PatternIdx sub = ast::PatternIdx::invalid();
      if (match(lexer::TokenKind::Colon)) {
        sub = parse_pattern();
        if (!sub.is_valid()) {
          return ast::PatternIdx::invalid();
        }
      }
      ast::Ident bound = std::move(name).unwrap();
      if (!sub.is_valid()) {
        // Shorthand `Foo { x }` binds the field to a variable of the
        // same name.
        ast::PatternNode shorthand;
        shorthand.kind = ast::PatternKind::Ident;
        shorthand.span = bound.span;
        shorthand.payload.ident.name = bound;
        sub = ast_.patterns.push_back(shorthand);
      }
      fields.push_back(ast::FieldPattern{bound, sub});
      if (!match(lexer::TokenKind::Comma)) {
        break;
      }
    }
    if (!expect(lexer::TokenKind::RBrace, "`}`")) {
      return ast::PatternIdx::invalid();
    }
    ast::PatternNode node;
    node.kind = ast::PatternKind::Struct;
    node.span = span_from(mark);
    node.payload.strukt.path = path;
    node.payload.strukt.fields = ast::copy_to_arena(ast_.spans, fields);
    return ast_.patterns.push_back(node);
  }
  const std::span<const ast::Ident> segments = ast_.paths[path].segments;
  // A single identifier is a binding, whatever its first letter. A
  // qualified bare path keeps its spelling until resolution decides
  // whether it names a unit variant.
  if (segments.size() == 1) {
    ast::PatternNode node;
    node.kind = ast::PatternKind::Ident;
    node.span = span_from(mark);
    node.payload.ident.name = segments[0];
    return ast_.patterns.push_back(node);
  }
  ast::PatternNode node;
  node.kind = ast::PatternKind::Name;
  node.span = span_from(mark);
  node.payload.name.path = path;
  return ast_.patterns.push_back(node);
}

}  // namespace parser
