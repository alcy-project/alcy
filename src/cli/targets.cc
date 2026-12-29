// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "cli/targets.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cli/cli_config.h"
#include "codegen/target.h"
#include "diag/bag.h"
#include "fpag/mem/arena.h"
#include "ir/type.h"
#include "path/path.h"
#include "pipeline/pipeline_context.h"
#include "pkg/manifest.h"
#include "source/source.h"
#include "target/target.h"

namespace cli {

namespace {

TargetSpec host_spec() {
  const codegen::Target host = codegen::host_target();
  const u32 width = host.width == ir::PointerWidth::W32 ? 32 : 64;
  return TargetSpec{std::string(host.triple), width};
}

}  // namespace

std::vector<TargetSpec> resolve_invocation_targets(
    const CliConfig& config,
    pipeline::PipelineContext& context) {
  std::vector<TargetSpec> out;
  const auto push = [&out](std::string_view triple) {
    TargetSpec spec;
    if (triple == "host") {
      spec = host_spec();
    } else if (const target::Descriptor* d = target::find(triple)) {
      spec.triple = d->triple;
      spec.width = d->width_bits;
    } else {
      return;
    }
    for (const TargetSpec& existing : out) {
      if (existing.triple == spec.triple) {
        return;
      }
    }
    out.push_back(std::move(spec));
  };
  for (const std::string& triple : config.target_list) {
    push(triple);
  }
  if (config.all_targets) {
    // Every root's manifest answers in turn; the union is the run's
    // set, and a triple two roots both name runs once.
    bool declared = false;
    for (const std::string_view raw : config.roots()) {
      base::Result<path::Path, path::PathError> root_result =
          path::Path::from_native(raw.empty() ? std::string_view{"."} : raw);
      if (root_result.is_err()) {
        continue;
      }
      const path::Path manifest_path =
          std::move(root_result).unwrap().join(pkg::MANIFEST_FILE_NAME);
      base::Result<source::FileId, source::SourceError> loaded =
          context.sources.load(manifest_path.as_view());
      if (loaded.is_err()) {
        continue;
      }
      const source::FileId file = std::move(loaded).unwrap();
      const std::optional<std::string_view> bytes = context.sources.bytes(file);
      if (!bytes.has_value()) {
        continue;
      }
      if (pkg::probe_manifest_kind(*bytes) == pkg::ManifestKind::Project) {
        // A project declares nothing; the default set is what it gets.
        for (const std::string_view triple : target::DEFAULT_CHECK_TARGETS) {
          push(triple);
        }
        declared = true;
        continue;
      }
      mem::Arena arena;
      arena.reserve(1u << 20);
      diag::DiagBag throwaway(arena, context.bag.language());
      base::Result<pkg::PackageManifest, diag::Reported> parsed =
          pkg::parse_manifest(*bytes, pkg::MANIFEST_FILE_NAME, file, throwaway,
                              arena);
      if (parsed.is_err()) {
        continue;
      }
      const pkg::PackageManifest manifest = std::move(parsed).unwrap();
      if (manifest.target_count == 0) {
        // The manifest named nothing; the toolchain default set is
        // what `--all-targets` means in that case.
        for (const std::string_view triple : target::DEFAULT_CHECK_TARGETS) {
          push(triple);
        }
      } else {
        for (u32 i = 0; i < manifest.target_count; ++i) {
          push(manifest.targets[i]);
        }
      }
      declared = true;
    }
    if (declared) {
      return out;
    }
    // Every manifest was broken or missing: nothing to add. With no
    // explicit `--target`, the fallback below yields the host alone,
    // so the diagnostic the pipeline reports is not repeated once per
    // target.
  }
  if (out.empty()) {
    out.push_back(host_spec());
  }
  return out;
}

}  // namespace cli
