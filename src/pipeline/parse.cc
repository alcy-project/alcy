// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/parse.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/resolve.h"
#include "ast/ast.h"
#include "ast/lane.h"
#include "base/for_each.h"
#include "debug/dcheck.h"
#include "diag/bag.h"
#include "diag/span.h"
#include "diag/worker_bags.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/debug/profiler/profiler.h"
#include "fpag/mem/arena.h"
#include "fpag/mem/page_allocator.h"
#include "i18n/messages.h"
#include "ir/type.h"
#include "lexer/lexer.h"
#include "lexer/token.h"
#include "parser/attribute.h"
#include "parser/desugar.h"
#include "parser/parser.h"
#include "path/path.h"
#include "pipeline/diag_code.h"
#include "pipeline/parsed_file.h"
#include "pipeline/pipeline_context.h"
#include "source/source.h"

namespace pipeline {

namespace {

// One file's outcome, kept until the merge: the bag it reported into is the
// one `diag::WorkerBags` holds for it.
struct PerFileOutcome {
  std::atomic<bool> ok{true};
};

// Parses and desugars one admitted file, reporting whether it did.
//
// The arena answers an append it cannot hold with nothing rather than by
// trapping, naming neither the file nor the input, so a file it cannot
// hold is refused here instead - and it is what the arena has spent that
// is checked rather than how large the file is, since what a file costs
// is the identifiers it names.
//
// `bag` is the caller's: the run's own when one thread reads the input, and
// this file's when several do. `profiler` is where the phases are recorded,
// and null when they should not be.
bool parse_one(PipelineContext& ctx,
               ParsedFile& file,
               std::string_view bytes,
               diag::DiagBag& bag,
               debug::Profiler* profiler) {
  const u32 mark = bag.size();
  // What the file reports on its way out of a tree it could not finish
  // belongs to a shape that was never built, so those diagnostics are
  // dropped and the refusal is the one thing said about it.
  const auto refuse = [&] {
    bag.truncate(mark);
    std::string detail;
    for (const ast::AstArena::TablePressure& table :
         ctx.ast.pressured_tables()) {
      if (!detail.empty()) {
        detail += ", ";
      }
      detail += table.name;
      detail += " (";
      detail += std::to_string(table.used_bytes);
      detail += '/';
      detail += std::to_string(table.capacity_bytes);
      detail += table.exhausted ? " bytes, exhausted)" : " bytes)";
    }
    if (detail.empty()) {
      // Either the reservation was spent between the check and here, or a
      // racing append spent it; either way nothing is left to name.
      detail = "reservation spent";
    }
    const u32 index = bag.emit<i18n::Key::PipelineSpanArenaExhausted>(
        DiagCode::SpanArenaExhausted, diag::Span{file.id, 0, 0}, detail);
    (void)index;
    return false;
  };
  if (ctx.ast.nearly_full() || ctx.ast.exhausted()) {
    return refuse();
  }
  lexer::Lexer lexer(bytes, file.id, bag);
  std::vector<lexer::Token> tokens;
  // Source averages a little over three bytes per token, so a third of the
  // length is a close upper estimate and the stream needs no regrowth.
  constexpr usize BYTES_PER_TOKEN = 3;
  tokens.reserve(bytes.size() / BYTES_PER_TOKEN + 16);
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "tokenize", "frontend");
    lexer.tokenize(tokens);
  }
  const u32 width_bits = ctx.target.width == ir::PointerWidth::W64 ? 64u : 32u;
  std::vector<std::string_view> feature_views;
  feature_views.reserve(ctx.features.size());
  for (const std::string& feature : ctx.features) {
    feature_views.emplace_back(feature);
  }
  const parser::BuildFacts facts =
      parser::build_facts(ctx.target.triple, width_bits, ctx.freestanding,
                          ctx.testing, feature_views, ctx.profile_facts);
  parser::Parser parser(
      std::span<const lexer::Token>(tokens.data(), tokens.size()), bytes,
      file.id, ctx.ast, bag, facts);
  base::Result<std::span<const ast::ItemIdx>, diag::Reported> parsed = [&] {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "parse", "frontend");
    return parser.parse();
  }();
  if (ctx.ast.exhausted()) {
    return refuse();
  }
  if (parsed.is_err()) {
    return false;
  }
  file.items = std::move(parsed).unwrap();
  {
    PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "desugar", "frontend");
    parser::desugar_shadowing(file.items, ctx.ast, bag);
  }
  if (ctx.ast.exhausted()) {
    return refuse();
  }
  return true;
}

}  // namespace

base::Result<ParsedFiles, diag::Reported> parse_files(
    PipelineContext& ctx,
    std::span<const source::FileId> files) {
  ParsedFiles parsed;
  parsed.by_id.assign(ctx.sources.file_count(), ParsedFiles::NOT_PARSED);
  parsed.files.reserve(files.size());
  if (ctx.parsed_cache.by_id.size() < ctx.sources.file_count()) {
    ctx.parsed_cache.by_id.resize(ctx.sources.file_count(),
                                  ParsedFiles::NOT_PARSED);
  }

  // Every file the run has parsed before is the same arena nodes now;
  // parsing it again would append a second copy of everything it holds.
  // A project pays that once per dependent otherwise. Files already parsed
  // are copied out of the cache; the rest are admitted and parsed below.
  // One slot per requested file, in the request's order; files the cache
  // holds are filled here and the rest by the admission loop below, so a
  // slot is engaged exactly when the file is ready to parse (or was
  // parsed before).
  std::vector<std::optional<ParsedFile>> slots(files.size());
  std::vector<usize> fresh;
  fresh.reserve(files.size());
  for (usize i = 0; i < files.size(); ++i) {
    const u32 cached = files[i] < ctx.parsed_cache.by_id.size()
                           ? ctx.parsed_cache.by_id[files[i]]
                           : ParsedFiles::NOT_PARSED;
    if (cached != ParsedFiles::NOT_PARSED) {
      slots[i] = ctx.parsed_cache.files[cached];
      continue;
    }
    fresh.push_back(i);
  }

  // Every file is admitted before any is parsed: its name is what a
  // diagnostic calls it, and its path is what the module tree reports a
  // stray file by. An id the source manager never minted is a caller's
  // bug rather than an input, so it ends the run here instead of
  // becoming a file some later stage trips over.
  std::vector<std::string_view> bytes;
  bytes.reserve(fresh.size());
  for (usize i : fresh) {
    const source::FileId id = files[i];
    const std::optional<std::string_view> name = ctx.sources.name(id);
    const std::optional<std::string_view> content = ctx.sources.bytes(id);
    if (!name.has_value() || !content.has_value()) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineUnknownSourceFile>(
          DiagCode::UnknownSourceFile);
      (void)index;
      return base::make_err(diag::Reported{});
    }
    base::Result<path::Path, path::PathError> canonical =
        path::Path::from_native(*name);
    if (canonical.is_err()) {
      const u32 index = ctx.bag.emit<i18n::Key::PipelineInvalidSourcePath>(
          DiagCode::InvalidSourcePath);
      (void)index;
      return base::make_err(diag::Reported{});
    }
    slots[i] = ParsedFile{id, std::move(canonical).unwrap(), {}};
    bytes.push_back(*content);
  }

  // What the loop below actually uses: one parser per file, and no more than
  // the thread count. The arena is told this and not the thread count, because
  // a lane it cuts is room no parser can reach: a single-file compile asked
  // for eight parsers would cut eight lanes and use one, and that one reads a
  // third of the table.
  const u32 wanted =
      std::min(ctx.requested_jobs(), static_cast<u32>(fresh.size()));
  if (!fresh.empty()) {
    if (ctx.parse_lanes == 0) {
      // Every append leaves room for the appends that may race with it,
      // so the slot count is what the arena is told before parsing
      // begins, and only the first parse gets to cut it.
      ctx.parse_lanes = wanted;
      ctx.ast.set_parallel_slots(wanted);
    }
  }
  const u32 workers = std::min(wanted, ctx.parse_lanes);

  // Several threads need a bag per file; one thread writes into the run's
  // own bag in the same order, so both paths report the same thing. The syntax
  // arena needs the same said about it: each thread appends to a lane of its
  // own, and which lane that is comes from the loop below rather than from a
  // count, because which file a thread takes is not knowable until it takes
  // one.
  if (!fresh.empty() && workers < 2) {
    // The phases are named when one thread does the work: a region over
    // the whole parse would say nothing the phases do not.
    ast::set_current_lane(0);
    for (usize at = 0; at < fresh.size(); ++at) {
      // Fresh slots were filled above; the rest came from the cache.
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      if (!parse_one(ctx, *slots[fresh[at]], bytes[at], ctx.bag,
                     ctx.profiler)) {
        return base::make_err(diag::Reported{});
      }
    }
  } else if (!fresh.empty()) {
    // One arena per worker rather than one per file, and one bag per file
    // built by the thread that reads it, over the arena of the worker that
    // thread is. Which thread reads a file is not knowable until it takes
    // one, so the bag cannot be built before the loop; the arena can, and
    // the worker count is what the loop below hands out. Merging still
    // reads the bags in file order, which is the order the one-thread path
    // reports in and is not the order the work finished in.
    // One bag per file over one arena per worker, merged in file order:
    // which thread reads a file is not knowable until it takes one.
    diag::WorkerBags bags{ctx.bag.language(), workers, fresh.size()};
    std::vector<PerFileOutcome> per_file(fresh.size());
    {
      // The region is named when several threads do the work, and the
      // phases are not: under several threads a phase's duration is its
      // thread's rather than the run's, and a report that sums them reads
      // as though one file took as many threads as there are.
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(ctx.profiler, "parse-files",
                                               "frontend");
      base::for_each(0, fresh.size(), workers, [&](usize at, usize worker) {
        ast::set_current_lane(static_cast<u32>(worker));
        diag::DiagBag& file_bag = bags.bag_for(at, worker);
        // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
        const bool ok =
            parse_one(ctx, *slots[fresh[at]], bytes[at], file_bag, nullptr);
        per_file[at].ok.store(ok, std::memory_order_relaxed);
      });
    }

    // The lowest failing file ends the run; the header says why the
    // index and not the schedule decides.
    for (usize at = 0; at < per_file.size(); ++at) {
      if (!per_file[at].ok.load(std::memory_order_relaxed)) {
        bags.merge_into(ctx.bag, at + 1);
        return base::make_err(diag::Reported{});
      }
    }
    bags.merge_into(ctx.bag, per_file.size());
  }

  for (usize i = 0; i < files.size(); ++i) {
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    parsed.files.push_back(std::move(*slots[i]));
    parsed.by_id[files[i]] = static_cast<u32>(parsed.files.size() - 1);
  }
  // What this call parsed is the answer for the calls after it: the arena
  // outlives them all, and a file that parsed once is the same tree now.
  for (usize i : fresh) {
    const ParsedFile& stored = parsed.files[parsed.by_id[files[i]]];
    ctx.parsed_cache.by_id[files[i]] =
        static_cast<u32>(ctx.parsed_cache.files.size());
    ctx.parsed_cache.files.push_back(stored);
  }

  // Once, here, rather than after each file: see `verify_trees`. A file's
  // nodes are not a range of the arena once files are parsed on several
  // threads, so the whole arena is walked once every file is in it.
  if (!fresh.empty() && parser::verify_trees(ctx.ast, ctx.bag).is_err()) {
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(std::move(parsed));
}

analyzer::ParsedModule parsed_module(const ParsedFiles& parsed,
                                     const analyzer::ModuleInput& input) {
  const ParsedFile* const file = parsed.find(input.id);
  DCHECK(file != nullptr);
  return analyzer::ParsedModule{input, file->path, file->items};
}

base::Result<analyzer::ModuleTree, diag::Reported> resolve_inputs(
    PipelineContext& ctx,
    source::FileId root,
    std::span<const analyzer::ModuleInput> modules,
    std::string_view package_name,
    std::span<const analyzer::ModuleInput> prelude,
    std::span<const analyzer::StdHint> std_hints,
    std::span<const analyzer::DependencyPackage> dependencies,
    std::span<const analyzer::PackagePolicy> package_policies,
    analyzer::ModuleTree* recovered_out) {
  std::vector<source::FileId> files;
  files.reserve(modules.size() + prelude.size());
  for (const analyzer::ModuleInput& input : modules) {
    files.push_back(input.id);
  }
  for (const analyzer::ModuleInput& input : prelude) {
    files.push_back(input.id);
  }
  for (const analyzer::DependencyPackage& dependency : dependencies) {
    for (const analyzer::ParsedModule& input : dependency.modules) {
      // A module a summary spelled has no file to parse.
      if (input.input.id != source::UNKNOWN_FILE) {
        files.push_back(input.input.id);
      }
    }
  }
  base::Result<ParsedFiles, diag::Reported> parsed = parse_files(ctx, files);
  if (parsed.is_err()) {
    return base::make_err(diag::Reported{});
  }
  const ParsedFiles sources = std::move(parsed).unwrap();
  const auto pair = [&](std::span<const analyzer::ModuleInput> inputs) {
    std::vector<analyzer::ParsedModule> paired;
    paired.reserve(inputs.size());
    for (const analyzer::ModuleInput& input : inputs) {
      paired.push_back(parsed_module(sources, input));
    }
    return paired;
  };
  std::vector<analyzer::ParsedModule> parsed_modules = pair(modules);
  std::vector<analyzer::ParsedModule> parsed_prelude = pair(prelude);
  std::vector<analyzer::DependencyPackage> parsed_dependencies;
  parsed_dependencies.reserve(dependencies.size());
  for (const analyzer::DependencyPackage& dependency : dependencies) {
    std::vector<analyzer::ParsedModule> parsed;
    parsed.reserve(dependency.modules.size());
    for (const analyzer::ParsedModule& input : dependency.modules) {
      if (input.input.id == source::UNKNOWN_FILE) {
        // A module a summary spelled: its items are already syntax.
        parsed.push_back(input);
        continue;
      }
      parsed.push_back(parsed_module(sources, input.input));
    }
    parsed_dependencies.push_back(analyzer::DependencyPackage{
        dependency.identity, dependency.head, dependency.exports, parsed});
  }
  return analyzer::resolve_modules(root, parsed_modules, package_name, ctx.ast,
                                   ctx.bag, parsed_prelude, std_hints,
                                   parsed_dependencies, package_policies,
                                   ctx.profiler, recovered_out);
}

}  // namespace pipeline
