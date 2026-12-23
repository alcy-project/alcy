// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cst/cst.h"
#include "cst/lex.h"
#include "fmt/doc.h"
#include "fmt/printer.h"
#include "fmt/token_facts.h"
#include "lexer/token.h"

namespace alcy_fmt {

std::vector<Printer::Chunk> Printer::collect_chunks(const cst::Node& seq,
                                                    cst::BraceRole role) const {
  const bool split_comma = role == cst::BraceRole::StructBody ||
                           role == cst::BraceRole::EnumBody ||
                           role == cst::BraceRole::MatchBody;
  std::vector<const cst::Node*> nodes;
  nodes.reserve(seq.kids.size());
  for (const cst::Node& node : seq.kids) {
    nodes.push_back(&node);
  }
  // Which angle brackets open a generic argument list, computed once for
  // the whole sequence: a comma inside one is an argument separator, and
  // the field walk below must not read it as one of its own. Generic
  // brackets are not groups of their own, so nothing else separates a
  // field's `<` from the commas a body splits on.
  std::vector<u8> generic_flags;
  if (split_comma) {
    generic_flags.assign(nodes.size(), 0);
    token_facts::compute_generic(nodes, generic_flags);
  }
  usize generic_depth = 0;
  std::vector<Chunk> chunks;
  chunks.reserve(seq.kids.size() / 2 + 1);
  Chunk current;
  // The previous lexeme ended a chunk: a comment on the same line as
  // the separator rides the line that separator finished rather than
  // starting one of its own, or the layout would move it on the pass
  // over this layout's own output.
  bool after_separator = false;
  const auto flush = [&]() {
    if (!current.nodes.empty()) {
      chunks.push_back(std::move(current));
      current = Chunk{};
    }
  };
  usize separator_end = 0;
  usize last_token = std::numeric_limits<usize>::max();
  for (usize i = 0; i < nodes.size(); ++i) {
    const cst::Node& node = *nodes[i];
    if (split_comma && node.kind == cst::NodeKind::Token) {
      if (node.token == lexer::TokenKind::Less &&
          (generic_flags[i] & token_facts::NODE_GENERIC) != 0) {
        ++generic_depth;
      } else if (node.token == lexer::TokenKind::Greater &&
                 (generic_flags[i] & token_facts::NODE_GENERIC) != 0) {
        --generic_depth;
      } else if (node.token == lexer::TokenKind::GreaterGreater &&
                 (generic_flags[i] & token_facts::NODE_GENERIC) != 0) {
        generic_depth = generic_depth >= 2 ? generic_depth - 2 : 0;
      }
    }
    // The lexer cannot prove a statement ends after a closing `>`, so it
    // does not insert a semicolon. The parser reads the newline itself,
    // but the chunker has to know the boundary exists: a newline here
    // separates statements (a `>` followed by an operand continues the
    // expression, and the parser glues it back the same way it glued the
    // source, so splitting a token-leading line is safe either way).
    // A group is left alone: a `{` on the next line continues what the
    // `>` closed (a struct literal), and splitting there would only
    // move the line break, not the meaning.
    if (node.newlines_before >= 1 && !current.nodes.empty() &&
        node.kind != cst::NodeKind::Group &&
        last_token != std::numeric_limits<usize>::max() &&
        nodes[last_token]->kind == cst::NodeKind::Token &&
        (nodes[last_token]->token == lexer::TokenKind::Greater ||
         nodes[last_token]->token == lexer::TokenKind::GreaterGreater)) {
      flush();
    }
    if (node.kind == cst::NodeKind::Token &&
        node.token == lexer::TokenKind::Semicolon) {
      // A semicolon with no chunk in front of it ends nothing: the
      // grammar skips a stray one. Keep track of whether the source
      // spelled it: the terminator needs to tell a spelled one from
      // one the lexer inserted at the newline.
      if (!current.nodes.empty()) {
        current.spelled_semi = !node.synthetic_semi;
      }
      flush();
      after_separator = true;
      separator_end = node.offset + node.length;
      continue;
    }
    if (split_comma && node.kind == cst::NodeKind::Token &&
        node.token == lexer::TokenKind::Comma && generic_depth == 0) {
      flush();
      after_separator = true;
      separator_end = node.offset + node.length;
      continue;
    }
    if (node.kind == cst::NodeKind::Comment) {
      const bool same_line = node.newlines_before == 0 &&
                             (!current.nodes.empty() || after_separator);
      if (same_line) {
        if (current.nodes.empty() && !chunks.empty()) {
          chunks.back().nodes.push_back(&node);
          chunks.back().has_riding_gap = true;
          chunks.back().riding_gap_start = separator_end;
        } else {
          current.nodes.push_back(&node);
        }
        if (node.comment == cst::CommentKind::Line) {
          flush();
        }
        after_separator = false;
      } else {
        flush();
        Chunk comment;
        comment.nodes.push_back(&node);
        comment.is_comment = true;
        comment.newlines_before = node.newlines_before;
        chunks.push_back(std::move(comment));
      }
      continue;
    }
    if (current.nodes.empty()) {
      current.newlines_before = node.newlines_before;
    }
    current.nodes.push_back(&node);
    if (node.kind == cst::NodeKind::Token) {
      last_token = i;
    }
    after_separator = false;
  }
  flush();
  return split_attribute_chunks(std::move(chunks));
}

// The ends of the attribute run that opens a run of nodes, one entry per
// attribute: the index just past the `#[...]` and the comments riding it.
// Empty when the run does not start at the first node; the run stops at
// the first node that is not an attribute, so a chunk that holds a whole
// item reports only its own leading attributes.
std::vector<usize> Printer::attribute_run_ends(
    const std::vector<const cst::Node*>& nodes) {
  std::vector<usize> ends;
  usize i = 0;
  while (true) {
    if (i + 1 >= nodes.size()) {
      break;
    }
    const cst::Node& hash = *nodes[i];
    if (hash.kind != cst::NodeKind::Token ||
        hash.token != lexer::TokenKind::Hash) {
      break;
    }
    const cst::Node& group = *nodes[i + 1];
    if (group.kind != cst::NodeKind::Group ||
        group.group_role != cst::GroupRole::Bracket) {
      break;
    }
    i += 2;
    while (i < nodes.size() && nodes[i]->kind == cst::NodeKind::Comment) {
      ++i;
    }
    ends.push_back(i);
  }
  return ends;
}

// Whether a run of nodes is nothing but attributes and comments riding
// them: the shape of a chunk an attribute occupies on its own line.
bool Printer::is_attribute_nodes(const std::vector<const cst::Node*>& nodes) {
  const std::vector<usize> ends = attribute_run_ends(nodes);
  return !ends.empty() && ends.back() == nodes.size();
}

// Every attribute keeps to its own line, so a chunk that starts with
// attributes and continues with an item splits into one chunk per
// attribute plus the remainder. A brace that opens a conditional group
// (`#[when(testing)] {`) is not an item: pass two glues it back onto the
// last attribute, so the group's header reads as one line either way it
// was written.
std::vector<Printer::Chunk> Printer::split_attribute_chunks(
    std::vector<Chunk> chunks) {
  std::vector<Printer::Chunk> out;
  out.reserve(chunks.size());
  for (Chunk& chunk : chunks) {
    if (chunk.is_comment || chunk.nodes.empty()) {
      out.push_back(std::move(chunk));
      continue;
    }
    const std::vector<usize> ends = attribute_run_ends(chunk.nodes);
    if (ends.empty()) {
      out.push_back(std::move(chunk));
      continue;
    }
    usize begin = 0;
    bool first = true;
    for (const usize end : ends) {
      Chunk piece;
      piece.nodes.assign(chunk.nodes.begin() + begin,
                         chunk.nodes.begin() + end);
      if (first) {
        piece.newlines_before = chunk.newlines_before;
        piece.has_riding_gap = chunk.has_riding_gap;
        piece.riding_gap_start = chunk.riding_gap_start;
        first = false;
      }
      out.push_back(std::move(piece));
      begin = end;
    }
    if (begin < chunk.nodes.size()) {
      Chunk rest;
      rest.nodes.assign(chunk.nodes.begin() + begin, chunk.nodes.end());
      out.push_back(std::move(rest));
    }
  }
  // A conditional group's brace rides the last attribute in front of it,
  // whether or not the source spelled them on one line.
  std::vector<Printer::Chunk> merged;
  merged.reserve(out.size());
  for (Chunk& chunk : out) {
    if (!merged.empty() && !merged.back().is_comment &&
        is_attribute_nodes(merged.back().nodes)) {
      const cst::Node* first =
          chunk.nodes.empty() ? nullptr : chunk.nodes.front();
      if (first != nullptr && first->kind == cst::NodeKind::Group &&
          first->group_role == cst::GroupRole::Brace &&
          first->brace_role == cst::BraceRole::GroupBody) {
        Chunk& back = merged.back();
        back.nodes.insert(back.nodes.end(),
                          std::make_move_iterator(chunk.nodes.begin()),
                          std::make_move_iterator(chunk.nodes.end()));
        continue;
      }
    }
    merged.push_back(std::move(chunk));
  }
  return merged;
}

// Whether a chunk is attributes and nothing else: the piece an item's
// attribute occupies on its own line. The item reads glued to it, so
// the blank line between chunks is suppressed there.
bool Printer::chunk_is_attribute(const Chunk& chunk) {
  if (chunk.nodes.empty()) {
    return false;
  }
  return is_attribute_nodes(chunk.nodes);
}

// Whether a run of nodes is one the lexer would end a statement after, so
// the newline that replaces a spelled-out semicolon reads back as one.
bool Printer::ends_like_statement(const std::vector<const cst::Node*>& nodes) {
  for (usize i = nodes.size(); i > 0; --i) {
    const cst::Node& node = *nodes[i - 1];
    if (node.kind == cst::NodeKind::Comment) {
      continue;
    }
    if (node.kind == cst::NodeKind::Group) {
      return node.has_closer;
    }
    switch (node.token) {
      case lexer::TokenKind::Ident:
      case lexer::TokenKind::Underscore:
      case lexer::TokenKind::Integer:
      case lexer::TokenKind::Float:
      case lexer::TokenKind::String:
      case lexer::TokenKind::Char:
      case lexer::TokenKind::True:
      case lexer::TokenKind::False:
      case lexer::TokenKind::Break:
      case lexer::TokenKind::Continue:
      case lexer::TokenKind::Ret:
      case lexer::TokenKind::Question:
      case lexer::TokenKind::DotDot:
      case lexer::TokenKind::DotDotEq:
      case lexer::TokenKind::DotDotLess:
      case lexer::TokenKind::Self:
      case lexer::TokenKind::SelfType:
      case lexer::TokenKind::I8:
      case lexer::TokenKind::I16:
      case lexer::TokenKind::I32:
      case lexer::TokenKind::I64:
      case lexer::TokenKind::I128:
      case lexer::TokenKind::Isize:
      case lexer::TokenKind::U8:
      case lexer::TokenKind::U16:
      case lexer::TokenKind::U32:
      case lexer::TokenKind::U64:
      case lexer::TokenKind::U128:
      case lexer::TokenKind::Usize:
      case lexer::TokenKind::F32:
      case lexer::TokenKind::F64:
      case lexer::TokenKind::Bool:
      case lexer::TokenKind::Str:
      case lexer::TokenKind::CharType:
      case lexer::TokenKind::RuneType: return true;
      default: return false;
    }
  }
  return false;
}

bool Printer::chunk_is_use(const Chunk& chunk) {
  for (usize i = 0; i < chunk.nodes.size(); ++i) {
    const cst::Node& node = *chunk.nodes[i];
    if (node.kind != cst::NodeKind::Token) {
      continue;
    }
    if (node.token == lexer::TokenKind::Use) {
      return true;
    }
    if (node.token == lexer::TokenKind::Pub) {
      for (usize j = i + 1; j < chunk.nodes.size(); ++j) {
        if (chunk.nodes[j]->kind == cst::NodeKind::Token &&
            chunk.nodes[j]->token == lexer::TokenKind::Use) {
          return true;
        }
      }
      return false;
    }
    return false;
  }
  return false;
}

// Whether a chunk is a module-level `const`, `pub const`, or `static`
// declaration: the small value declarations that group like imports.
bool Printer::chunk_is_const(const Chunk& chunk) {
  for (usize i = 0; i < chunk.nodes.size(); ++i) {
    const cst::Node& node = *chunk.nodes[i];
    if (node.kind != cst::NodeKind::Token) {
      continue;
    }
    if (node.token == lexer::TokenKind::Const ||
        node.token == lexer::TokenKind::Static) {
      return true;
    }
    if (node.token == lexer::TokenKind::Pub) {
      for (usize j = i + 1; j < chunk.nodes.size(); ++j) {
        if (chunk.nodes[j]->kind == cst::NodeKind::Token &&
            (chunk.nodes[j]->token == lexer::TokenKind::Const ||
             chunk.nodes[j]->token == lexer::TokenKind::Static)) {
          return true;
        }
      }
      return false;
    }
    return false;
  }
  return false;
}

// Where the chunk's run of trailing comments that end a line starts.
// A block comment does not end a line, so it stays part of the code.
usize Printer::trailing_eol_start(const Chunk& chunk) {
  usize end = chunk.nodes.size();
  while (end > 0) {
    const cst::Node& node = *chunk.nodes[end - 1];
    if (node.kind != cst::NodeKind::Comment ||
        node.comment == cst::CommentKind::Block) {
      break;
    }
    --end;
  }
  return end;
}

// Whether the code ends in a statement block rather than an
// expression: a match arm whose body is a block takes no separator
// after it, while one whose body is a match or a struct literal is an
// expression arm and keeps its comma.
bool Printer::ends_in_block(const std::vector<const cst::Node*>& code) {
  for (usize i = code.size(); i > 0; --i) {
    const cst::Node* node = code[i - 1];
    if (node->kind == cst::NodeKind::Comment) {
      continue;
    }
    if (node->kind != cst::NodeKind::Group ||
        node->group_role != cst::GroupRole::Brace) {
      return false;
    }
    return node->brace_role == cst::BraceRole::Block ||
           node->brace_role == cst::BraceRole::ExprBlock ||
           node->brace_role == cst::BraceRole::FnBody;
  }
  return false;
}

// Whether a chunk begins with a token the lexer's semicolon-insertion
// rule suppresses: a line break in front of one of these does not
// stand in for a semicolon, so the spelled one ahead of it cannot be
// dropped without merging the two chunks into one.
bool Printer::chunk_starts_with_suppressor(const Chunk& chunk) {
  for (const cst::Node* node : chunk.nodes) {
    if (node->kind != cst::NodeKind::Token) {
      return false;
    }
    switch (node->token) {
      case lexer::TokenKind::Comma:
      case lexer::TokenKind::RParen:
      case lexer::TokenKind::RBracket:
      case lexer::TokenKind::RBrace:
      case lexer::TokenKind::Dot:
      // The whole dot family: the lexer's probe reads the next
      // character, and every token that starts with a dot reads as a
      // chain continuation to it, so a line break before any of them
      // stands without a semicolon.
      case lexer::TokenKind::DotDot:
      case lexer::TokenKind::DotDotEq:
      case lexer::TokenKind::DotDotLess:
      case lexer::TokenKind::Else: return true;
      default: return false;
    }
  }
  return false;
}

// A semicolon is written only where the break that replaces it would
// not read back as the same boundary: after a run the lexer does not
// end a statement after (a `!`), or before a line that starts with a
// token the lexer suppresses insertion before. Everywhere else the
// newline the layout writes is separator enough, and a spelled
// semicolon drops. A run closing in `>` gets a semicolon only when
// the source spelled one: the bytes after the `>` continue the
// expression on the next line when they can, so a semicolon invented
// here either closes the expression early or stands between a
// turbofish and its call's parenthesis.
bool Printer::keeps_semicolon(const std::vector<const cst::Node*>& code,
                              bool following_code,
                              bool next_suppresses,
                              bool spelled_semi) {
  for (usize i = code.size(); i > 0; --i) {
    const cst::Node* node = code[i - 1];
    if (node->kind == cst::NodeKind::Comment) {
      continue;
    }
    if (node->kind == cst::NodeKind::Group) {
      break;
    }
    if (node->token == lexer::TokenKind::Greater ||
        node->token == lexer::TokenKind::GreaterGreater) {
      return following_code && spelled_semi;
    }
    break;
  }
  return following_code && (next_suppresses || !ends_like_statement(code));
}

// The line one chunk contributes: its code, the separator that ends it,
// and the comments that ride after it. A comment chunk is its own text.
Doc Printer::chunk_line(const Chunk& chunk, Doc terminator) {
  if (chunk.is_comment) {
    return doc_text(token_facts::node_text(source_, *chunk.nodes.front()));
  }
  const usize end = trailing_eol_start(chunk);
  std::vector<const cst::Node*> code(
      chunk.nodes.begin(), chunk.nodes.begin() + static_cast<isize>(end));
  std::vector<Doc> parts;
  parts.reserve(chunk.nodes.size() - end + 4);
  parts.push_back(print_line(code));
  if (terminator.kind != DocKind::Empty) {
    parts.push_back(std::move(terminator));
  }
  // The space rides only after code: a chunk that is nothing but its
  // comments starts the line with them, and a pass over a layout that
  // began each such line with a space would read the space back and
  // move the comment again. After an error the source's own gap is
  // pinned instead of the canonical space -- those bytes decide what
  // the error's bytes read back as, and a comment that moved would
  // feed them to the span.
  for (usize i = end; i < chunk.nodes.size(); ++i) {
    if (end > 0) {
      const cst::Node& last_code = *chunk.nodes[end - 1];
      const cst::Node& comment = *chunk.nodes[i];
      const bool rides_separator =
          i == end && chunk.has_riding_gap && chunk.riding_gap_start > 0;
      if (last_code.kind == cst::NodeKind::Token &&
          last_code.token == lexer::TokenKind::Error) {
        const usize gap_start =
            rides_separator
                ? chunk.riding_gap_start
                : last_code.offset +
                      token_facts::error_text(source_, last_code).size();
        if (comment.offset > gap_start) {
          parts.push_back(
              doc_text(source_.substr(gap_start, comment.offset - gap_start)));
        }
      } else if (rides_separator && comment.offset > chunk.riding_gap_start) {
        parts.push_back(doc_text(source_.substr(
            chunk.riding_gap_start, comment.offset - chunk.riding_gap_start)));
      } else {
        parts.push_back(doc_text(" "));
      }
    }
    parts.push_back(doc_text(token_facts::node_text(source_, *chunk.nodes[i])));
  }
  return doc_concat(std::move(parts));
}

// One chunk per line, with the blank lines the source had between them.
Doc Printer::print_body_lines(const std::vector<Chunk>& chunks,
                              cst::BraceRole role,
                              bool top_level) {
  const bool member = top_level || role == cst::BraceRole::ImplBody ||
                      role == cst::BraceRole::SpecBody ||
                      role == cst::BraceRole::ExternBody ||
                      role == cst::BraceRole::GroupBody;
  std::vector<Doc> parts;
  parts.reserve(chunks.size() * 2);
  for (usize k = 0; k < chunks.size(); ++k) {
    if (k > 0) {
      const bool prev_comment = chunks[k - 1].is_comment;
      const bool cur_comment = chunks[k].is_comment;
      bool blank = false;
      if (chunk_is_attribute(chunks[k - 1])) {
        // An attribute stays glued to the item it annotates, whatever
        // body it sits in: the field it annotates, the method, the
        // module-level item.
        blank = false;
      } else if (member) {
        if (prev_comment && cur_comment) {
          blank = chunks[k].newlines_before >= 2;
        } else if (prev_comment) {
          blank = chunks[k].newlines_before >= 2;
        } else if (cur_comment) {
          blank = true;
        } else {
          blank = true;
        }
        if (top_level && chunk_is_use(chunks[k - 1]) &&
            chunk_is_use(chunks[k])) {
          blank = false;
        }
        if (top_level && chunk_is_const(chunks[k - 1]) &&
            chunk_is_const(chunks[k])) {
          blank = false;
        }
      } else {
        blank = chunks[k].newlines_before >= 2;
      }
      parts.push_back(doc_hardline());
      if (blank) {
        parts.push_back(doc_hardline());
      }
    }
    const usize end = trailing_eol_start(chunks[k]);
    std::vector<const cst::Node*> code(
        chunks[k].nodes.begin(),
        chunks[k].nodes.begin() + static_cast<isize>(end));
    bool following_code = false;
    bool next_suppresses = false;
    for (usize j = k + 1; j < chunks.size(); ++j) {
      if (chunks[j].is_comment) {
        continue;
      }
      following_code = true;
      next_suppresses = chunk_starts_with_suppressor(chunks[j]);
      break;
    }
    parts.push_back(chunk_line(
        chunks[k], chunk_terminator(chunks[k], code, role, following_code,
                                    next_suppresses, chunks[k].spelled_semi)));
  }
  return doc_concat(std::move(parts));
}

// The separator that ends one chunk of a body. A field and a variant
// are comma-terminated; a match arm takes a comma unless its body is a
// block, which the line break already separates; everywhere else only
// a load-bearing semicolon appears. A chunk that is only attributes
// takes no separator: the field it annotates carries the comma.
Doc Printer::chunk_terminator(const Chunk& chunk,
                              const std::vector<const cst::Node*>& code,
                              cst::BraceRole role,
                              bool following_code,
                              bool next_suppresses,
                              bool spelled_semi) {
  // An attribute on its own line leads the member that follows it, so
  // the member's comma is the member's, not the attribute's: the next
  // chunk ends the member and carries the separator.
  if (chunk_is_attribute(chunk)) {
    return doc_empty();
  }
  for (usize i = code.size(); i > 0; --i) {
    const cst::Node* node = code[i - 1];
    if (node->kind == cst::NodeKind::Comment) {
      continue;
    }
    // A chunk that ends in a delimiter the source never closed eats
    // whatever follows it in the output, so the next pass would read a
    // terminator as part of the group's contents. No terminator is
    // written after one.
    if (node->kind == cst::NodeKind::Group && !node->has_closer) {
      return doc_empty();
    }
    // A hungry error eats a separator the same way; a complete one
    // ended where it ended, and the separator after it reads back as a
    // separator.
    if (node->kind == cst::NodeKind::Token &&
        node->token == lexer::TokenKind::Error &&
        token_facts::error_absorbs(token_facts::error_text(source_, *node))) {
      return doc_empty();
    }
    break;
  }
  if (role == cst::BraceRole::StructBody || role == cst::BraceRole::EnumBody) {
    return doc_text(",");
  }
  if (role == cst::BraceRole::MatchBody) {
    if (ends_in_block(code)) {
      return doc_empty();
    }
    return doc_text(",");
  }
  return keeps_semicolon(code, following_code, next_suppresses, spelled_semi)
             ? doc_text(";")
             : doc_empty();
}

Doc Printer::print_line(const std::vector<const cst::Node*>& nodes) {
  bool has_block = false;
  for (const cst::Node* node : nodes) {
    if (node->kind == cst::NodeKind::Group &&
        node->group_role == cst::GroupRole::Brace &&
        node->brace_role != cst::BraceRole::Literal) {
      has_block = true;
      break;
    }
  }
  return print_flow(nodes, !has_block);
}

}  // namespace alcy_fmt
