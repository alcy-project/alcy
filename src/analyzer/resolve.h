// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "ast/ast.h"
#include "diag/bag.h"
#include "diag/diagnostic.h"
#include "diag/span.h"
#include "fpag/base/limits.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profiler.h"
#include "i18n/messages.h"
#include "ir/common.h"
#include "ir/storage.h"
#include "ir/symbol_table.h"
#include "path/path.h"
#include "source/source.h"

namespace analyzer {

// Name namespaces. Structs and enums occupy Type and Value alike
// (the type and its constructors); specs occupy Spec, so a capability
// and a concrete type may share a name and resolve by position;
// functions, statics, and constants occupy Value; submodules occupy
// Module.
enum class Namespace : u8 { Type, Spec, Value, Module };

// A resolved import: `name` in this module refers to `member` of the
// module at `target_module`. Re-export chains are already chased to
// their final target.
struct Import {
  std::string_view name;
  Namespace ns;
  u32 target_module;
  std::string_view member;
  bool is_pub;
  // Whether a facade put the name here rather than the module's own
  // `use`: an explicit import shadows the facade, and two explicit
  // imports under one name stay an error.
  bool injected = false;
  // Whether the module's own use names exactly what the facade put in
  // scope: the same item twice, which the linter reports as a
  // redundant import. An aliased use introduces a new name and is
  // never this.
  bool redundant_prelude = false;
};

// The module index that names no module. Zero is the entry module, so the
// sentinel has to sit outside the index space.
constexpr u32 NO_MODULE = U32_MAX;

// One block-scoped use a body declares, resolved the way an item-level
// one is. `stmt` is the statement that binds `import`'s name from its
// position to the end of its block; the checker reads the records and
// enforces the scoping rules the block structure decides.
struct ScopedImport {
  ast::StmtIdx stmt;
  Import import;
};

// The package-root index that names no package root. Module roots sit in
// their own index space, so this sentinel is distinct from NO_MODULE's
// role even though the two share a value.
constexpr u32 NO_PACKAGE_ROOT = U32_MAX;

// One package root the tree carries besides its own: a staged
// standard-library member or a path dependency, staged behind a
// fileless root module. `identity` is the name the second path
// segment spells for a member of a project, and the head a `use`
// spells for a flat one; `head` is the project namespace the root
// sits under, empty for a flat dependency. `module` is the fileless
// root it opens. A path dependency is trimmed to its
// `[modules] export` list, so `exports` names the modules it makes
// public; a staged standard-library member opens through its facade,
// so nothing trims it. Views borrow the caller's storage.
struct PackageRoot {
  std::string_view identity;
  std::string_view head;
  u32 module = NO_MODULE;
  bool trimmed = false;
  std::span<const std::string_view> exports;
};

// One package's spec policy: the identity a `use` spells, the project the
// dependency that loaded it puts it in (empty for the root package unless
// it is the standard-library member under test, and for a dependency no
// project names), and the specs its manifest seals to
// that project. One row per package - the root's, each path
// dependency's, each staged standard-library member's - so an
// implementation's package is placed even when it seals nothing.
// `head` is the namespace the dependency line binds the package
// under, empty for the root package and for a flat dependency.
// Views borrow the caller's storage.
struct PackagePolicy {
  std::string_view package;
  std::string_view project;
  std::string_view head;
  std::span<const std::string_view> project_only;
  // Specs another package's seal lets this one implement
  // (`[spec] implement = [...]`).
  std::span<const std::string_view> implement;
};

// One item a summary spelled, with the symbol its code is written
// under: a dependent calls it by that name. The item is the
// spelled declaration, which a call names exactly when a name repeats
// across impls.
struct SummarySymbol {
  str::StringPoolId name = str::INVALID_STRING_POOL_ID;
  str::StringPoolId symbol = str::INVALID_STRING_POOL_ID;
  ast::ItemIdx item = ast::ItemIdx::invalid();
  // The parametric body the row named, in the summary's own storage: a
  // dependent clones it for an instantiation. Invalid for a
  // signature with no body or one a symbol links.
  ir::FunctionIdx function = ir::FunctionIdx(base::INVALID_IDX);
};

struct ModuleNode {
  // Dotted path from the root ("foo::bar"); "" for the root itself.
  std::string path;
  // UNKNOWN_FILE for inline modules, which have no file of their own.
  source::FileId file;
  // Top-level items of this module's file (checked later).
  std::span<const ast::ItemIdx> items;
  std::span<ModuleNode* const> children;
  std::span<const Import> imports;
  // The uses bodies declare, each with the statement that binds it.
  // Empty for a module whose bodies use nothing block-scoped.
  std::span<const ScopedImport> scoped_imports;
  // The facade module whose public surface is this package's implicit
  // one, set on the fileless root the facade hangs under. NO_MODULE
  // for a module that opens no prelude package: a path dependency's
  // root, the package's own modules, and the facade itself.
  u32 facade_module = NO_MODULE;
  // Toolchain prelude sources; user modules never set this.
  bool is_prelude = false;
  // Any module the staged standard library added: facades, their
  // siblings, and the fileless package roots between them. A facade is
  // the subset whose public surface is in scope without a `use`; the
  // rest are ordinary modules that happen to be toolchain sources.
  bool is_staged = false;
  // A module whose items a summary spelled: the surface
  // carries signatures and shapes, and nothing in it lowers.
  bool is_summary = false;
  // The symbols the summary's items link by, for the calls that leave
  // the package.
  std::span<const SummarySymbol> summary_symbols;
  // The generic items the summary named but could not spell: a
  // dependent that reaches one is told what it is, rather than reading
  // that the item does not exist.
  std::span<const std::string_view> summary_generic_names;
  // The storage a summary answered for and the interner its ids
  // resolve in ; null for a module whose sources resolved.
  const ir::Storage* summary_storage = nullptr;
  const ir::SymbolTable* summary_strings = nullptr;
  // The per-type tables that came with the storage, aligned with its
  // type table: the destructor and movability answers a carried type's
  // questions read. Empty when the artifact carried none.
  std::span<const u8> summary_needs_drop;
  std::span<const u8> summary_not_movable;

  // What a trace row for this module reads: the path the tree gave
  // it, or the package root when the tree left the path empty.
  [[nodiscard]] std::string_view trace_name() const {
    return path.empty() ? std::string_view("(root)") : path;
  }
};

struct ModuleTree {
  std::span<ModuleNode* const> modules;
  u32 root;
  // Count of facade modules appended after the package's own: one per
  // staged prelude package, whose public surface is in scope without a
  // `use`.
  u32 prelude_modules = 0;
  // Every module the staged prelude added, facades and the fileless
  // package roots between them. Reported counts exclude these, since
  // they are toolchain sources rather than the program's own. Path
  // dependencies are not staged, so their modules are counted like the
  // package's own.
  u32 staged_modules = 0;
  // The package roots besides the package's own: staged
  // standard-library members and path dependencies, each behind a
  // fileless root a `use` or a qualified path spells the identity of.
  std::span<const PackageRoot> package_roots;
  // The package root each module belongs to, or NO_PACKAGE_ROOT for
  // the package's own modules and the staged standard library's. A
  // `use` from inside a package stays inside it, so the export list
  // does not trim it. Empty in a hand-built tree, which reads as no
  // module belonging to a package root.
  std::span<const u32> module_roots;
  // The root package's own identity: the `[package] name` a `use`
  // cannot spell, which its modules belong to. Borrowed like the
  // identities above.
  std::string_view package_name = "";
  // Every package's spec policy, root, dependencies, and staged
  // members alike. Empty in a hand-built tree, which reads as every
  // spec being open.
  std::span<const PackagePolicy> package_policies;

  // The package root `module` belongs to, or NO_PACKAGE_ROOT. Trees
  // built by resolve_modules carry one entry per module; a hand-built
  // tree carries none, which reads as no dependency.
  [[nodiscard]] u32 module_root(u32 module) const {
    return module_roots.empty() ? NO_PACKAGE_ROOT : module_roots[module];
  }

  // The items staged modules declare, paired with the module that declares
  // them and sorted by item. Whether an item is the toolchain's is asked per
  // `format`, `println`, and operator lookup, and the walk over every module
  // and its items charged each of those for the whole package. Empty in a
  // hand-built tree, which reads as no index and falls back to the walk.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::span<const std::pair<u32, u32>> staged_items = {};

  // Whether `item` is declared by the staged package `package`. Only the
  // embedded standard library is staged, so the staged flag plus a path
  // check is exactly package identity for now; registry packages will
  // need a real one.
  //
  // Compiler-known expansions key on this rather than on a name, so a
  // user function called `write` stays ordinary.
  [[nodiscard]] bool is_staged_item(std::string_view package,
                                    ast::ItemIdx item) const;
};

// Whether `path` names the package `package` or a module inside it.
inline bool is_package_path(std::string_view path, std::string_view package) {
  return path == package || (path.size() > package.size() + 1 &&
                             path.compare(0, package.size(), package) == 0 &&
                             path.compare(package.size(), 2, "::") == 0);
}

// Structural failure of a module tree handed to check_package.
enum class ModuleTreeError : u8 {
  // No modules at all.
  Empty,
  // `root` names no module.
  RootOutOfRange,
  // A module entry is null.
  NullModule,
  // `prelude_modules` exceeds the module count.
  BadPreludeCount,
  // `module_roots` is neither empty nor one per module.
  BadModuleRootCount,
};

// Pure structural verification of a module tree: non-empty, a root in
// range, no null modules, a prelude count within range, and package
// roots that name modules the tree holds. Trees built by
// resolve_modules satisfy this by construction; hand-built trees must
// pass before crossing into check_package. No I/O, no logging, no bag
// writes.
base::Result<void, ModuleTreeError> verify_module_tree(const ModuleTree& tree);

// The `core` package of the staged standard library: the `core` root
// and everything under it. The interval types are declared there and
// their names are reserved, so a range expression always constructs
// the one declaration.
inline bool is_core_package(std::string_view path) {
  return is_package_path(path, "core");
}

// Short human-readable detail for a module tree failure.
std::string_view describe_module_tree_error(ModuleTreeError error);

// A module's identity for resolution: the name a `use` path spells, the
// file the items came from, and whether its public surface is a
// facade's. The items come alongside it, in `ParsedModule`.
struct ModuleInput {
  std::string_view name;
  source::FileId id = source::UNKNOWN_FILE;
  // A facade's public surface is in scope without a `use` for the
  // staged standard library, and reachable through the package root
  // for the package that declares it. Set by std_prelude for a staged
  // `prelude.al` and by the pipeline for a manifest's `[lib]` file.
  bool is_facade = false;
  // A module a summary spelled carries the symbols its items link by.
  // The default keeps every module input's aggregate initializer
  // whole, which the missing-field warning wants.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::span<const SummarySymbol> summary_symbols = {};
  // The generic items a summary named but could not spell, in the same
  // module.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::span<const std::string_view> summary_generic_names = {};
  // The storage a summary answered for: a generic body it carries is
  // merged from there, so a dependent instantiates it.
  // Null for a module whose own sources resolved.
  const ir::Storage* summary_storage = nullptr;
  // The interner the summary's ids resolve in.
  const ir::SymbolTable* summary_strings = nullptr;
  // The per-type tables that came with the storage, aligned with its
  // type table; empty when the artifact carried none.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::span<const u8> summary_needs_drop = {};
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::span<const u8> summary_not_movable = {};
};

// One module input and the syntax the parser made of its file. Lexing,
// parsing, and desugaring happen before this, in `pipeline`; resolution
// starts from the items, so it never reads a source byte and never
// depends on how many threads produced them. `path` is the file's
// canonical spelling, kept for the file that turns out to belong to no
// module. The items borrow the run's arena; the path is owned here, and
// both outlive the resolution that reads them.
struct ParsedModule {
  ModuleInput input;
  path::Path path;
  std::span<const ast::ItemIdx> items;
};

// One public name of one embedded project member, for the
// missing-dependency hint. Views borrow the generated tables, so no
// arena is involved.
struct StdHint {
  std::string_view package;
  std::string_view name;
};

// One path dependency's modules, staged behind the package root its
// manifest name gives. `identity` is the name a `use` spells: the
// manifest name with `-` normalized to `_`. `exports` is the
// dependency's `[modules] export` list, the only surface a `use`
// from outside the package reaches. `modules` are the dependency's
// selected modules, named by their paths within the package, and the
// resolver stages them behind a fileless root named by the identity,
// the way staged standard-library sources sit behind their project
// roots - but as ordinary modules, since a dependency's surface is
// its export list, never an implicit prelude. Views borrow the
// caller's storage.
struct DependencyPackage {
  std::string_view identity;
  // The namespace head the dependency line binds the package under:
  // the project's name (or its `as` override) for a member of one,
  // empty for a flat dependency, whose identity is itself the head.
  std::string_view head;
  std::span<const std::string_view> exports;
  std::span<const ParsedModule> modules;
  // The object to link when the package was resolved from a summary;
  // empty for a package read from source. The default keeps the
  // aggregate initializers of every staging site whole.
  // NOLINTNEXTLINE(readability-redundant-member-init)
  std::string_view object = {};
};

// Names the embedded member carrying `name` - a public item of it,
// or the member itself. Empty when the name is not standard library.
inline std::string_view std_hint_package(std::span<const StdHint> hints,
                                         std::string_view name) {
  for (const StdHint& hint : hints) {
    if (hint.name == name || hint.package == name) {
      return hint.package;
    }
  }
  return {};
}

// Emits an unresolved-name error, naming the embedded member when the
// name is a public item of one. The hint tells a manifest without the
// package exactly what to add; anything else reads the plain message,
// with a spelling suggestion when the caller found a close candidate
// in scope: the edit covers `candidate_span` (the name as written),
// never the whole path `span` the diagnostic points at.
template <diag::DiagnosticId Id>
inline void emit_unresolved(
    diag::DiagBag& bag,
    Id id,
    diag::Span span,
    std::span<const StdHint> hints,
    std::string_view kind,
    std::string_view name,
    std::optional<std::string_view> candidate = std::nullopt,
    diag::Span candidate_span = {}) {
  const std::string_view package = std_hint_package(hints, name);
  if (!package.empty()) {
    const u32 index = bag.emit<i18n::Key::AnalyzerUnresolvedInStandardLibrary>(
        id, span, kind, name, name, package);
    (void)bag.attach_hint(index, {diag::Hint::Kind::StdDependency, package});
    return;
  }
  if (candidate.has_value()) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::AnalyzerUnresolved>(id, kind, name);
    const diag::TextEdit edit{.span = candidate_span,
                              .replacement = *candidate};
    builder.primary(span).suggestion<i18n::Key::AnalyzerDidYouMean>(
        diag::FixKind::QuickFix, diag::Applicability::MaybeIncorrect,
        std::span<const diag::TextEdit>{&edit, 1}, *candidate);
    (void)builder.emit();
    return;
  }
  const u32 index =
      bag.emit<i18n::Key::AnalyzerUnresolved>(id, span, kind, name);
  (void)index;
}

// Builds the module tree for one package and resolves its imports.
// `root` is the package entry file; `modules` assigns every source
// file its slash-separated module name ("" names the root itself) and
// carries the items parsing produced for it. Module membership comes
// from the caller, never from source items, so no new files enter the
// compilation. Value and type expressions are NOT resolved here; that
// is later semantic work over ModuleNode::items.
//
// `prelude` lists additional source files resolved as standalone
// modules outside the package tree. Every facade's public items are
// implicitly imported by every other module (locals and explicit uses
// win silently), which is where the toolchain's core sources attach.
//
// `dependencies` lists the path dependencies the package loads from
// source, each staged behind a fileless package root of its own. A
// `use` or a qualified path spells a dependency by its identity, and
// reaches only its `[modules] export` list.
//
// `package_policies` is every package's spec policy, the root's and
// each dependency's and staged member's; the tree borrows it, so it
// stays alive as long as the tree is checked.
//
// The caller owns the items, the paths, and the arena they live in,
// and keeps all three alive for the call. `pipeline::parse_files`
// produces exactly this input.
//
// A profiler, when one is given, records the walk's stages and one scope per
// module as they run. A caller that can work with a partially resolved tree
// (an editor) receives it through `recovered_out` when reported errors make
// the result an error; the result still says error so a compiler stops.
base::Result<ModuleTree, diag::Reported> resolve_modules(
    source::FileId root,
    std::span<const ParsedModule> modules,
    std::string_view package_name,
    ast::AstArena& ast,
    diag::DiagBag& bag,
    std::span<const ParsedModule> prelude = {},
    std::span<const StdHint> std_hints = {},
    std::span<const DependencyPackage> dependencies = {},
    std::span<const PackagePolicy> package_policies = {},
    debug::Profiler* profiler = nullptr,
    ModuleTree* recovered_out = nullptr);

// A `use` or a qualified path that reaches `module_path` in the
// package the root `root` opens, seen from `from_module`. A path
// from inside the package stays inside it, so only one from outside
// is trimmed to the export list, and this reports the module the
// package keeps to itself. Returns whether the boundary withheld the
// module.
bool emit_withheld_module(std::span<const PackageRoot> roots,
                          std::span<const u32> module_roots,
                          u32 from_module,
                          u32 root,
                          std::string_view module_path,
                          diag::Span span,
                          diag::DiagBag& bag);

}  // namespace analyzer
