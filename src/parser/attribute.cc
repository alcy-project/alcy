// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "parser/attribute.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "i18n/messages.h"
#include "lexer/token.h"
#include "parser/diag_code.h"
#include "source/source.h"
#include "target/feature.h"
#include "target/target.h"
#include "text/suggest.h"
#include "text/unescape.h"

namespace parser {

namespace {

constexpr std::string_view TARGET = "target";
constexpr std::string_view PROFILE = "profile";
constexpr std::string_view TESTING = "testing";
constexpr std::string_view FREESTANDING = "freestanding";
constexpr std::string_view FREESTANDING_KEY = "target.freestanding";
constexpr std::string_view KNOWN_OS_VALUES[] = {"linux", "darwin", "windows",
                                                "wasi", "unknown"};
constexpr std::string_view KNOWN_ARCH_VALUES[] = {
    "x86", "x86_64", "arm", "aarch64", "riscv64", "wasm32", "unknown"};
constexpr std::string_view KNOWN_ENV_VALUES[] = {
    "gnu",        "musl", "msvc", "gnullvm", "android", "gnueabihf",
    "musleabihf", "p1",   "p2",   "sim",     "none",    "unknown"};
constexpr std::string_view KNOWN_WIDTH_VALUES[] = {"32", "64"};
// The profile keys' known values, mirroring the spellings the
// profile file and the flags take.
constexpr std::string_view KNOWN_OPT_LEVEL_VALUES[] = {"o0", "o1", "o2",
                                                       "o3", "os", "oz"};
constexpr std::string_view KNOWN_DEBUG_INFO_VALUES[] = {"off", "line", "full"};
constexpr std::string_view KNOWN_ON_PANIC_VALUES[] = {"abort", "backtrace"};

constexpr std::span<const std::string_view> known_values(std::string_view key) {
  if (key == "os") {
    return KNOWN_OS_VALUES;
  }
  if (key == "arch") {
    return KNOWN_ARCH_VALUES;
  }
  if (key == "profile.opt_level") {
    return KNOWN_OPT_LEVEL_VALUES;
  }
  if (key == "profile.debug_info") {
    return KNOWN_DEBUG_INFO_VALUES;
  }
  if (key == "profile.on_panic") {
    return KNOWN_ON_PANIC_VALUES;
  }
  return KNOWN_ENV_VALUES;
}

constexpr bool is_profile_string_key(std::string_view key) {
  return key == "profile.opt_level" || key == "profile.debug_info" ||
         key == "profile.on_panic";
}

constexpr bool is_bool_key(std::string_view key) {
  return key == FREESTANDING || key == TESTING ||
         key == "profile.overflow_checks" || key == "profile.asserts";
}

// The spelling a kind-mismatch diagnostic names for a boolean key:
// the dotted gate name, except `target.freestanding`'s long form.
constexpr std::string_view bool_key_display(std::string_view key) {
  return key == FREESTANDING ? FREESTANDING_KEY : key;
}

// The `known values are {}` clause the diagnostic prints, from the
// array the spelling matcher reads.
std::string joined_values(std::span<const std::string_view> values) {
  std::string out;
  for (usize i = 0; i < values.size(); ++i) {
    if (i != 0) {
      out += ", ";
    }
    out += values[i];
  }
  return out;
}

BuildFacts facts_for(std::string_view triple,
                     u32 width_bits,
                     bool freestanding,
                     bool testing,
                     std::span<const std::string_view> features,
                     ProfileFacts profile) {
  BuildFacts facts;
  facts.width_bits = width_bits;
  facts.freestanding = freestanding;
  facts.testing = testing;
  facts.features = features;
  facts.profile = profile;
  if (const target::Descriptor* d = target::find(triple)) {
    facts.os = d->os;
    facts.arch = d->arch;
    facts.env = d->env;
  }
  return facts;
}

bool list_contains(std::span<const std::string_view> values,
                   std::string_view word) {
  for (const std::string_view value : values) {
    if (value == word) {
      return true;
    }
  }
  return false;
}

// One value the gate reads: a boolean, a string, or an integer. A value
// that came straight from `target.<key>` remembers which one, and where it
// sat, so a literal compared against it is named in the diagnostic.
struct Value {
  enum class Kind : u8 { Boolean, String, Integer } kind;
  bool boolean = false;
  std::string string;
  u64 integer = 0;
  std::string_view target_key;
  diag::Span span;

  static Value make_boolean(bool boolean,
                            std::string_view key,
                            diag::Span span) {
    Value value;
    value.kind = Kind::Boolean;
    value.boolean = boolean;
    value.target_key = key;
    value.span = span;
    return value;
  }

  static Value make_string(std::string string,
                           std::string_view key,
                           diag::Span span) {
    Value value;
    value.kind = Kind::String;
    value.string = std::move(string);
    value.target_key = key;
    value.span = span;
    return value;
  }

  static Value make_integer(u64 integer,
                            std::string_view key,
                            diag::Span span) {
    Value value;
    value.kind = Kind::Integer;
    value.integer = integer;
    value.target_key = key;
    value.span = span;
    return value;
  }
};

struct Cursor {
  std::span<const lexer::Token> tokens;
  usize at = 0;
};

const lexer::Token& peek(const Cursor& cursor) {
  return cursor
      .tokens[cursor.at < cursor.tokens.size() ? cursor.at
                                               : cursor.tokens.size() - 1];
}

void advance(Cursor& cursor) {
  if (cursor.at < cursor.tokens.size()) {
    ++cursor.at;
  }
}

bool expect(Cursor& cursor, lexer::TokenKind kind) {
  if (peek(cursor).kind != kind) {
    return false;
  }
  advance(cursor);
  return true;
}

std::string spelling_of(const lexer::Token& token, std::string_view bytes) {
  const std::string_view raw =
      bytes.substr(token.span.offset, token.span.length);
  if (token.kind == lexer::TokenKind::String) {
    return text::unescape_string(raw);
  }
  return std::string(raw);
}

template <i18n::Key KIND>
void emit_unknown_key(diag::DiagBag& bag,
                      const lexer::Token& token,
                      std::string_view bytes,
                      std::span<const std::string_view> known) {
  const std::string spelling = spelling_of(token, bytes);
  const u32 index = diag::emit_did_you_mean<KIND, i18n::Key::ParserDidYouMean>(
      bag, DiagCode::WhenUnknownTarget, token.span,
      text::best_match(spelling, known), token.span, spelling);
  (void)index;
}

void emit_unknown_target(diag::DiagBag& bag,
                         const lexer::Token& token,
                         std::string_view bytes) {
  constexpr std::string_view KNOWN_TARGET_KEYS[] = {
      "target", "profile",      "os",  "arch",   "env",
      "width",  "freestanding", "has", "testing"};
  emit_unknown_key<i18n::Key::ParserWhenUnknownTarget>(bag, token, bytes,
                                                       KNOWN_TARGET_KEYS);
}

void emit_unknown_profile_key(diag::DiagBag& bag,
                              const lexer::Token& token,
                              std::string_view bytes) {
  constexpr std::string_view KNOWN_PROFILE_KEYS[] = {
      "profile",    "opt_level", "overflow_checks",
      "debug_info", "on_panic",  "asserts"};
  emit_unknown_key<i18n::Key::ParserWhenUnknownProfileKey>(bag, token, bytes,
                                                           KNOWN_PROFILE_KEYS);
}

// The dotted spelling a diagnostic names for a key: profile keys are
// tagged with theirs already; every other key sits under `target.`.
std::string string_key_display(std::string_view key) {
  if (key.find('.') != std::string_view::npos) {
    return std::string(key);
  }
  return "target." + std::string(key);
}

void emit_unknown_value(diag::DiagBag& bag,
                        diag::Span span,
                        std::string_view literal,
                        std::string_view key,
                        std::span<const std::string_view> known) {
  // The span of a quoted literal covers its quotes; the fix rewrites
  // the text between them. A `width` literal is bare digits.
  const bool quoted = key != "width" && span.length >= 2;
  const diag::Span inner{.file = span.file,
                         .offset = quoted ? span.offset + 1 : span.offset,
                         .length = quoted ? span.length - 2 : span.length};
  const std::string values = joined_values(known);
  const u32 index = diag::emit_did_you_mean<i18n::Key::ParserWhenUnknownValue,
                                            i18n::Key::ParserDidYouMean>(
      bag, DiagCode::WhenUnknownValue, span, text::best_match(literal, known),
      inner, literal, string_key_display(key), values);
  (void)index;
}

void emit_target_is_boolean(diag::DiagBag& bag,
                            diag::Span span,
                            std::string_view key) {
  const u32 index = bag.emit<i18n::Key::ParserWhenTargetIsBoolean>(
      DiagCode::WhenTargetIsBoolean, span, key);
  (void)index;
}

void emit_target_is_string(diag::DiagBag& bag,
                           diag::Span span,
                           std::string_view key) {
  const u32 index = bag.emit<i18n::Key::ParserWhenTargetIsString>(
      DiagCode::WhenTargetIsString, span, string_key_display(key));
  (void)index;
}

void emit_target_is_integer(diag::DiagBag& bag,
                            diag::Span span,
                            std::string_view key) {
  const u32 index = bag.emit<i18n::Key::ParserWhenTargetIsInteger>(
      DiagCode::WhenTargetIsInteger, span, key);
  (void)index;
}

void emit_not_boolean(diag::DiagBag& bag, const lexer::Token& token) {
  const u32 index = bag.emit<i18n::Key::ParserWhenNotBoolean>(
      DiagCode::WhenNotBoolean, token.span);
  (void)index;
}

void emit_unexpected(diag::DiagBag& bag,
                     const lexer::Token& token,
                     std::string_view bytes) {
  const u32 index = bag.emit<i18n::Key::ParserWhenUnexpectedToken>(
      DiagCode::WhenUnexpectedToken, token.span, spelling_of(token, bytes));
  (void)index;
}

struct Evaluator {
  std::span<const lexer::Token> inside;
  std::string_view bytes;
  BuildFacts facts;
  diag::DiagBag& bag;
  bool broken = false;

  template <typename Combine>
  std::optional<Value> fold_bool(std::optional<Value> left,
                                 std::optional<Value> right,
                                 Combine combine,
                                 Cursor& cursor) {
    if (!left.has_value() || !right.has_value()) {
      return std::nullopt;
    }
    const std::optional<bool> lhs = require_bool(*left, cursor);
    const std::optional<bool> rhs = require_bool(*right, cursor);
    if (!lhs.has_value() || !rhs.has_value()) {
      return std::nullopt;
    }
    return Value::make_boolean(combine(*lhs, *rhs), {},
                               diag::Span{source::UNKNOWN_FILE, 0, 0});
  }

  std::optional<bool> require_bool(const Value& value, Cursor& cursor) {
    if (value.kind != Value::Kind::Boolean) {
      emit_not_boolean(bag, token_at(cursor));
      broken = true;
      return std::nullopt;
    }
    return value.boolean;
  }

  // The token the cursor last rested on is the one being diagnosed.
  const lexer::Token& token_at(const Cursor& cursor) const {
    return cursor.at == 0 ? inside.front() : inside[cursor.at - 1];
  }

  std::optional<Value> parse_or(Cursor& cursor) {
    std::optional<Value> value = parse_and(cursor);
    while (peek(cursor).kind == lexer::TokenKind::PipePipe) {
      advance(cursor);
      value = fold_bool(
          value, parse_and(cursor), [](bool a, bool b) { return a || b; },
          cursor);
    }
    return value;
  }

  std::optional<Value> parse_and(Cursor& cursor) {
    std::optional<Value> value = parse_cmp(cursor);
    while (peek(cursor).kind == lexer::TokenKind::AmpAmp) {
      advance(cursor);
      value = fold_bool(
          value, parse_cmp(cursor), [](bool a, bool b) { return a && b; },
          cursor);
    }
    return value;
  }

  // A comparison binds looser than `!`; it compares operands of the
  // same kind, and a string literal standing next to a `target.<key>`
  // must name a value the key knows.
  std::optional<Value> parse_cmp(Cursor& cursor) {
    std::optional<Value> left = parse_unary(cursor);
    if (!left.has_value()) {
      return std::nullopt;
    }
    const lexer::TokenKind kind = peek(cursor).kind;
    if (kind != lexer::TokenKind::EqEq && kind != lexer::TokenKind::BangEq) {
      return left;
    }
    advance(cursor);
    std::optional<Value> right = parse_unary(cursor);
    if (!right.has_value()) {
      return std::nullopt;
    }
    validate_literal(*left, *right);
    validate_literal(*right, *left);
    if (left->kind != right->kind) {
      // A `target.<key>` compared to a literal of the other kind names
      // the kinds rather than "not a boolean": the reader learns which
      // side and which shape.
      const std::string_view left_key = left->target_key;
      const std::string_view right_key = right->target_key;
      if (is_bool_key(left_key) && right_key.empty()) {
        emit_target_is_boolean(bag, right->span, bool_key_display(left_key));
      } else if (is_bool_key(right_key) && left_key.empty()) {
        emit_target_is_boolean(bag, left->span, bool_key_display(right_key));
      } else if ((left_key == "os" || left_key == "arch" || left_key == "env" ||
                  is_profile_string_key(left_key)) &&
                 right_key.empty()) {
        emit_target_is_string(bag, right->span, left_key);
      } else if ((right_key == "os" || right_key == "arch" ||
                  right_key == "env" || is_profile_string_key(right_key)) &&
                 left_key.empty()) {
        emit_target_is_string(bag, left->span, right_key);
      } else if (left_key == "width" && right_key.empty()) {
        emit_target_is_integer(bag, right->span, left_key);
      } else if (right_key == "width" && left_key.empty()) {
        emit_target_is_integer(bag, left->span, right_key);
      } else {
        emit_not_boolean(bag, token_at(cursor));
      }
      broken = true;
      return std::nullopt;
    }
    const bool equal =
        left->kind == Value::Kind::Boolean   ? left->boolean == right->boolean
        : left->kind == Value::Kind::Integer ? left->integer == right->integer
                                             : left->string == right->string;
    return Value::make_boolean(kind == lexer::TokenKind::EqEq ? equal : !equal,
                               {}, diag::Span{source::UNKNOWN_FILE, 0, 0});
  }

  void validate_literal(const Value& target_side, const Value& literal_side) {
    if (target_side.target_key == "width") {
      if (literal_side.kind != Value::Kind::Integer) {
        return;
      }
      if (literal_side.integer == 32 || literal_side.integer == 64) {
        return;
      }
      emit_unknown_value(bag, literal_side.span,
                         std::to_string(literal_side.integer), "width",
                         KNOWN_WIDTH_VALUES);
      broken = true;
      return;
    }
    if (target_side.target_key != "os" && target_side.target_key != "arch" &&
        target_side.target_key != "env" &&
        !is_profile_string_key(target_side.target_key)) {
      return;
    }
    if (literal_side.kind != Value::Kind::String) {
      return;
    }
    const std::span<const std::string_view> known =
        known_values(target_side.target_key);
    if (list_contains(known, literal_side.string)) {
      return;
    }
    emit_unknown_value(bag, literal_side.span, literal_side.string,
                       target_side.target_key, known);
    broken = true;
  }

  std::optional<Value> parse_unary(Cursor& cursor) {
    if (peek(cursor).kind == lexer::TokenKind::Bang) {
      advance(cursor);
      std::optional<Value> inner = parse_unary(cursor);
      if (!inner.has_value()) {
        return std::nullopt;
      }
      const std::optional<bool> boolean = require_bool(*inner, cursor);
      if (!boolean.has_value()) {
        return std::nullopt;
      }
      return Value::make_boolean(!*boolean, {},
                                 diag::Span{source::UNKNOWN_FILE, 0, 0});
    }
    return parse_primary(cursor);
  }

  std::optional<Value> parse_primary(Cursor& cursor) {
    const lexer::Token token = peek(cursor);
    switch (token.kind) {
      case lexer::TokenKind::LParen: {
        advance(cursor);
        std::optional<Value> inner = parse_or(cursor);
        if (!expect(cursor, lexer::TokenKind::RParen)) {
          emit_unexpected(bag, peek(cursor), bytes);
          broken = true;
          return std::nullopt;
        }
        return inner;
      }
      case lexer::TokenKind::True: {
        advance(cursor);
        return Value::make_boolean(true, {}, token.span);
      }
      case lexer::TokenKind::False: {
        advance(cursor);
        return Value::make_boolean(false, {}, token.span);
      }
      case lexer::TokenKind::String: {
        advance(cursor);
        return Value::make_string(spelling_of(token, bytes), {}, token.span);
      }
      case lexer::TokenKind::Integer: {
        advance(cursor);
        u64 value = 0;
        for (const char ch : spelling_of(token, bytes)) {
          if (ch < '0' || ch > '9') {
            break;
          }
          value = value * 10 + static_cast<u64>(ch - '0');
        }
        return Value::make_integer(value, {}, token.span);
      }
      case lexer::TokenKind::Ident: {
        const std::string spelling = spelling_of(token, bytes);
        // `testing` names the invocation mode, not a target property,
        // so it is read bare; every other name must be `target.<key>`.
        if (spelling == TESTING) {
          advance(cursor);
          return Value::make_boolean(facts.testing, TESTING, token.span);
        }
        const bool is_profile = spelling == PROFILE;
        if (spelling != TARGET && !is_profile) {
          emit_unknown_target(bag, token, bytes);
          broken = true;
          return std::nullopt;
        }
        advance(cursor);
        if (!expect(cursor, lexer::TokenKind::Dot)) {
          if (is_profile) {
            emit_unknown_profile_key(bag, token, bytes);
          } else {
            emit_unknown_target(bag, token, bytes);
          }
          broken = true;
          return std::nullopt;
        }
        const lexer::Token key = peek(cursor);
        if (key.kind != lexer::TokenKind::Ident) {
          if (is_profile) {
            emit_unknown_profile_key(bag, key, bytes);
          } else {
            emit_unknown_target(bag, key, bytes);
          }
          broken = true;
          return std::nullopt;
        }
        advance(cursor);
        const std::string name = spelling_of(key, bytes);
        if (is_profile) {
          // The resolved profile's keys, spelled as in the profile
          // file with underscores: `profile.opt_level` and kin.
          if (name == "opt_level") {
            return Value::make_string(std::string(facts.profile.opt_level),
                                      "profile.opt_level", key.span);
          }
          if (name == "debug_info") {
            return Value::make_string(std::string(facts.profile.debug_info),
                                      "profile.debug_info", key.span);
          }
          if (name == "on_panic") {
            return Value::make_string(std::string(facts.profile.on_panic),
                                      "profile.on_panic", key.span);
          }
          if (name == "overflow_checks") {
            return Value::make_boolean(facts.profile.overflow_checks,
                                       "profile.overflow_checks", key.span);
          }
          if (name == "asserts") {
            return Value::make_boolean(facts.profile.asserts, "profile.asserts",
                                       key.span);
          }
          emit_unknown_profile_key(bag, key, bytes);
          broken = true;
          return std::nullopt;
        }
        if (name == "os") {
          return Value::make_string(std::string(facts.os), "os", key.span);
        }
        if (name == "arch") {
          return Value::make_string(std::string(facts.arch), "arch", key.span);
        }
        if (name == "env") {
          return Value::make_string(std::string(facts.env), "env", key.span);
        }
        if (name == "width") {
          return Value::make_integer(facts.width_bits, "width", key.span);
        }
        if (name == FREESTANDING) {
          return Value::make_boolean(facts.freestanding, FREESTANDING,
                                     key.span);
        }
        // `target.has(...)` is the one key that takes an argument: the
        // CPU feature a parenthesized string names. The feature must be
        // one the table spells, whatever arch it belongs to, so a miss
        // is spelled like every other unknown value.
        if (name == "has") {
          if (!expect(cursor, lexer::TokenKind::LParen)) {
            emit_unexpected(bag, peek(cursor), bytes);
            broken = true;
            return std::nullopt;
          }
          const lexer::Token feature_token = peek(cursor);
          if (feature_token.kind != lexer::TokenKind::String) {
            emit_unexpected(bag, feature_token, bytes);
            broken = true;
            return std::nullopt;
          }
          advance(cursor);
          if (!expect(cursor, lexer::TokenKind::RParen)) {
            emit_unexpected(bag, peek(cursor), bytes);
            broken = true;
            return std::nullopt;
          }
          const std::string feature = spelling_of(feature_token, bytes);
          if (target::find_feature(feature) == nullptr) {
            std::vector<std::string_view> spellings;
            for (const target::Feature& entry : target::KNOWN_FEATURES) {
              spellings.push_back(entry.name);
            }
            emit_unknown_value(bag, feature_token.span, feature, "feature",
                               spellings);
            broken = true;
            return std::nullopt;
          }
          bool present = false;
          for (const std::string_view declared : facts.features) {
            if (declared == feature) {
              present = true;
              break;
            }
          }
          return Value::make_boolean(present, "has", key.span);
        }
        emit_unknown_target(bag, key, bytes);
        broken = true;
        return std::nullopt;
      }
      default: break;
    }
    emit_unexpected(bag, token, bytes);
    broken = true;
    return std::nullopt;
  }
};

}  // namespace

BuildFacts build_facts(std::string_view triple,
                       u32 width_bits,
                       bool freestanding,
                       bool testing) {
  return facts_for(triple, width_bits, freestanding, testing, {},
                   ProfileFacts{});
}

BuildFacts build_facts(std::string_view triple,
                       u32 width_bits,
                       bool freestanding,
                       bool testing,
                       std::span<const std::string_view> features) {
  return facts_for(triple, width_bits, freestanding, testing, features,
                   ProfileFacts{});
}

BuildFacts build_facts(std::string_view triple,
                       u32 width_bits,
                       bool freestanding,
                       bool testing,
                       std::span<const std::string_view> features,
                       ProfileFacts profile) {
  return facts_for(triple, width_bits, freestanding, testing, features,
                   profile);
}

GateOutcome evaluate_when(std::span<const lexer::Token> inside,
                          std::string_view bytes,
                          BuildFacts facts,
                          diag::DiagBag& bag) {
  if (inside.empty()) {
    const u32 index = bag.emit<i18n::Key::ParserWhenUnexpectedToken>(
        DiagCode::WhenUnexpectedToken, diag::Span{source::UNKNOWN_FILE, 0, 0},
        std::string_view{")"});
    (void)index;
    return GateOutcome::Drop;
  }
  Cursor cursor{inside, 0};
  Evaluator evaluator{.inside = inside,
                      .bytes = bytes,
                      .facts = facts,
                      .bag = bag,
                      .broken = false};
  std::optional<Value> value = evaluator.parse_or(cursor);
  if (evaluator.broken) {
    // The cause was already reported; trailing tokens past it are
    // cascade, not signal.
    return GateOutcome::Drop;
  }
  if (cursor.at < inside.size()) {
    emit_unexpected(bag, inside[cursor.at], bytes);
    evaluator.broken = true;
  }
  if (!value.has_value() || value->kind != Value::Kind::Boolean) {
    emit_not_boolean(bag, inside.back());
    return GateOutcome::Drop;
  }
  return value->boolean ? GateOutcome::Keep : GateOutcome::Drop;
}

}  // namespace parser
