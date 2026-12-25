// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pkg/toolchain.h"

#include <optional>
#include <string_view>

#include "diag/bag.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/suggest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/mem/arena.h"
#include "i18n/messages.h"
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

std::optional<diag::Origin> optional_text_origin(std::string_view bytes,
                                                 source::FileId file,
                                                 const toml::node& node) {
  if (file == source::UNKNOWN_FILE) {
    return std::nullopt;
  }
  return diag::text_origin(toml_span(bytes, file, node.source()));
}

template <i18n::Key K, typename Id, typename... Args>
u32 emit_toolchain(diag::DiagBag& bag,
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
u32 emit_toolchain(diag::DiagBag& bag,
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

}  // namespace

base::Result<Toolchain, diag::Reported> parse_toolchain(
    std::string_view bytes,
    std::string_view filename,
    source::FileId file,
    diag::DiagBag& bag,
    mem::Arena& arena) {
  toml::parse_result result = toml::parse(bytes, filename);
  if (!result) {
    const toml::parse_error& error = result.error();
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::PkgToolchainTomlSyntaxError>(
            DiagCode::ToolchainSyntaxError, filename, error.description());
    if (file != source::UNKNOWN_FILE) {
      builder.primary(toml_span(bytes, file, error.source()));
    }
    (void)builder.emit();
    return base::make_err(diag::Reported{});
  }
  const toml::table& root = result.table();
  std::string_view linker;
  const toml::array* link_args = nullptr;
  bool freestanding = false;
  for (const auto& [key, node] : root) {
    const std::string_view name = key.str();
    if (name == "freestanding") {
      const auto flag = node.value<bool>();
      if (!flag.has_value()) {
        const u32 index =
            emit_toolchain<i18n::Key::PkgToolchainFreestandingNotBool>(
                bag, bytes, file, node, DiagCode::ToolchainSemanticError,
                filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      freestanding = *flag;
      continue;
    } else if (name == "linker") {
      const auto text = node.value<std::string_view>();
      if (!text.has_value()) {
        const u32 index =
            emit_toolchain<i18n::Key::PkgToolchainLinkerNotAString>(
                bag, bytes, file, node, DiagCode::ToolchainSemanticError,
                filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      linker = copy_str(arena, *text);
      continue;
    } else if (name == "link-args") {
      if (!node.is_array()) {
        const u32 index =
            emit_toolchain<i18n::Key::PkgToolchainLinkArgsNotStrings>(
                bag, bytes, file, node, DiagCode::ToolchainSemanticError,
                filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      link_args = node.as_array();
    } else {
      constexpr std::string_view TOOLCHAIN_KEYS[] = {"freestanding", "linker",
                                                     "link-args"};
      if (file == source::UNKNOWN_FILE) {
        const u32 index = bag.emit<i18n::Key::PkgToolchainUnknownKey>(
            DiagCode::ToolchainSemanticError, filename, name);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      const diag::Span key_span = toml_key_span(bytes, file, key, node);
      const u32 index =
          diag::emit_did_you_mean<i18n::Key::PkgToolchainUnknownKey,
                                  i18n::Key::PkgDidYouMean>(
              bag, DiagCode::ToolchainSemanticError, key_span,
              text::best_match(name, TOOLCHAIN_KEYS), key_span, filename, name);
      (void)index;
      return base::make_err(diag::Reported{});
    }
  }

  // One block in the arena, like every other string this returns, so the
  // result outlives the parse's own buffers.
  const usize count = link_args == nullptr ? 0 : link_args->size();
  std::string_view* args = nullptr;
  if (count > 0) {
    args = static_cast<std::string_view*>(arena.alloc(
        sizeof(std::string_view) * count, alignof(std::string_view)));
  }
  u32 filled = 0;
  if (link_args != nullptr) {
    for (const toml::node& entry : *link_args) {
      const auto text = entry.value<std::string_view>();
      if (!text.has_value()) {
        const u32 index =
            emit_toolchain<i18n::Key::PkgToolchainLinkArgsNotStrings>(
                bag, bytes, file, entry, DiagCode::ToolchainSemanticError,
                filename);
        (void)index;
        return base::make_err(diag::Reported{});
      }
      args[filled++] = copy_str(arena, *text);
    }
  }
  return base::make_ok(Toolchain{
      .linker = linker,
      .link_args = {args, filled},
      .freestanding = freestanding,
      .linker_origin =
          root.find("linker") == root.end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(bytes, file, root.find("linker")->second),
      .link_args_origin =
          root.find("link-args") == root.end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(bytes, file,
                                     root.find("link-args")->second),
      .freestanding_origin =
          root.find("freestanding") == root.end()
              ? std::optional<diag::Origin>(std::nullopt)
              : optional_text_origin(bytes, file,
                                     root.find("freestanding")->second)});
}

}  // namespace pkg
