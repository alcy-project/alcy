// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "lsp/attribute.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "fpag/mem/arena.h"
#include "i18n/language.h"
#include "ir/type.h"
#include "lexer/lexer.h"
#include "lexer/token.h"
#include "linter/rule.h"
#include "lsp/document.h"
#include "lsp/protocol.h"
#include "parser/attribute.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"
#include "target/feature.h"
#include "text/json.h"

namespace lsp {

namespace {

using tok = std::string_view;

// One attribute the language closes the set on, with the sentence an
// editor shows on hover. The sentences condense what items.md states;
// the parser enforces the shapes and the value sets, so a sentence
// that drifted would sit beside diagnostics that disagree with it.
struct AttributeDoc {
  tok name;
  tok doc;
};

constexpr std::array<AttributeDoc, 7> ATTRIBUTES{{
    {"when",
     "gates the item on the build descriptor: the item exists "
     "on a target where the expression holds and is never "
     "compiled where it does not. Multiple gates conjunct"},
    {"repr",
     "fixes a struct's FFI layout: `repr(C)` lays the fields "
     "out the way the platform's C ABI would"},
    {"layout",
     "sets layout values by name on a struct, enum, or "
     "field: `min_align`, `max_align`, and `tag_size`"},
    {"inline",
     "hints at inlining a function: `always`, `hint`, or "
     "`never`. A hint, not a change in meaning"},
    {"allow",
     "sets the named lint rules to the allow level for the "
     "item, with a reason that says why the finding is "
     "expected"},
    {"test", "marks the fn a test that `alcy test` gathers"},
    {"mangle",
     "`mangle(never)` keeps the name written, the way an "
     "extern symbol spells it"},
}};

tok attribute_doc(tok name) {
  for (const AttributeDoc& attribute : ATTRIBUTES) {
    if (attribute.name == name) {
      return attribute.doc;
    }
  }
  return {};
}

// One key the `when` gate's descriptor answers, with the values the
// spec lists. An empty value set is a boolean or a function, which the
// completion reads through its own paths.
struct GateKey {
  tok name;
  tok doc;
  std::span<const tok> values;
};

constexpr tok OS_VALUES[] = {"linux", "darwin", "windows", "wasi", "unknown"};
constexpr tok ARCH_VALUES[] = {"x86",     "x86_64", "arm",    "aarch64",
                               "riscv64", "wasm32", "unknown"};
constexpr tok ENV_VALUES[] = {"gnu",     "musl",      "msvc",       "gnullvm",
                              "android", "gnueabihf", "musleabihf", "p1",
                              "p2",      "sim",       "none",       "unknown"};
constexpr tok WIDTH_VALUES[] = {"32", "64"};
constexpr tok BOOLEAN_VALUES[] = {"true", "false"};

constexpr std::array<GateKey, 6> GATE_KEYS{{
    {"os", "the target's operating system", OS_VALUES},
    {"arch", "the target's processor architecture", ARCH_VALUES},
    {"env", "the ABI environment the triple names", ENV_VALUES},
    {"width", "the target's address width in bits", WIDTH_VALUES},
    {"freestanding", "whether the build links without a C runtime",
     BOOLEAN_VALUES},
    {"has", "whether the build promises a CPU feature: `has(\"avx2\")`", {}},
}};

const GateKey* gate_key(tok name) {
  for (const GateKey& key : GATE_KEYS) {
    if (key.name == name) {
      return &key;
    }
  }
  return nullptr;
}

tok trim_spaces(tok value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
  return value;
}

bool starts_with(tok value, tok prefix) {
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

// The token the cursor would extend, read backwards over the
// characters an identifier or a dotted path is spelled with.
tok prefix_before(tok text, usize offset) {
  usize start = offset;
  while (start > 0) {
    const char c = text[start - 1];
    const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '.';
    if (!word) {
      break;
    }
    --start;
  }
  return text.substr(start, offset - start);
}

// The nearest `#[` to the left with no `]` between it and `offset`:
// the attribute the buffer is still spelling. A close the buffer
// already wrote ends the attribute; one it has not typed yet does not.
std::optional<usize> attribute_open(tok text, usize offset) {
  usize scan = offset;
  while (scan > 0) {
    const usize bracket = text.rfind('#', scan - 1);
    if (bracket == tok::npos) {
      return std::nullopt;
    }
    if (bracket + 1 < text.size() && text[bracket + 1] == '[' &&
        (text.find(']', bracket + 2) == tok::npos ||
         text.find(']', bracket + 2) >= offset)) {
      return bracket;
    }
    scan = bracket;
  }
  return std::nullopt;
}

// Where the cursor sits inside an attribute the buffer is spelling.
struct AttributeContext {
  // The attribute name, complete or partial.
  tok name;
  // The partial token the cursor would extend.
  tok prefix;
  // The cursor is in, or extends, the attribute's name.
  bool in_name = false;
  // A paren argument is open and the cursor is inside it.
  bool argument = false;
  // The argument's opening paren, for the matching close.
  usize argument_open = 0;
  // The cursor sits after `target.`, where a descriptor key goes.
  bool gate_key = false;
  // The cursor sits at a gate expression position, where the
  // descriptor or the mode keyword goes.
  bool gate_expression = false;
  // The cursor sits inside a gate value: a comparison's right side.
  bool gate_value = false;
  // The key that value belongs to.
  tok gate_value_key;
  // The cursor sits inside `target.has("...")`, where a feature name
  // goes.
  bool feature = false;
  // The cursor sits inside `allow("...")`, where a rule id goes.
  bool rule_id = false;
};

// The key a gate comparison compares against: the dotted name before
// the last `==` or `!=` in the gate, when there is one.
tok gate_key_before(tok gate) {
  // One npos must not swallow the other through a max: a gate with a
  // single comparison has one npos by construction.
  const usize equals = gate.rfind("==");
  const usize not_equals = gate.rfind("!=");
  usize split = tok::npos;
  if (equals == tok::npos) {
    split = not_equals;
  } else if (not_equals == tok::npos) {
    split = equals;
  } else {
    split = std::max(equals, not_equals);
  }
  if (split == tok::npos) {
    return {};
  }
  tok left = trim_spaces(gate.substr(0, split));
  while (!left.empty() && left.back() == '!') {
    left.remove_suffix(1);
    left = trim_spaces(left);
  }
  const usize head = left.find_last_of(". \t(!");
  return head == tok::npos ? left : left.substr(head + 1);
}

// Reads the context the cursor sits in. The scan is textual on
// purpose: an attribute mid-spelling rarely parses, and the questions
// a completion asks are which attribute the cursor is in and whether a
// paren argument is open.
AttributeContext attribute_context(tok text, usize offset) {
  AttributeContext cursor;
  const std::optional<usize> open = attribute_open(text, offset);
  if (!open.has_value()) {
    return cursor;
  }
  const tok region = text.substr(*open + 2, offset - *open - 2);
  const usize name_start = region.find_first_not_of(" \t");
  if (name_start == tok::npos) {
    cursor.in_name = true;
    cursor.prefix = region;
    return cursor;
  }
  usize name_end = name_start;
  while (name_end < region.size()) {
    const char c = region[name_end];
    const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_';
    if (!word) {
      break;
    }
    ++name_end;
  }
  cursor.name = region.substr(name_start, name_end - name_start);
  // The cursor inside, or extending, the name token: the names are
  // what the completion offers, narrowed by what is typed.
  if (offset - *open - 2 <= name_end) {
    cursor.in_name = true;
    cursor.prefix = region.substr(name_start, offset - *open - 2 - name_start);
    return cursor;
  }
  const usize paren = region.find('(', name_end);
  if (paren == tok::npos) {
    return cursor;
  }
  cursor.argument = true;
  // The argument starts after its paren: `paren` is relative to the
  // region the attribute's `#[` opened. The detection reads the
  // character the cursor sits on too - a dot or an opening quote under
  // the cursor is the position's whole answer - while the prefix the
  // completion replaces stops before it.
  cursor.argument_open = *open + 2 + paren + 1;
  const tok argument_seen =
      text.substr(cursor.argument_open,
                  std::min(text.size(), offset + 1) - cursor.argument_open);
  if (cursor.name == "when") {
    // A string the cursor sits inside completes its own surface. The
    // opening quote is the last one the argument spelled.
    const usize quote = argument_seen.rfind('"');
    if (quote != tok::npos && argument_seen.find(')', quote) == tok::npos) {
      tok before_quote = trim_spaces(argument_seen.substr(0, quote));
      // A quote the cursor sits on rides in the slice; the text that
      // decides what the string completes is what precedes it.
      while (before_quote.ends_with('"')) {
        before_quote.remove_suffix(1);
        before_quote = trim_spaces(before_quote);
      }
      if (before_quote.starts_with("has(") || before_quote.ends_with("has(")) {
        cursor.feature = true;
      } else {
        cursor.gate_value = true;
        cursor.gate_value_key = gate_key_before(before_quote);
      }
      cursor.prefix = argument_seen.substr(quote + 1);
      return cursor;
    }
    // Below `target.`: the descriptor's keys, however much of one the
    // buffer spells. The dot the cursor sits on included, the slice
    // ends with one; mid-key, the prefix is what the last dot
    // separated.
    if (argument_seen.starts_with("target.") &&
        argument_seen.find_first_of(" 	=&!()") == tok::npos) {
      cursor.gate_key = true;
      const usize dot = argument_seen.find_last_of('.');
      cursor.prefix = argument_seen.substr(dot + 1);
      return cursor;
    }
    // Right after a comparison: the values the compared key accepts.
    const tok key = gate_key_before(argument_seen);
    if (!key.empty() && gate_key(key) != nullptr) {
      cursor.gate_value = true;
      cursor.gate_value_key = key;
      cursor.prefix = prefix_before(text, offset);
      return cursor;
    }
    // An expression position names the descriptor or the mode,
    // whatever the buffer has spelled of it.
    cursor.gate_expression = true;
    cursor.prefix = prefix_before(text, offset);
    return cursor;
  }
  if (cursor.name == "allow") {
    cursor.rule_id = true;
    const usize quote = argument_seen.rfind('"');
    cursor.prefix =
        quote == tok::npos ? tok() : argument_seen.substr(quote + 1);
    return cursor;
  }
  return cursor;
}

// The text between a call's opening paren and its matching close,
// counting nesting, when the close exists in the text.
std::optional<tok> call_argument(tok text, usize open) {
  usize depth = 1;
  usize at = open + 1;
  while (at < text.size() && depth > 0) {
    if (text[at] == '(') {
      ++depth;
    } else if (text[at] == ')') {
      --depth;
    }
    ++at;
  }
  if (depth != 0) {
    return std::nullopt;
  }
  return text.substr(open + 1, at - open - 2);
}

}  // namespace

bool in_attribute(std::string_view text, usize offset) {
  return attribute_open(text, offset).has_value();
}

text::JsonValue attribute_completion(const Document& document,
                                     Position position) {
  const tok text = document.text();
  const usize offset = document.index().byte_offset(text, position);
  const AttributeContext cursor = attribute_context(text, offset);
  std::vector<std::pair<tok, tok>> candidates;  // label, detail
  CompletionItemKind kind = CompletionItemKind::Property;
  if (cursor.in_name) {
    kind = CompletionItemKind::Module;
    for (const AttributeDoc& attribute : ATTRIBUTES) {
      candidates.emplace_back(attribute.name, attribute.doc);
    }
  } else if (cursor.gate_key) {
    kind = CompletionItemKind::Field;
    for (const GateKey& key : GATE_KEYS) {
      candidates.emplace_back(key.name, key.doc);
    }
  } else if (cursor.gate_expression) {
    kind = CompletionItemKind::Field;
    candidates.emplace_back("target", "the build descriptor");
    candidates.emplace_back("testing", "true only for `alcy test`");
  } else if (cursor.feature) {
    kind = CompletionItemKind::Value;
    for (const target::Feature& feature : target::KNOWN_FEATURES) {
      candidates.emplace_back(feature.name, feature.arch);
    }
  } else if (cursor.gate_value) {
    kind = CompletionItemKind::Value;
    if (const GateKey* key = gate_key(cursor.gate_value_key); key != nullptr) {
      for (const tok value : key->values) {
        candidates.emplace_back(value, key->doc);
      }
    } else if (cursor.gate_value_key == "testing") {
      for (const tok value : BOOLEAN_VALUES) {
        candidates.emplace_back(value, "");
      }
    }
  } else if (cursor.rule_id) {
    kind = CompletionItemKind::Property;
    for (const linter::Rule& rule : linter::all_rules()) {
      candidates.emplace_back(rule.id, rule.summary);
    }
  } else if (cursor.name == "layout") {
    kind = CompletionItemKind::Property;
    candidates.emplace_back("min_align",
                            "raises the alignment, or "
                            "places a field on a boundary");
    candidates.emplace_back("max_align", "caps the alignment used");
    candidates.emplace_back("tag_size",
                            "the discriminant's size, 1 to 8, "
                            "on an enum");
  } else if (cursor.name == "inline") {
    kind = CompletionItemKind::Value;
    candidates.emplace_back("always", "");
    candidates.emplace_back("hint", "");
    candidates.emplace_back("never", "");
  } else if (cursor.name == "repr") {
    kind = CompletionItemKind::Value;
    candidates.emplace_back("C", "the platform's C ABI layout");
  } else {
    text::JsonValue empty = text::JsonValue::make_object();
    empty.set("isIncomplete", text::JsonValue::make_bool(false));
    empty.set("items", text::JsonValue::make_array());
    return empty;
  }

  // The prefix an argument position narrows by is the text after the
  // last quote or operator; the ones above already carry theirs.
  tok prefix = cursor.prefix;
  if (!cursor.in_name && !cursor.gate_key && prefix.empty() &&
      cursor.argument) {
    prefix = prefix_before(document.text(),
                           document.index().byte_offset(text, position));
  }
  text::JsonValue array = text::JsonValue::make_array();
  const usize prefix_start =
      document.index().byte_offset(text, position) - prefix.size();
  for (const auto& [label, detail] : candidates) {
    if (!starts_with(label, prefix)) {
      continue;
    }
    text::JsonValue item = text::JsonValue::make_object();
    item.set("label", text::JsonValue::make_string(std::string(label)));
    item.set("kind", text::JsonValue::make_number(static_cast<f64>(kind)));
    if (!detail.empty()) {
      item.set("detail", text::JsonValue::make_string(std::string(detail)));
    }
    text::JsonValue range = range_json(document, static_cast<u32>(prefix_start),
                                       static_cast<u32>(prefix.size()));
    text::JsonValue edit = text::JsonValue::make_object();
    edit.set("range", std::move(range));
    edit.set("newText", text::JsonValue::make_string(std::string(label)));
    item.set("textEdit", std::move(edit));
    array.push(std::move(item));
  }
  text::JsonValue list = text::JsonValue::make_object();
  list.set("isIncomplete", text::JsonValue::make_bool(false));
  list.set("items", std::move(array));
  return list;
}

std::optional<std::string> attribute_hover(
    const Document& document,
    const pipeline::PipelineContext& context,
    Position position) {
  const tok text = document.text();
  const usize offset = document.index().byte_offset(text, position);
  const AttributeContext cursor = attribute_context(text, offset);
  if (cursor.name.empty() && !cursor.in_name) {
    return std::nullopt;
  }
  // A `when` gate answers with the verdict this build reaches: the
  // facts are the analysis's own, so what hover says is what the
  // compiler did with the item. The gate the cursor is on is found in
  // the whole attribute - the name the cursor sits on included - and a
  // gate the buffer has not closed yet has no whole expression to
  // evaluate, answering with the attribute's sentence instead.
  tok header_name = cursor.name;
  if (cursor.name == "when" ||
      (cursor.in_name && starts_with("when", cursor.name))) {
    const std::optional<usize> open = attribute_open(text, offset);
    std::optional<tok> expression;
    if (open.has_value()) {
      const usize paren = text.find('(', *open + 2);
      const usize close_bracket = text.find(']', *open + 2);
      if (paren != tok::npos &&
          (close_bracket == tok::npos || paren < close_bracket)) {
        expression = call_argument(text, paren);
      }
    }
    if (expression.has_value() && !trim_spaces(*expression).empty()) {
      std::vector<std::string_view> features;
      features.reserve(context.features.size());
      for (const std::string& feature : context.features) {
        features.push_back(feature);
      }
      const u32 width = context.target.width == ir::PointerWidth::W32 ? 32 : 64;
      const parser::BuildFacts facts =
          parser::build_facts(context.target.triple, width,
                              context.freestanding, context.testing, features);
      mem::Arena arena;
      arena.reserve(1u << 16);
      diag::DiagBag bag{arena, i18n::Language::EnUs};
      lexer::Lexer lexer(*expression, source::UNKNOWN_FILE, bag);
      std::vector<lexer::Token> tokens;
      tokens.reserve(expression->size() / 3 + 8);
      lexer.tokenize(tokens);
      const parser::GateOutcome outcome =
          parser::evaluate_when(tokens, *expression, facts, bag);
      const char* verdict = outcome == parser::GateOutcome::Keep
                                ? "this build keeps the gated item"
                                : "this build drops the gated item: it is "
                                  "never compiled here";
      return "### `#[when]`\n\n" + std::string(verdict) +
             "\n\nbuild target: `" + std::string(context.target.triple) + "`";
    }
  }
  tok doc = attribute_doc(cursor.name);
  if (doc.empty() && cursor.in_name && !cursor.name.empty()) {
    // A name mid-spelling: the one attribute it prefixes answers, and
    // a prefix that is still ambiguous answers nothing.
    const AttributeDoc* match = nullptr;
    for (const AttributeDoc& attribute : ATTRIBUTES) {
      if (starts_with(attribute.name, cursor.name)) {
        if (match != nullptr) {
          return std::nullopt;
        }
        match = &attribute;
      }
    }
    doc = match == nullptr ? tok{} : match->doc;
    if (match != nullptr) {
      // The header names the attribute the cursor meant, not the
      // fragment it typed.
      header_name = match->name;
    }
  }
  if (doc.empty()) {
    return std::nullopt;
  }
  return "### `#" + std::string(header_name) + "`\n\n" + std::string(doc);
}

}  // namespace lsp
