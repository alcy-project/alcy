// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/profile.h"

#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/messages.h"
#include "opt/features.h"
#include "opt/options.h"
#include "pkg/arena_copy.h"
#include "pkg/toml_span.h"
#include "source/source.h"
#include "text/suggest.h"

// clang-format off
// Umbrella header provides the .inl implementations; keep it whole.
#include "toml++/toml.hpp"  // IWYU pragma: keep
// Other headers must be included after toml.hpp
#include "toml++/impl/key.hpp"
#include "toml++/impl/node.hpp"
#include "toml++/impl/parse_error.hpp"
#include "toml++/impl/parse_result.hpp"
#include "toml++/impl/parser.hpp"
#include "toml++/impl/table.hpp"
#include "pkg/diag_code.h"
// clang-format on

namespace pkg {

namespace {

template <i18n::Key K, typename Id, typename... Args>
u32 emit_profile(diag::DiagBag& bag,
                 std::string_view bytes,
                 source::FileId file,
                 const toml::node& node,
                 Id id,
                 Args&&... args) {
  diag::DiagnosticBuilder builder =
      bag.build<K>(id, std::forward<Args>(args)...);
  if (file != source::UNKNOWN_FILE) {
    builder.primary(toml_span(bytes, file, node.source()));
  }
  return builder.emit();
}

template <i18n::Key K, typename Id, typename... Args>
u32 emit_profile_key(diag::DiagBag& bag,
                     std::string_view bytes,
                     source::FileId file,
                     const toml::key& key,
                     const toml::node& node,
                     Id id,
                     Args&&... args) {
  diag::DiagnosticBuilder builder =
      bag.build<K>(id, std::forward<Args>(args)...);
  if (file != source::UNKNOWN_FILE) {
    builder.primary(toml_key_span(bytes, file, key, node));
  }
  return builder.emit();
}

// The same key diagnostic, with a quick-fix rewriting the key to the
// closest entry of `known` when one is close enough.
template <i18n::Key K, typename Id, typename... Args>
u32 emit_profile_key_suggestion(diag::DiagBag& bag,
                                std::string_view bytes,
                                source::FileId file,
                                const toml::key& key,
                                const toml::node& node,
                                std::optional<std::string_view> candidate,
                                Id id,
                                Args&&... args) {
  if (file == source::UNKNOWN_FILE) {
    return bag.emit<K>(id, std::forward<Args>(args)...);
  }
  const diag::Span key_span = toml_key_span(bytes, file, key, node);
  return diag::emit_did_you_mean<K, i18n::Key::PkgDidYouMean>(
      bag, id, key_span, candidate, key_span, std::forward<Args>(args)...);
}

// Reads one table's keys. Unknown keys and mistyped known keys are both
// errors, as in every other configuration file.
base::Result<ProfileSettings, diag::Reported> parse_settings(
    const toml::table& table,
    std::string_view bytes,
    source::FileId file,
    std::string_view filename,
    diag::DiagBag& bag,
    mem::Arena& arena) {
  ProfileSettings settings;
  std::vector<opt::OptOverride> opt_overrides;
  for (const auto& [key, node] : table) {
    const std::string_view name = key.str();
    if (name == "on-panic") {
      const auto text = node.value<std::string_view>();
      const std::optional<OnPanic> value =
          text.has_value() ? on_panic_from_name(*text) : std::nullopt;
      if (!value.has_value()) {
        const u32 index = emit_profile<i18n::Key::PkgProfileOnPanicUnknown>(
            bag, bytes, file, node, DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.on_panic = *value;
    } else if (name == "overflow-checks") {
      const auto flag = node.value<bool>();
      if (!flag.has_value()) {
        const u32 index =
            emit_profile<i18n::Key::PkgProfileOverflowChecksNotBool>(
                bag, bytes, file, node, DiagCode::ProfileSemanticError,
                filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.overflow_checks = *flag;
    } else if (name == "opt-level") {
      const auto text = node.value<std::string_view>();
      const std::optional<opt::OptLevel> value =
          text.has_value() ? opt::opt_level_from_name(*text) : std::nullopt;
      if (!value.has_value()) {
        const u32 index = emit_profile<i18n::Key::PkgProfileOptLevelUnknown>(
            bag, bytes, file, node, DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.opt_level = *value;
    } else if (name == "debug-info") {
      const auto text = node.value<std::string_view>();
      const std::optional<DebugInfoLevel> value =
          text.has_value() ? debug_info_from_name(*text) : std::nullopt;
      if (!value.has_value()) {
        const u32 index = emit_profile<i18n::Key::PkgProfileDebugInfoUnknown>(
            bag, bytes, file, node, DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.debug_info = *value;
    } else if (name == "asserts") {
      const auto flag = node.value<bool>();
      if (!flag.has_value()) {
        const u32 index = emit_profile<i18n::Key::PkgProfileAssertsNotBool>(
            bag, bytes, file, node, DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.asserts = *flag;
    } else if (name == "backend") {
      const auto text = node.value<std::string_view>();
      const std::optional<ProfileBackend> value =
          text.has_value() ? profile_backend_from_name(*text) : std::nullopt;
      if (!value.has_value()) {
        const u32 index = emit_profile<i18n::Key::PkgProfileBackendUnknown>(
            bag, bytes, file, node, DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.backend = *value;
    } else if (name == "opt") {
      if (!node.is_table()) {
        (void)emit_profile<i18n::Key::PkgProfileOptNotTable>(
            bag, bytes, file, node, DiagCode::ProfileSemanticError, filename);
        return base::make_err(diag::Reported{});
      }
      for (const auto& [feature_key, feature_node] : *node.as_table()) {
        const std::string_view feature_name = feature_key.str();
        const std::optional<opt::Feature> feature =
            opt::feature_from_name(feature_name);
        if (!feature.has_value()) {
          std::vector<std::string_view> feature_names;
          feature_names.reserve(opt::FEATURES.size());
          for (const opt::FeatureInfo& entry : opt::FEATURES) {
            feature_names.push_back(entry.spelling);
          }
          (void)emit_profile_key_suggestion<i18n::Key::PkgProfileUnknownKey>(
              bag, bytes, file, feature_key, feature_node,
              text::best_match(feature_name, feature_names),
              DiagCode::ProfileSemanticError, filename, feature_name);
          return base::make_err(diag::Reported{});
        }
        const std::optional<bool> flag = feature_node.value<bool>();
        if (!flag.has_value()) {
          (void)emit_profile<i18n::Key::PkgProfileOptNotBool>(
              bag, bytes, file, feature_node, DiagCode::ProfileSemanticError,
              filename, feature_name);
          return base::make_err(diag::Reported{});
        }
        opt_overrides.push_back(
            opt::OptOverride{.feature = *feature, .on = *flag});
      }
    } else {
      constexpr std::string_view PROFILE_KEYS[] = {
          "opt-level", "on-panic", "overflow-checks", "debug-info", "asserts",
          "backend",   "opt"};
      (void)emit_profile_key_suggestion<i18n::Key::PkgProfileUnknownKey>(
          bag, bytes, file, key, node, text::best_match(name, PROFILE_KEYS),
          DiagCode::ProfileSemanticError, filename, name);
      return base::make_err(diag::Reported{});
    }
  }
  if (!opt_overrides.empty()) {
    opt::OptOverride* copied = static_cast<opt::OptOverride*>(
        arena.alloc(sizeof(opt::OptOverride) * opt_overrides.size(),
                    alignof(opt::OptOverride)));
    for (usize i = 0; i < opt_overrides.size(); ++i) {
      copied[i] = opt_overrides[i];
    }
    settings.opt_overrides = {copied, opt_overrides.size()};
  }
  return base::make_ok(settings);
}

}  // namespace

std::string_view on_panic_name(OnPanic behavior) {
  switch (behavior) {
    case OnPanic::Abort: return "abort";
    case OnPanic::Backtrace: return "backtrace";
  }
  return "abort";
}

std::optional<OnPanic> on_panic_from_name(std::string_view name) {
  if (name == "abort") {
    return OnPanic::Abort;
  }
  if (name == "backtrace") {
    return OnPanic::Backtrace;
  }
  return std::nullopt;
}

std::optional<DebugInfoLevel> debug_info_from_name(std::string_view name) {
  if (name == "off") {
    return DebugInfoLevel::Off;
  }
  if (name == "line") {
    return DebugInfoLevel::Line;
  }
  if (name == "full") {
    return DebugInfoLevel::Full;
  }
  return std::nullopt;
}

std::string_view debug_info_name(DebugInfoLevel level) {
  switch (level) {
    case DebugInfoLevel::Off: return "off";
    case DebugInfoLevel::Line: return "line";
    case DebugInfoLevel::Full: return "full";
  }
  return "off";
}

std::optional<u8> sanitizer_from_name(std::string_view name) {
  if (name == "address") {
    return SanitizeAddress;
  }
  if (name == "undefined") {
    return SanitizeUndefined;
  }
  return std::nullopt;
}

std::optional<ProfileBackend> profile_backend_from_name(std::string_view name) {
  if (name == "auto") {
    return ProfileBackend::Auto;
  }
  if (name == "llvm") {
    return ProfileBackend::Llvm;
  }
  if (name == "direct") {
    return ProfileBackend::Direct;
  }
  return std::nullopt;
}

std::string_view profile_backend_name(ProfileBackend backend) {
  switch (backend) {
    case ProfileBackend::Auto: return "auto";
    case ProfileBackend::Llvm: return "llvm";
    case ProfileBackend::Direct: return "direct";
  }
  return "auto";
}

std::optional<OnOff> on_off_from_name(std::string_view name) {
  if (name == "on") {
    return OnOff::On;
  }
  if (name == "off") {
    return OnOff::Off;
  }
  return std::nullopt;
}

base::Result<Profiles, diag::Reported> parse_profile(std::string_view bytes,
                                                     std::string_view filename,
                                                     source::FileId file,
                                                     diag::DiagBag& bag,
                                                     mem::Arena& arena) {
  toml::parse_result result = toml::parse(bytes, filename);
  if (!result) {
    const toml::parse_error& error = result.error();
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::PkgProfileTomlSyntaxError>(
            DiagCode::ProfileSyntaxError, filename, error.description());
    if (file != source::UNKNOWN_FILE) {
      builder.primary(toml_span(bytes, file, error.source()));
    }
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  const toml::table& root = result.table();
  ProfileTable* tables = nullptr;
  if (!root.empty()) {
    tables = static_cast<ProfileTable*>(
        arena.alloc(sizeof(ProfileTable) * root.size(), alignof(ProfileTable)));
  }
  u32 filled = 0;
  for (const auto& [key, node] : root) {
    if (!node.is_table()) {
      const u32 index = emit_profile<i18n::Key::PkgProfileKeyNotTable>(
          bag, bytes, file, node, DiagCode::ProfileSemanticError, filename,
          key.str());
      (void)index;
      return base::make_err(diag::Reported{});
    }
    base::Result<ProfileSettings, diag::Reported> settings =
        parse_settings(*node.as_table(), bytes, file, filename, bag, arena);
    if (settings.is_err()) {
      return base::make_err(diag::Reported{});
    }
    std::optional<diag::Origin> origin;
    if (file != source::UNKNOWN_FILE) {
      origin = diag::text_origin(toml_span(bytes, file, node.source()));
    }
    tables[filled++] = ProfileTable{.name = copy_str(arena, key.str()),
                                    .settings = std::move(settings).unwrap(),
                                    .origin = origin};
  }
  const std::span<const ProfileTable> declared{tables, filled};
  return base::make_ok(Profiles{.tables = declared});
}

}  // namespace pkg
