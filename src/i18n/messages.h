// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <array>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include "debug/fatal.h"
#include "fmt/core.h"
#include "fmt/format.h"
#include "fpag/base/numeric.h"
#include "i18n/language.h"
#include "i18n/messages.def"

namespace i18n {

// One identity per message in the catalog, named by the message and not
// by the code it is reported under. The ordinal is an index into every
// catalog, so nothing outside this module depends on which one a
// message got. Sixteen bits because the catalog outgrows a byte: every
// message the compiler prints and every message the cli renders is one
// ordinal, and a catalog of a few hundred entries is the design.
enum class Key : u16 {
#define ALCY_I18N_ENUMERATOR(Name, Severity, Stage, Text) Name,
  ALCY_I18N_FOREACH_KEY_EN_US(ALCY_I18N_ENUMERATOR)
#undef ALCY_I18N_ENUMERATOR
      Count,
};

inline constexpr u16 KEY_COUNT = static_cast<u16>(Key::Count);

// One row of a catalog: the key and the text it has in one language.
// A caller that walks every message (the usage table, a test over the
// catalog) iterates these instead of instantiating one function per
// key.
struct Entry {
  Key key;
  std::string_view text;
};

namespace detail {

#define ALCY_I18N_ENTRY(Name, Severity, Stage, Text) Entry{Key::Name, Text},

// One catalog per language, generated from that language's list: the
// one table every message text lives in, in key order. The text of one
// message is an index into the table, not a case of a switch, so a
// catalog that grows does not grow the compile-time work of the calls
// that read it.
#define ALCY_I18N_CATALOG(LanguageValue, Catalog, LIST)       \
  struct Catalog {                                            \
    static constexpr std::array<Entry, KEY_COUNT> ENTRIES = { \
        LIST(ALCY_I18N_ENTRY)};                               \
    static consteval std::array<Entry, KEY_COUNT> entries() { \
      return ENTRIES;                                         \
    }                                                         \
    template <Key K>                                          \
    static consteval std::string_view text() {                \
      return ENTRIES[static_cast<u16>(K)].text;               \
    }                                                         \
  };

// The languages the catalogs cover, in enum order. The runtime switch,
// the tag table, and the cli's choice list all walk this one list.
#define ALCY_I18N_FOREACH_LANGUAGE(F) \
  F(Language::EnUs, EnUs, ALCY_I18N_FOREACH_KEY_EN_US)

ALCY_I18N_FOREACH_LANGUAGE(ALCY_I18N_CATALOG)

// A catalog that is not one entry per key, in key order, hands a
// caller another message's text, which is a wrong message rather than
// a missing one.
template <usize N>
consteval bool is_canonical(const std::array<Entry, N>& entries) {
  for (usize i = 0; i < N; ++i) {
    if (entries[i].key != static_cast<Key>(i)) {
      return false;
    }
  }
  return true;
}

static_assert(is_canonical(EnUs::entries()));

// A message rendered without arguments has nothing to fill in: the
// empty-argument format string parses the text and rejects a
// placeholder that no argument can satisfy.
consteval void require_no_arguments(std::string_view text) {
  const fmt::format_string<> format(text);
  (void)format;
}

}  // namespace detail

// The text of a message that takes no arguments, in one language. A
// message with a placeholder does not compile here: the caller would
// print the placeholder.
template <Key K>
std::string_view text(Language language) {
  switch (language) {
#define ALCY_I18N_TEXT_IN(LanguageValue, Catalog, LIST)       \
  case LanguageValue:                                         \
    detail::require_no_arguments(detail::Catalog::text<K>()); \
    return detail::Catalog::text<K>();
    ALCY_I18N_FOREACH_LANGUAGE(ALCY_I18N_TEXT_IN)
#undef ALCY_I18N_TEXT_IN
    default: UNREACHABLE();
  }
}

// The catalog text itself, with no format-string check. For a table that
// holds every message, diagnostics with placeholders included: the
// placeholders stay as text until a caller composes the message.
template <Key K>
std::string_view raw_text(Language language) {
  switch (language) {
#define ALCY_I18N_RAW_IN(LanguageValue, Catalog, LIST) \
  case LanguageValue: return detail::Catalog::text<K>();
    ALCY_I18N_FOREACH_LANGUAGE(ALCY_I18N_RAW_IN)
#undef ALCY_I18N_RAW_IN
    default: UNREACHABLE();
  }
}

// Composes a message in one language into out, which is anything fmt can
// format into. Every catalog's format string for K is parsed against
// Args... at compile time, so a translation that lost a placeholder or
// retyped one is a build error rather than a diagnostic printed with a
// hole in it.
template <Key K, typename OutputIt, typename... Args>
void format_to(OutputIt&& out, Language language, Args&&... args) {
  switch (language) {
#define ALCY_I18N_FORMAT_IN(LanguageValue, Catalog, LIST)                   \
  case LanguageValue:                                                       \
    fmt::format_to(out,                                                     \
                   fmt::format_string<Args...>(detail::Catalog::text<K>()), \
                   std::forward<Args>(args)...);                            \
    return;
    ALCY_I18N_FOREACH_LANGUAGE(ALCY_I18N_FORMAT_IN)
#undef ALCY_I18N_FORMAT_IN
    default: UNREACHABLE();
  }
}

// The catalog of one language, in key order: the one table every
// message text lives in. A caller that walks every message (the usage
// table, a test over the catalog) iterates this instead of
// instantiating one function per key.
inline std::array<Entry, KEY_COUNT> entries(Language language) {
  switch (language) {
#define ALCY_I18N_ENTRIES_IN(LanguageValue, Catalog, LIST) \
  case LanguageValue: return detail::Catalog::entries();
    ALCY_I18N_FOREACH_LANGUAGE(ALCY_I18N_ENTRIES_IN)
#undef ALCY_I18N_ENTRIES_IN
    default: UNREACHABLE();
  }
}

// The same message as a string, for a caller that renders it instead of
// appending it: the cli report, and the text a parser is built with.
template <Key K, typename... Args>
std::string format(Language language, Args&&... args) {
  fmt::memory_buffer out;
  format_to<K>(std::back_inserter(out), language, std::forward<Args>(args)...);
  return std::string(out.data(), out.size());
}

#undef ALCY_I18N_FOREACH_LANGUAGE
#undef ALCY_I18N_CATALOG
#undef ALCY_I18N_ENTRY
#undef ALCY_I18N_TEXT_CASE

}  // namespace i18n
