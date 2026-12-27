// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <array>
#include <optional>

#include "doctest/doctest.h"
#include "i18n/language.h"
#include "i18n/messages.h"

namespace i18n {

namespace {

TEST_CASE("a tag names exactly one language") {
  CHECK(canonical_tag(Language::EnUs) == "en-us");
  const std::optional<Language> found = language_from_tag("en-us");
  CHECK(found.has_value());
  if (found.has_value()) {
    CHECK(*found == Language::EnUs);
  }
}

TEST_CASE("a tag is matched as written") {
  // The help text documents one spelling per language, so a value that
  // differs from it is a mistake to report rather than one to guess at.
  CHECK(!language_from_tag("EN-US").has_value());
  CHECK(!language_from_tag("en_US").has_value());
  CHECK(!language_from_tag("en").has_value());
  CHECK(!language_from_tag("").has_value());
  CHECK(!language_from_tag("ja-jp").has_value());
}

TEST_CASE("the tag list names every language") {
  CHECK(tag_list() == "en-us");
}

TEST_CASE("every catalog message carries balanced inline markup") {
  // The messages are rendered with the inline markup layer the renderer
  // ships (code spans, strong, emphasis), so a marker left open in a
  // message would swallow the rest of the line. The catalog is the one
  // place this can be enforced for every language in one place.
  const std::array<i18n::Entry, KEY_COUNT> entries =
      i18n::entries(Language::EnUs);
  for (const i18n::Entry& entry : entries) {
    bool in_code = false;
    bool in_strong = false;
    bool in_em = false;
    const std::string_view text = entry.text;
    for (usize i = 0; i < text.size();) {
      const char c = text[i];
      if (c == '\\' && i + 1 < text.size()) {
        i += 2;
        continue;
      }
      if (c == '`') {
        in_code = !in_code;
        ++i;
        continue;
      }
      if (in_code) {
        ++i;
        continue;
      }
      if (c == '*') {
        if (i + 1 < text.size() && text[i + 1] == '*') {
          in_strong = !in_strong;
          i += 2;
          continue;
        }
        in_em = !in_em;
        ++i;
        continue;
      }
      ++i;
    }
    INFO("message ", static_cast<u32>(entry.key), ": ", text);
    CHECK(!in_code);
    CHECK(!in_strong);
    CHECK(!in_em);
  }
}

TEST_CASE("every catalog has one entry per key, in key order") {
  static_assert(detail::is_canonical(detail::EnUs::ENTRIES));
  const std::array<i18n::Entry, KEY_COUNT> entries =
      i18n::entries(Language::EnUs);
  CHECK(entries.size() == KEY_COUNT);
  for (u16 i = 0; i < KEY_COUNT; ++i) {
    CHECK(entries[i].key == static_cast<Key>(i));
  }
}

TEST_CASE("a message with no placeholders renders as itself") {
  CHECK(text<Key::LexerInvalidCharacter>(Language::EnUs) ==
        "Invalid character");
  CHECK(format<Key::LexerInvalidNumber>(Language::EnUs) ==
        "Invalid number literal");
}

}  // namespace

}  // namespace i18n
