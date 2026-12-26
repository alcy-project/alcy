// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include "diag/span.h"
#include "fpag/base/numeric.h"

namespace lexer {

// Token kinds, frozen with docs/spec/keywords.md. Additions require a
// specification update. Reserved words lex as distinct kinds so the
// parser can reject them with guidance instead of mistaking them for
// identifiers.
enum class TokenKind : u8 {
  // Declarations.
  Fn,
  Struct,
  Enum,
  Impl,
  Static,
  Pub,
  Const,
  Mut,
  Use,

  // Control flow.
  If,
  Else,
  Loop,
  While,
  Break,
  Continue,
  Ret,
  Match,

  // Paths and casts.
  Package,
  Self,
  SelfType,
  As,

  // Reserved words (parsed, rejected with guidance), plus the
  // positional keywords the parser reads in the position that gives
  // them meaning: `for` in `impl` headers and loop position, `in`
  // between a `for` pattern and its head. The primitive type spellings
  // and the item markers `comp`, `spec`, `intrinsic`, and `asm` are
  // contextual, not keywords: they lex as identifiers, and the parser
  // reads them by spelling where their position asks for one (see
  // primitives.h).
  Async,
  Await,
  Union,
  Register,
  Extern,
  Unsafe,
  For,
  In,
  Where,
  Dyn,

  // Literals.
  Integer,
  Float,
  String,
  Char,
  True,
  False,

  // Operators.
  Plus,
  Minus,
  Star,
  Slash,
  Percent,
  StarStar,
  Amp,
  Pipe,
  Caret,
  Tilde,
  LessLess,
  GreaterGreater,
  PlusEq,
  MinusEq,
  StarEq,
  SlashEq,
  PercentEq,
  StarStarEq,
  AmpEq,
  PipeEq,
  CaretEq,
  LessLessEq,
  GreaterGreaterEq,
  ColonEq,
  Eq,
  EqEq,
  Bang,
  AmpAmp,
  PipePipe,
  BangEq,
  Greater,
  Less,
  GreaterEq,
  LessEq,
  Arrow,
  FatArrow,
  Colon,
  ColonColon,
  Comma,
  Dot,
  DotDot,
  DotDotEq,
  DotDotLess,

  // Delimiters.
  LParen,
  RParen,
  LBrace,
  RBrace,
  LBracket,
  RBracket,
  Question,
  Semicolon,
  Hash,        // `#[attribute(...)]`; the known attribute is `when`.
  Underscore,  // Wildcard patterns and explicit discards.

  // Identifiers.
  Ident,

  // Special.
  DocComment,
  Error,
  Eof,
};

// A lexical token. Literal spellings live in the source text and are
// re-read from the SourceManager on demand, so tokens stay small and
// POD-like.
struct Token {
  TokenKind kind = TokenKind::Eof;
  diag::Span span;
};

}  // namespace lexer
