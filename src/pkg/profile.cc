// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/profile.h"

#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "diag/bag.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/messages.h"
#include "opt/features.h"
#include "opt/options.h"
#include "pkg/arena_copy.h"
#include "source/source.h"

// clang-format off
// Umbrella header provides the .inl implementations; keep it whole.
#include "toml++/toml.hpp"  // IWYU pragma: keep
// Other headers must be included after toml.hpp
#include "toml++/impl/node.hpp"
#include "toml++/impl/parse_error.hpp"
#include "toml++/impl/parse_result.hpp"
#include "toml++/impl/parser.hpp"
#include "toml++/impl/table.hpp"
#include "pkg/diag_code.h"
// clang-format on

namespace pkg {

namespace {

// Reads one table's keys. Unknown keys and mistyped known keys are both
// errors, as in every other configuration file.
base::Result<ProfileSettings, diag::Reported> parse_settings(
    const toml::table& table,
    std::string_view filename,
    diag::DiagBag& bag,
    mem::Arena& arena) {
  ProfileSettings settings;
  std::vector<opt::OptOverride> opt_overrides;
  for (const auto& [key, node] : table) {
    const std::string_view name = key.str();
    if (name == "optimize") {
      const auto flag = node.value<bool>();
      if (!flag.has_value()) {
        const u32 index = bag.emit<i18n::Key::PkgProfileOptimizeNotBool>(
            DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.optimize = *flag;
    } else if (name == "on-panic") {
      const auto text = node.value<std::string_view>();
      const std::optional<OnPanic> value =
          text.has_value() ? on_panic_from_name(*text) : std::nullopt;
      if (!value.has_value()) {
        const u32 index = bag.emit<i18n::Key::PkgProfileOnPanicUnknown>(
            DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.on_panic = *value;
    } else if (name == "overflow-checks") {
      const auto flag = node.value<bool>();
      if (!flag.has_value()) {
        const u32 index = bag.emit<i18n::Key::PkgProfileOverflowChecksNotBool>(
            DiagCode::ProfileSemanticError, filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      settings.overflow_checks = *flag;
    } else if (name == "opt") {
      if (!node.is_table()) {
        bag.emit<i18n::Key::PkgProfileOptNotTable>(
            DiagCode::ProfileSemanticError, filename);
        return base::make_err(diag::Reported{});
      }
      for (const auto& [feature_key, feature_node] : *node.as_table()) {
        const std::string_view feature_name = feature_key.str();
        const std::optional<opt::Feature> feature =
            opt::feature_from_name(feature_name);
        if (!feature.has_value()) {
          bag.emit<i18n::Key::PkgProfileUnknownKey>(
              DiagCode::ProfileSemanticError, filename, feature_name);
          return base::make_err(diag::Reported{});
        }
        const std::optional<bool> flag = feature_node.value<bool>();
        if (!flag.has_value()) {
          bag.emit<i18n::Key::PkgProfileOptNotBool>(
              DiagCode::ProfileSemanticError, filename, feature_name);
          return base::make_err(diag::Reported{});
        }
        opt_overrides.push_back(
            opt::OptOverride{.feature = *feature, .on = *flag});
      }
    } else {
      bag.emit<i18n::Key::PkgProfileUnknownKey>(DiagCode::ProfileSemanticError,
                                                filename, name);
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

std::optional<OnPanic> on_panic_from_name(std::string_view name) {
  if (name == "abort") {
    return OnPanic::Abort;
  }
  if (name == "backtrace") {
    return OnPanic::Backtrace;
  }
  return std::nullopt;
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
                                                     source::FileId /*file*/,
                                                     diag::DiagBag& bag,
                                                     mem::Arena& arena) {
  toml::parse_result result = toml::parse(bytes, filename);
  if (!result) {
    // The profile file is read without a source location, so the
    // message names the file rather than pointing into it.
    const toml::parse_error& error = result.error();
    const u32 index = bag.emit<i18n::Key::PkgProfileTomlSyntaxError>(
        DiagCode::ProfileSyntaxError, filename, error.description());
    (void)index;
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
      const u32 index = bag.emit<i18n::Key::PkgProfileKeyNotTable>(
          DiagCode::ProfileSemanticError, filename, key.str());
      (void)index;
      return base::make_err(diag::Reported{});
    }
    base::Result<ProfileSettings, diag::Reported> settings =
        parse_settings(*node.as_table(), filename, bag, arena);
    if (settings.is_err()) {
      return base::make_err(diag::Reported{});
    }
    tables[filled++] = ProfileTable{.name = copy_str(arena, key.str()),
                                    .settings = std::move(settings).unwrap()};
  }
  const std::span<const ProfileTable> declared{tables, filled};
  return base::make_ok(Profiles{.tables = declared});
}

}  // namespace pkg
