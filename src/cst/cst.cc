// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cst/cst.h"

#include <string_view>
#include <utility>
#include <vector>

#include "base/nesting.h"
#include "cst/lex.h"
#include "fpag/base/numeric.h"
#include "lexer/lexer.h"
#include "lexer/token.h"

namespace cst {

namespace {

bool is_opener(lexer::TokenKind kind) {
  return kind == lexer::TokenKind::LParen ||
         kind == lexer::TokenKind::LBracket || kind == lexer::TokenKind::LBrace;
}

bool is_closer(lexer::TokenKind kind) {
  return kind == lexer::TokenKind::RParen ||
         kind == lexer::TokenKind::RBracket || kind == lexer::TokenKind::RBrace;
}

lexer::TokenKind matching_closer(lexer::TokenKind opener) {
  switch (opener) {
    case lexer::TokenKind::LParen: return lexer::TokenKind::RParen;
    case lexer::TokenKind::LBracket: return lexer::TokenKind::RBracket;
    case lexer::TokenKind::LBrace: return lexer::TokenKind::RBrace;
    default: return lexer::TokenKind::Eof;
  }
}

GroupRole group_role_of(lexer::TokenKind opener) {
  switch (opener) {
    case lexer::TokenKind::LParen: return GroupRole::Paren;
    case lexer::TokenKind::LBracket: return GroupRole::Bracket;
    default: return GroupRole::Brace;
  }
}

lexer::TokenKind closer_of_group(const Node& group) {
  switch (group.group_role) {
    case GroupRole::Paren: return lexer::TokenKind::RParen;
    case GroupRole::Bracket: return lexer::TokenKind::RBracket;
    case GroupRole::Brace: return lexer::TokenKind::RBrace;
  }
  return lexer::TokenKind::Eof;
}

// Whether a token ends the header that a following brace belongs to.
bool forces_block_brace(lexer::TokenKind kind) {
  switch (kind) {
    case lexer::TokenKind::Arrow:
    case lexer::TokenKind::FatArrow:
    case lexer::TokenKind::Eq:
    case lexer::TokenKind::ColonEq:
    case lexer::TokenKind::PlusEq:
    case lexer::TokenKind::MinusEq:
    case lexer::TokenKind::StarEq:
    case lexer::TokenKind::SlashEq:
    case lexer::TokenKind::PercentEq:
    case lexer::TokenKind::StarStarEq:
    case lexer::TokenKind::AmpEq:
    case lexer::TokenKind::PipeEq:
    case lexer::TokenKind::CaretEq:
    case lexer::TokenKind::LessLessEq:
    case lexer::TokenKind::GreaterGreaterEq:
    case lexer::TokenKind::Ret:
    case lexer::TokenKind::As:
    case lexer::TokenKind::In:
    case lexer::TokenKind::Comma:
    case lexer::TokenKind::Colon: return true;
    default: return false;
  }
}

// The header in front of a brace: the run of siblings since the last
// separator, flat because every nested delimiter is already a node of its
// own. The summary catches up with the siblings that landed since the
// previous brace, so a run is read once instead of once per brace.
// The contextual item markers (`spec`, `intrinsic`, `comp`) are
// identifiers, so a header that wants to name the construct its brace
// opens reads them by spelling against the source.
class Header {
 public:
  Header() = default;
  explicit Header(std::string_view source) : source_(source) {}

  [[gnu::always_inline]] void add(const Node& node) {
    if (node.kind == NodeKind::Comment) {
      return;
    }
    if (node.kind == NodeKind::Token &&
        node.token == lexer::TokenKind::Semicolon) {
      // An attribute is not a statement, so the newline that lexes as a
      // semicolon right after one does not close the attribute's place in
      // the header: `#[when(testing)]` and the brace of its group may sit
      // on different lines, and the brace still belongs to the group.
      const bool after_attribute = last_group_is_attribute_;
      *this = Header(source_);
      last_group_is_attribute_ = after_attribute;
      return;
    }
    has_any_ = true;
    last_group_is_attribute_ = false;
    if (node.kind == NodeKind::Group) {
      const lexer::TokenKind closer = closer_of_group(node);
      // Only a bracket that closes an attribute (`#[...]`) opens a
      // conditional group. Any other bracket before a brace is part of
      // a type, an index, or a match subject.
      last_group_is_attribute_ = closer == lexer::TokenKind::RBracket &&
                                 last_ == lexer::TokenKind::Hash;
      // A group that closes a construct retires that construct's
      // keyword: the construct is complete, so its flag must not
      // color the next brace in the sequence. Parens and brackets
      // belong to whatever construct they sit in (a parameter list, a
      // match subject) and settle nothing; a brace closes exactly the
      // construct it was put there to close. A block- or expr-block
      // group carries no keyword of its own: it may be a control
      // construct's body, but equally an if condition's struct pattern,
      // so the control flag keeps the frame's lifetime and is not
      // cleared here.
      switch (node.brace_role) {
        case BraceRole::MatchBody: has_match_ = false; break;
        case BraceRole::StructBody: has_struct_ = false; break;
        case BraceRole::EnumBody: has_enum_ = false; break;
        case BraceRole::ImplBody: has_impl_ = false; break;
        case BraceRole::SpecBody: has_spec_ = false; break;
        case BraceRole::ExternBody: has_extern_ = false; break;
        case BraceRole::FnBody: has_fn_ = false; break;
        default: break;
      }
      last_ = closer;
      has_read_ = true;
      return;
    }
    last_group_is_attribute_ = false;
    last_ = node.token;
    last_word_ = {};
    has_read_ = node.token != lexer::TokenKind::Error;
    if (node.token == lexer::TokenKind::Ident) {
      last_word_ = source_.substr(node.offset, node.length);
    }
    switch (node.token) {
      case lexer::TokenKind::Match: has_match_ = true; break;
      case lexer::TokenKind::Struct: has_struct_ = true; break;
      case lexer::TokenKind::Enum: has_enum_ = true; break;
      case lexer::TokenKind::Impl: has_impl_ = true; break;
      case lexer::TokenKind::Extern: has_extern_ = true; break;
      case lexer::TokenKind::Fn: has_fn_ = true; break;
      case lexer::TokenKind::Ident:
        if (last_word_ == "spec") {
          has_spec_ = true;
        } else if (last_word_ == "intrinsic") {
          has_fn_ = true;
        } else if (last_word_ == "comp") {
          has_control_ = true;
        }
        break;
      case lexer::TokenKind::If:
      case lexer::TokenKind::Else:
      case lexer::TokenKind::While:
      case lexer::TokenKind::For:
      case lexer::TokenKind::Loop:
      case lexer::TokenKind::Unsafe: has_control_ = true; break;
      default: break;
    }
  }

  BraceRole brace_role() const {
    // A brace right after an attribute (`#[when(...)] { ... }`) closes
    // a conditional group of items, laid out like an impl body. Any
    // other bracket before a brace is a type, an index, or a match
    // subject and does not make the brace a group.
    if (last_group_is_attribute_) {
      return BraceRole::GroupBody;
    }
    if (has_match_) {
      return BraceRole::MatchBody;
    }
    if (has_struct_) {
      return BraceRole::StructBody;
    }
    if (has_enum_) {
      return BraceRole::EnumBody;
    }
    if (has_impl_) {
      return BraceRole::ImplBody;
    }
    if (has_spec_) {
      return BraceRole::SpecBody;
    }
    if (has_extern_) {
      return BraceRole::ExternBody;
    }
    if (has_fn_) {
      return BraceRole::FnBody;
    }
    // A brace the unsafe or comp keyword opens is the expression the
    // keyword owns, however deeply the line around it is spelled.
    if (last_ == lexer::TokenKind::Unsafe ||
        (last_ == lexer::TokenKind::Ident && last_word_ == "comp")) {
      return BraceRole::ExprBlock;
    }
    if (has_control_) {
      return BraceRole::Block;
    }
    if (!has_any_) {
      return BraceRole::Block;
    }
    if (!has_read_) {
      return BraceRole::Block;
    }
    if (forces_block_brace(last_)) {
      return BraceRole::Block;
    }
    // The printer writes a semicolon after a run the lexer does not end
    // a statement after, and the written one makes the next pass read
    // the brace that follows as a block: classify it as one here, so
    // both passes read the same bytes the same way. A closing
    // greater-than is the exception (a turbofish's struct literal stays
    // a literal, and only a spelled semicolon is kept there).
    if (last_ != lexer::TokenKind::Greater &&
        last_ != lexer::TokenKind::GreaterGreater &&
        !lexer::inserts_semi(last_)) {
      return BraceRole::Block;
    }
    return BraceRole::Literal;
  }

 private:
  bool has_match_ = false;
  bool has_struct_ = false;
  bool has_enum_ = false;
  bool has_impl_ = false;
  bool has_spec_ = false;
  bool has_extern_ = false;
  bool has_fn_ = false;
  bool has_control_ = false;
  bool has_any_ = false;
  // Whether the header holds anything the layout itself wrote down: a
  // real token or a closed delimiter. A header of nothing but unread
  // bytes classifies as a block, because whether a separator stood in
  // front of it is exactly what the layout cannot promise to carry
  // into the next pass.
  bool has_read_ = false;
  bool last_group_is_attribute_ = false;
  lexer::TokenKind last_ = lexer::TokenKind::Eof;
  // The spelling when `last_` is an identifier, empty otherwise: the
  // contextual markers a header classifies by.
  std::string_view last_word_;
  std::string_view source_;
};

// One open sequence: its header summary and how many of its siblings that
// summary has read. A frame reads as the empty summary only through Frame{},
// which the sequence opening it applies before it pushes anything.
struct Frame {
  Header header;
  usize absorbed;
};

// Builds the delimiter tree. Each opener is consumed with its matching
// closer; an unclosed opener yields a group without a closer and a stray
// closer is kept as a leaf, so both halves of an imbalance survive.
class Builder {
 public:
  Builder(const std::vector<Lexeme>& lexemes, std::string_view source)
      : lexemes_(lexemes), source_(source) {}

  Node build() {
    pos_ = 0;
    depth_ = 0;
    return build_sequence(lexer::TokenKind::Eof);
  }

 private:
  Node leaf(const Lexeme& lexeme) {
    Node node;
    node.kind = NodeKind::Token;
    node.token = lexeme.token;
    node.offset = lexeme.offset;
    node.length = lexeme.length;
    node.synthetic_semi = lexeme.synthetic_semi;
    node.newlines_before = lexeme.newlines_before;
    return node;
  }

  Node build_sequence(lexer::TokenKind expected_closer) {
    Frame& frame = frames_[depth_];
    frame = Frame{Header(source_), 0};
    Node sequence;
    sequence.kind = NodeKind::Sequence;
    while (pos_ < lexemes_.size()) {
      const Lexeme& lexeme = lexemes_[pos_];
      if (lexeme.kind == Lexeme::Kind::End) {
        break;
      }
      if (lexeme.kind == Lexeme::Kind::Comment) {
        Node comment;
        comment.kind = NodeKind::Comment;
        comment.comment = lexeme.comment;
        comment.offset = lexeme.offset;
        comment.length = lexeme.length;
        comment.newlines_before = lexeme.newlines_before;
        sequence.kids.push_back(std::move(comment));
        ++pos_;
        continue;
      }
      if (is_opener(lexeme.token)) {
        if (lexeme.token == lexer::TokenKind::LBrace) {
          catch_up(frame, sequence.kids);
        }
        Node group = build_group(lexeme, frame.header);
        sequence.kids.push_back(std::move(group));
        continue;
      }
      if (is_closer(lexeme.token)) {
        if (lexeme.token == expected_closer) {
          break;
        }
        Node stray = leaf(lexeme);
        sequence.kids.push_back(std::move(stray));
        ++pos_;
        continue;
      }
      Node node = leaf(lexeme);
      sequence.kids.push_back(std::move(node));
      ++pos_;
    }
    return sequence;
  }

  // Folds the siblings appended since the last brace into the summary the
  // next brace reads.
  static void catch_up(Frame& frame, const std::vector<Node>& kids) {
    for (; frame.absorbed < kids.size(); ++frame.absorbed) {
      frame.header.add(kids[frame.absorbed]);
    }
  }

  Node build_group(const Lexeme& opener, const Header& header) {
    if (depth_ >= base::MAX_NESTING) {
      // Out of budget: keep the opener as a leaf and let the rest read as
      // siblings rather than descend further.
      ++pos_;
      return leaf(opener);
    }
    Node group;
    group.kind = NodeKind::Group;
    group.group_role = group_role_of(opener.token);
    group.brace_role = group.group_role == GroupRole::Brace
                           ? header.brace_role()
                           : BraceRole::Literal;
    group.offset = opener.offset;
    group.length = opener.length;
    group.newlines_before = opener.newlines_before;
    ++pos_;
    ++depth_;
    group.kids.push_back(build_sequence(matching_closer(opener.token)));
    --depth_;
    if (pos_ < lexemes_.size() && lexemes_[pos_].kind == Lexeme::Kind::Token &&
        lexemes_[pos_].token == matching_closer(opener.token)) {
      group.has_closer = true;
      group.length =
          lexemes_[pos_].offset + lexemes_[pos_].length - group.offset;
      ++pos_;
    } else {
      group.has_closer = false;
    }
    return group;
  }

  const std::vector<Lexeme>& lexemes_;
  // One frame per open sequence; the depth budget bounds the stack. The
  // array stays unset so a shallow parse does not zero the depth it never
  // opens.
  Frame frames_[base::MAX_NESTING + 1];
  std::string_view source_;
  usize pos_ = 0;
  u32 depth_ = 0;
};

}  // namespace

Node build_cst(const std::vector<Lexeme>& lexemes, std::string_view source) {
  Builder builder(lexemes, source);
  return builder.build();
}

}  // namespace cst
