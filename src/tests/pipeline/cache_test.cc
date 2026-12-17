// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/cache.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/hash.h"
#include "diag/bag.h"
#include "doctest/doctest.h"
#include "fpag/base/result.h"
#include "fpag/io/io_util.h"
#include "fpag/io/temp_dir.h"
#include "i18n/language.h"
#include "ir/write_input.h"
#include "opt/options.h"
#include "pipeline/artifact.h"
#include "pipeline/build.h"
#include "pipeline/build_plan.h"
#include "pipeline/emit_mode.h"
#include "pipeline/pipeline_context.h"
#include "pipeline/profile.h"

namespace pipeline {

namespace {

constexpr std::string_view MANIFEST =
    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"*\"]\n\n"
    "[[bin]]\nname = \"app\"\npath = \"main.al\"\n";
constexpr std::string_view PROGRAM = "fn main() -> i32 {\n  ret 0\n}\n";
constexpr std::string_view PROGRAM_CHANGED = "fn main() -> i32 {\n  ret 1\n}\n";

// Two targets in one package, with names of their own so their default
// outputs do not collide.
constexpr std::string_view LIB_BIN_MANIFEST =
    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\", \"lib\"]\n\n"
    "[dependencies]\n\"alcy/std/core\" = {}\n\n"
    "[lib]\nname = \"math\"\npath = \"lib.al\"\n\n"
    "[[bin]]\nname = \"app\"\npath = \"main.al\"\n";

constexpr std::string_view DEP_MANIFEST =
    "[package]\nname = \"dep\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"lib\"]\n\n"
    "[dependencies]\n\"alcy/std/core\" = {}\n\n"
    "[lib]\npath = \"lib.al\"\n";

constexpr std::string_view APP_WITH_DEP_MANIFEST =
    "[package]\nname = \"app\"\nversion = \"0.1.0\"\nlicense = \"\"\n\n"
    "[modules]\ninclude = [\"main\"]\n\n"
    "[dependencies]\n\"alcy/std/core\" = {}\n"
    "dep = { path = \"../dep\" }\n\n"
    "[[bin]]\nname = \"app\"\npath = \"main.al\"\n";

struct Built {
  bool ok = false;
  CacheOutcome outcome = CacheOutcome::Off;
  std::string bytes;
};

// Builds one package in `dir` with a fresh context, the way a second
// invocation would: nothing carries over except the output directory.
Built build_in(io::TempDir& dir, std::string_view rel, bool no_cache) {
  Built built;
  PipelineContext ctx{i18n::Language::EnUs};
  ctx.no_cache = no_cache;
  base::Result<ManifestProbe, diag::Reported> probe =
      require_package_manifest(ctx, dir.join(rel), false);
  if (probe.is_err()) {
    return built;
  }
  ManifestProbe found = std::move(probe).unwrap();
  base::Result<pipeline::BuildResult, diag::Reported> res =
      build_package(ctx, found.root, found.manifest, found.manifest_name, "",
                    BuildPlan{}, EmitMode::IrBinary);
  if (res.is_err() || ctx.bag.has_errors()) {
    return built;
  }
  built.ok = true;
  built.outcome = ctx.cache_outcome;
  built.bytes = io::read_file(std::move(res).unwrap().output_path);
  return built;
}

Built build_once(io::TempDir& dir, bool no_cache) {
  return build_in(dir, "proj", no_cache);
}

// Builds one package the way a command does: the configuration beside the
// package is read into the context before any target is walked, as every
// command reads it, and the build starts from there.
Built build_configured(io::TempDir& dir, std::string_view rel) {
  Built built;
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<ManifestProbe, diag::Reported> probe =
      require_package_manifest(ctx, dir.join(rel), false);
  if (probe.is_err()) {
    return built;
  }
  ManifestProbe found = std::move(probe).unwrap();
  if (load_profiles(ctx, found.root).is_err() ||
      load_toolchain(ctx, found.root).is_err()) {
    return built;
  }
  base::Result<pipeline::BuildResult, diag::Reported> res =
      build_package(ctx, found.root, found.manifest, found.manifest_name, "",
                    BuildPlan{}, EmitMode::IrBinary);
  if (res.is_err() || ctx.bag.has_errors()) {
    return built;
  }
  built.ok = true;
  built.outcome = ctx.cache_outcome;
  built.bytes = io::read_file(std::move(res).unwrap().output_path);
  return built;
}

bool write_package(io::TempDir& dir, std::string_view program) {
  return dir.write_file("proj/alcy.toml", MANIFEST) &&
         dir.write_file("proj/main.al", program);
}

TEST_CASE("A test run and a build take different cache entries") {
  // The mode steers the tree the parser lowers, so it belongs in the key
  // even where the file table happens to agree between the two commands.
  CacheInputs inputs{
      .files = ir::FileTable{},
      .compiler_version = "v",
      .manifest = "m",
      .triple = "t",
      .target_name = "app",
      .summary_digests = {},
  };
  inputs.testing = false;
  const base::Digest128 build = cache_key(inputs);
  inputs.testing = true;
  const base::Digest128 test = cache_key(inputs);
  CHECK(build != test);
}

TEST_CASE("A run's lowering takes the entry a build stored") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_run_test_");
  CHECK(write_package(dir, PROGRAM));
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<ManifestProbe, diag::Reported> probe =
      require_package_manifest(ctx, dir.join("proj"), false);
  CHECK(probe.is_ok());
  if (probe.is_err()) {
    return;
  }
  ManifestProbe found = std::move(probe).unwrap();
  // The build lowers the executable and stores it.
  CHECK(build_package(ctx, found.root, found.manifest, found.manifest_name, "",
                      BuildPlan{}, EmitMode::Executable)
            .is_ok());
  CHECK(ctx.cache_outcome == CacheOutcome::Miss);

  // The front half a run walks is the one the build walked: the same
  // target in the same mode, so a run after a build rebuilds nothing. A
  // run names a scratch executable instead of an output path, which the
  // key does not read.
  base::Result<std::vector<Artifact>, diag::Reported> targets =
      resolve_artifacts(ctx, found.root, found.manifest, found.manifest_name,
                        ArtifactScope::BinOnly);
  CHECK(targets.is_ok());
  if (targets.is_err()) {
    return;
  }
  std::vector<Artifact> resolved = std::move(targets).unwrap();
  CHECK(resolved.size() == 1);
  if (resolved.empty()) {
    return;
  }
  ctx.cache_outcome = CacheOutcome::Off;
  const PlannedArtifact planned{&resolved.front(), EmitMode::Executable,
                                "scratch/app"};
  base::Result<lowering::LoweredPackage, diag::Reported> lowered =
      lower_target(ctx, planned, found.root, found.manifest, ctx.bag.size());
  CHECK(lowered.is_ok());
  CHECK(!ctx.bag.has_errors());
  CHECK(ctx.cache_outcome == CacheOutcome::Hit);
}

TEST_CASE("A second build hits the cache and answers the same bytes") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_hit_test_");
  CHECK(write_package(dir, PROGRAM));

  const Built first = build_once(dir, false);
  CHECK(first.ok);
  CHECK(first.outcome == CacheOutcome::Miss);
  CHECK(!first.bytes.empty());

  const Built second = build_once(dir, false);
  CHECK(second.ok);
  CHECK(second.outcome == CacheOutcome::Hit);
  CHECK(second.bytes == first.bytes);
}

TEST_CASE("A suite member's entry answers from the suite's cache") {
  // A member's artifacts belong to the suite, one directory per member
  // under the suite's out/. The fast lookup that answers before the
  // frontend runs has to ask that directory - the one the lowering
  // stores into - or a member looks up where nothing is ever written
  // and every build reports a miss the rebuild's speed contradicts.
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_suite_test_");
  constexpr std::string_view SUITE_MANIFEST =
      "[suite]\nname = \"pack\"\nlicense = \"\"\npackages = [\"one\", "
      "\"two\"]\n";
  const bool written =
      dir.write_file("suite/alcy.toml", SUITE_MANIFEST) &&
      dir.write_file("suite/one/alcy.toml",
                     "[package]\nname = \"pack/one\"\nversion = \"0.1.0\"\n"
                     "license = \"\"\n\n[modules]\ninclude = [\"*\"]\n\n"
                     "[[bin]]\nname = \"one\"\npath = \"main.al\"\n") &&
      dir.write_file("suite/one/main.al", PROGRAM) &&
      dir.write_file("suite/two/alcy.toml",
                     "[package]\nname = \"pack/two\"\nversion = \"0.1.0\"\n"
                     "license = \"\"\n\n[modules]\ninclude = [\"*\"]\n\n"
                     "[[bin]]\nname = \"two\"\npath = \"main.al\"\n") &&
      dir.write_file("suite/two/main.al", PROGRAM);
  CHECK(written);
  if (!written) {
    return;
  }

  // The first invocation, on its own context.
  {
    PipelineContext ctx{i18n::Language::EnUs};
    base::Result<ManifestProbe, diag::Reported> probe =
        require_package_manifest(ctx, dir.join("suite"), false);
    CHECK(probe.is_ok());
    if (probe.is_err()) {
      return;
    }
    ManifestProbe found = std::move(probe).unwrap();
    base::Result<pipeline::BuildResult, diag::Reported> first =
        build_suite(ctx, found.root, found.manifest, found.manifest_name, "",
                    BuildPlan{}, EmitMode::Executable);
    CHECK(first.is_ok());
    CHECK(ctx.cache_outcome == CacheOutcome::Miss);
  }

  // The second invocation, on a fresh context the way a second run
  // starts: nothing carries over but the output directory.
  {
    PipelineContext ctx{i18n::Language::EnUs};
    base::Result<ManifestProbe, diag::Reported> probe =
        require_package_manifest(ctx, dir.join("suite"), false);
    CHECK(probe.is_ok());
    if (probe.is_err()) {
      return;
    }
    ManifestProbe found = std::move(probe).unwrap();
    base::Result<pipeline::BuildResult, diag::Reported> second =
        build_suite(ctx, found.root, found.manifest, found.manifest_name, "",
                    BuildPlan{}, EmitMode::Executable);
    CHECK(second.is_ok());
    CHECK(ctx.cache_outcome == CacheOutcome::Hit);
  }
}

TEST_CASE("One member's warning does not keep another member's entry") {
  // The bag a suite build compiles into outlives one member: a warning
  // the first member emitted is still in it while the second compiles.
  // The store asks whether this member's build was quiet, measured
  // from where the member started, so a clean member caches even when
  // an earlier one did not.
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_quiet_test_");
  constexpr std::string_view NOISY =
      "fn f() -> i32 {\n  ret 1\n  ret 2\n}\n\nfn main() -> i32 {\n"
      "  ret f()\n}\n";
  const bool written = dir.write_file("noisy/alcy.toml", MANIFEST) &&
                       dir.write_file("noisy/main.al", NOISY) &&
                       dir.write_file("clean/alcy.toml", MANIFEST) &&
                       dir.write_file("clean/main.al", PROGRAM);
  CHECK(written);
  if (!written) {
    return;
  }

  // One context, the way one suite build has one bag.
  PipelineContext ctx{i18n::Language::EnUs};
  base::Result<ManifestProbe, diag::Reported> noisy_probe =
      require_package_manifest(ctx, dir.join("noisy"), false);
  CHECK(noisy_probe.is_ok());
  if (noisy_probe.is_err()) {
    return;
  }
  ManifestProbe noisy = std::move(noisy_probe).unwrap();
  CHECK(build_package(ctx, noisy.root, noisy.manifest, noisy.manifest_name, "",
                      BuildPlan{}, EmitMode::IrBinary)
            .is_ok());
  CHECK(ctx.bag.size() != 0);

  base::Result<ManifestProbe, diag::Reported> clean_probe =
      require_package_manifest(ctx, dir.join("clean"), false);
  CHECK(clean_probe.is_ok());
  if (clean_probe.is_err()) {
    return;
  }
  ManifestProbe clean = std::move(clean_probe).unwrap();
  CHECK(build_package(ctx, clean.root, clean.manifest, clean.manifest_name, "",
                      BuildPlan{}, EmitMode::IrBinary)
            .is_ok());

  // The next build of the clean member, in the same process: the entry
  // it stored answers, which it could not have - the bag still carries
  // the noisy member's warning, and the old store refused anything but
  // an empty bag.
  ctx.cache_outcome = CacheOutcome::Off;
  base::Result<ManifestProbe, diag::Reported> again =
      require_package_manifest(ctx, dir.join("clean"), false);
  CHECK(again.is_ok());
  if (again.is_err()) {
    return;
  }
  ManifestProbe rerun = std::move(again).unwrap();
  CHECK(build_package(ctx, rerun.root, rerun.manifest, rerun.manifest_name, "",
                      BuildPlan{}, EmitMode::IrBinary)
            .is_ok());
  CHECK(ctx.cache_outcome == CacheOutcome::Hit);
}

TEST_CASE("A changed source misses the cache again") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_miss_test_");
  CHECK(write_package(dir, PROGRAM));

  const Built first = build_once(dir, false);
  CHECK(first.ok);
  CHECK(first.outcome == CacheOutcome::Miss);

  CHECK(write_package(dir, PROGRAM_CHANGED));
  const Built second = build_once(dir, false);
  CHECK(second.ok);
  CHECK(second.outcome == CacheOutcome::Miss);
  CHECK(second.bytes != first.bytes);
}

TEST_CASE("A package's configuration does not steer its entry") {
  // The profile table and the toolchain say how a build optimizes and
  // links, so no lowered form holds either. Editing one has to answer from
  // the entry the last build stored: a settings change rebuilds nothing.
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_config_test_");
  CHECK(write_package(dir, PROGRAM));
  CHECK(dir.write_file("proj/.alcy/profile.toml", "[fast]\noptimize = true\n"));
  CHECK(dir.write_file("proj/.alcy/toolchain.toml", "linker = \"lld\"\n"));

  const Built first = build_configured(dir, "proj");
  CHECK(first.ok);
  CHECK(first.outcome == CacheOutcome::Miss);
  CHECK(!first.bytes.empty());

  CHECK(
      dir.write_file("proj/.alcy/profile.toml", "[fast]\noptimize = false\n"));
  CHECK(dir.write_file("proj/.alcy/toolchain.toml", "linker = \"cc\"\n"));
  const Built second = build_configured(dir, "proj");
  CHECK(second.ok);
  CHECK(second.outcome == CacheOutcome::Hit);
  CHECK(second.bytes == first.bytes);
}

TEST_CASE("The targets of one package do not answer from one entry") {
  // Two targets of one package read the same sources; the key has to
  // tell them apart, or the second lowers from the first's tree.
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_target_test_");
  const bool written =
      dir.write_file("proj/alcy.toml", LIB_BIN_MANIFEST) &&
      dir.write_file("proj/main.al", PROGRAM) &&
      dir.write_file("proj/lib.al",
                     "pub fn double(x: i32) -> i32 {\n  ret x + x\n}\n");
  CHECK(written);
  if (!written) {
    return;
  }
  const Built built = build_once(dir, false);
  CHECK(built.ok);
  // The library lowered from its own tree, so it carries a surface; a
  // library answered from the binary's entry would carry none.
  CHECK(io::is_file(dir.join("proj/out/math.summary")));
  // And the two artifacts are not one file written twice.
  CHECK(built.bytes != io::read_file(dir.join("proj/out/math.irb")));
}

TEST_CASE("A dependency's summary steers the dependent's entry") {
  // A dependent resolves against the summary, not the dependency's
  // sources, so a rebuilt dependency changes no file the dependent
  // read. Its key has to carry the summary itself.
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_dep_test_");
  const bool written =
      dir.write_file("dep/alcy.toml", DEP_MANIFEST) &&
      dir.write_file("dep/lib.al", "pub fn answer() -> i32 {\n  ret 7\n}\n") &&
      dir.write_file("proj/alcy.toml", APP_WITH_DEP_MANIFEST) &&
      dir.write_file("proj/main.al",
                     "use dep::answer\n\nfn main() -> i32 {\n"
                     "  ret answer() - 7\n}\n");
  CHECK(written);
  if (!written) {
    return;
  }
  const Built dep = build_in(dir, "dep", false);
  CHECK(dep.ok);
  const Built first = build_in(dir, "proj", false);
  CHECK(first.ok);
  CHECK(first.outcome == CacheOutcome::Miss);
  // Rebuild the dependency from a changed body: a fresh summary, and
  // no file the dependent read is different.
  CHECK(dir.write_file("dep/lib.al", "pub fn answer() -> i32 {\n  ret 8\n}\n"));
  const Built dep_again = build_in(dir, "dep", false);
  CHECK(dep_again.ok);
  CHECK(dep_again.outcome == CacheOutcome::Miss);
  const Built second = build_in(dir, "proj", false);
  CHECK(second.ok);
  CHECK(second.outcome == CacheOutcome::Miss);
}

TEST_CASE("A dependency's lib answers from sources before any summary exists") {
  // The `[lib]` path file is the package root a dependent's `use`
  // spells. A summary answers with its root module, so the surface a
  // fresh source read gives has to be the same one - or the same `use`
  // would resolve only after the dependency had been built once, and a
  // fresh checkout would refuse a program the built tree accepts.
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_fresh_dep_test_");
  const bool written =
      dir.write_file("dep/alcy.toml", DEP_MANIFEST) &&
      dir.write_file("dep/lib.al", "pub fn answer() -> i32 {\n  ret 7\n}\n") &&
      dir.write_file("proj/alcy.toml", APP_WITH_DEP_MANIFEST) &&
      dir.write_file("proj/main.al",
                     "use dep::answer\n\nfn main() -> i32 {\n"
                     "  ret answer() - 7\n}\n");
  CHECK(written);
  if (!written) {
    return;
  }
  // No dependency build has run, so no summary sidecar exists anywhere.
  const Built app = build_in(dir, "proj", false);
  CHECK(app.ok);
  CHECK(app.outcome == CacheOutcome::Miss);
}

TEST_CASE("A no-cache build consults nothing and stores nothing") {
  io::TempDir dir = io::TempDir::create_unique("alcy_cache_off_test_");
  CHECK(write_package(dir, PROGRAM));

  const Built first = build_once(dir, true);
  CHECK(first.ok);
  CHECK(first.outcome == CacheOutcome::Off);

  const Built second = build_once(dir, true);
  CHECK(second.ok);
  CHECK(second.outcome == CacheOutcome::Off);
}

TEST_CASE("Object cache entries round-trip and reject damage") {
  io::TempDir dir = io::TempDir::create_unique("alcy_object_cache_test_");
  const base::Digest128 key = base::hash128("object");
  const std::vector<std::vector<u8>> parts = {{1, 2, 3}, {4, 5}};
  ObjectCacheEntry entry{
      .dir = std::string(dir.path()), .path = dir.join("entry"), .key = key};
  const std::vector<u8> blob = object_cache_serialize(key, parts);
  CHECK(dir.write_file(
      "entry", std::string_view(reinterpret_cast<const char*>(blob.data()),
                                blob.size())));
  const auto loaded = object_cache_load(entry);
  CHECK(loaded.has_value());
  if (loaded.has_value()) {
    CHECK(loaded.value() == parts);
  }

  entry.key = base::hash128("other");
  CHECK(!object_cache_load(entry).has_value());
  entry.key = key;
  CHECK(dir.write_file("entry", "too short"));
  CHECK(!object_cache_load(entry).has_value());
  std::string bad(reinterpret_cast<const char*>(blob.data()), blob.size());
  bad[0] = 'X';
  CHECK(dir.write_file("entry", bad));
  CHECK(!object_cache_load(entry).has_value());
}

TEST_CASE("The object key carries the backend axis") {
  ObjectCacheInputs inputs{.lowered = base::hash128("lowered"),
                           .optimizations = opt::default_options(true),
                           .backend = "llvm"};
  const base::Digest128 plain = object_cache_key(inputs);
  inputs.optimize = true;
  CHECK(object_cache_key(inputs) != plain);
  inputs = ObjectCacheInputs{.lowered = base::hash128("lowered"),
                             .backtrace = true,
                             .optimizations = opt::default_options(true),
                             .backend = "llvm"};
  CHECK(object_cache_key(inputs) != plain);
  inputs = ObjectCacheInputs{.lowered = base::hash128("lowered"),
                             .optimizations = opt::default_options(true),
                             .backend = "direct"};
  CHECK(object_cache_key(inputs) != plain);
  CHECK(cache_entry_path("dir", plain).find(plain.hex()) != std::string::npos);
}

TEST_CASE("Object cache entries round-trip and reject damage") {
  io::TempDir dir = io::TempDir::create_unique("alcy_object_cache_test_");
  const base::Digest128 key = base::hash128("object");
  const std::vector<std::vector<u8>> parts = {{1, 2, 3}, {4, 5}};
  ObjectCacheEntry entry{
      .dir = std::string(dir.path()), .path = dir.join("entry"), .key = key};
  const std::vector<u8> blob = object_cache_serialize(key, parts);
  CHECK(dir.write_file(
      "entry", std::string_view(reinterpret_cast<const char*>(blob.data()),
                                blob.size())));
  const auto loaded = object_cache_load(entry);
  CHECK(loaded.has_value());
  if (loaded.has_value()) {
    CHECK(loaded.value() == parts);
  }

  entry.key = base::hash128("other");
  CHECK(!object_cache_load(entry).has_value());
  entry.key = key;
  CHECK(dir.write_file("entry", "too short"));
  CHECK(!object_cache_load(entry).has_value());
  std::string bad(reinterpret_cast<const char*>(blob.data()), blob.size());
  bad[0] = 'X';
  CHECK(dir.write_file("entry", bad));
  CHECK(!object_cache_load(entry).has_value());
}

}  // namespace

}  // namespace pipeline
