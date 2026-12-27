// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "analyzer/resolve.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "analyzer/diag_code.h"
#include "ast/ast.h"
#include "base/name.h"
#include "diag/bag.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/debug/profiler/profile_scope.h"
#include "fpag/hash/xxh3_hasher.h"
#include "i18n/messages.h"
#include "path/path.h"
#include "source/source.h"
#include "text/suggest.h"

namespace analyzer {

namespace {

// One module's file, as `resolve_modules` received it: the name the
// caller assigned, the syntax parsing produced, and the canonical path
// the file is reported by. Every view borrows the caller's storage, so
// nothing here outlives the call.
struct FileData {
  source::FileId id = source::UNKNOWN_FILE;
  // Slash-separated module name; "" is the entry module.
  std::string_view name;
  // Canonical file path, named when a file belongs to no module.
  std::string_view path;
  std::span<const ast::ItemIdx> items;
  // A facade's public surface attaches without a `use`. Prelude only.
  bool is_facade = false;
  u32 module = NO_MODULE;
};

struct NameEntry {
  std::string_view name;
};

// A name in one of the three namespaces: the key a module's own declarations
// are gathered under, and the key the prelude injection remembers a name by.
struct NameKey {
  std::string_view name;
  Namespace ns = Namespace::Value;
  // The name's hash, computed once at construction: the injection asks
  // one key about every module in the package, and a hash per ask is a
  // hash per module for bytes that never change.
  u64 hash = 0;

  bool operator==(const NameKey&) const = default;
};

NameKey make_name_key(std::string_view name, Namespace ns) {
  const hash::Xxh3Hasher64 hash;
  return NameKey{name, ns, hash(name) * 31u + static_cast<usize>(ns)};
}

struct NameKeyHash {
  usize operator()(const NameKey& key) const { return key.hash; }
};

// Whether a name is one of the generic items a summary named but could
// not spell.
bool is_generic_item(std::span<const std::string_view> names,
                     std::string_view name) {
  for (const std::string_view candidate : names) {
    if (candidate == name) {
      return true;
    }
  }
  return false;
}

// The namespaces a use path's non-final segment can name a member in:
// a segment that answers in one of these names a member, not a module.
constexpr Namespace MEMBER_NAMESPACES[] = {Namespace::Type, Namespace::Spec,
                                           Namespace::Value};

class Resolver {
 public:
  Resolver(ast::AstArena& ast, diag::DiagBag& bag, debug::Profiler* profiler)
      : ast(ast), bag(bag), profiler(profiler) {}

  ast::AstArena& ast;
  diag::DiagBag& bag;
  // Where the walk's scopes go, or nothing.
  debug::Profiler* profiler = nullptr;
  std::string_view package_name;
  source::FileId root = source::UNKNOWN_FILE;
  // The module the root stands for: the fileless root a package's entry
  // file opens, which names nothing, or the module a named root is.
  u32 root_module_ = NO_MODULE;
  std::vector<FileData> file_data;
  // Prelude sources: attached as their own tree, never into the package
  // tree. A facade is the root of one prelude package; the rest of that
  // package's modules sit beside it and are ordinary modules.
  std::span<const StdHint> std_hints_;
  std::vector<FileData> prelude_data;
  std::vector<u32> prelude_modules;
  std::vector<ModuleNode*> modules;
  std::vector<u32> parents;
  std::vector<std::vector<NameEntry>> local_types;
  std::vector<std::vector<NameEntry>> local_specs;
  std::vector<std::vector<NameEntry>> local_values;
  std::vector<std::vector<NameEntry>> local_modules;
  std::vector<std::vector<Import>> module_imports;
  // The uses bodies declare, one list per module, in source order of
  // their statements. Resolution records them here; the checker reads
  // the tree's copy and enforces the block scoping.
  std::vector<std::vector<ScopedImport>> module_scoped_imports;
  // Where a module's explicit `use` declarations sit, keyed by the name
  // they bind. Only a source-written import lands here; the facade's
  // injected names never do, which keeps the injected bulk (one entry
  // per module per facade item) free of a span they never report.
  std::vector<std::unordered_map<NameKey, diag::Span, NameKeyHash>>
      use_spans_by_module_;
  std::vector<std::vector<u32>> module_children;
  // The same children, by the name a path segment spells. Attaching a file
  // found its child by walking the siblings and comparing names, and the entry
  // module has every module as a child, so a package paid its modules for each
  // one. The first child of a name is the one the walk would have found.
  std::vector<std::unordered_map<std::string_view, u32>> children_by_name_;
  // Export resolution state per module: 0 fresh, 1 in progress, 2 done.
  std::vector<u8> exports_state;
  // The package roots this tree carries besides its own, and the
  // root each module belongs to. Both grow with the modules they
  // name, and both index the same spaces ModuleTree::package_roots
  // and ModuleTree::module_roots describe.
  std::vector<PackageRoot> package_roots_;
  std::vector<u32> module_roots_;
  // The caller's spec policies, held so the tree's arena copy can be
  // built after every package root exists.
  std::vector<PackagePolicy> package_policies_;
  // The module a staged source roots the tree at, when the root file is
  // not one of the package's own: a run whose entry is staged names its
  // tree from there, and the root module is only known once staging has
  // placed it.
  u32 staged_root = NO_MODULE;
  bool root_in_staging = false;
  // Set when a node could not be placed, so the tree was left unfinished.
  bool out_of_arena = false;

  // The one refusal resolve raises on its own: the syntax arena could not
  // hold the tree's own nodes, so there is no tree to hand back.
  void fail_out_of_arena() {
    if (out_of_arena) {
      return;
    }
    out_of_arena = true;
    const u32 index = bag.emit<i18n::Key::AnalyzerArenaExhausted>(
        DiagCode::ArenaExhausted, diag::Span{}, ast.spans.capacity());
    (void)index;
  }

  u32 add_module(std::string path,
                 source::FileId file,
                 std::span<const ast::ItemIdx> items,
                 u32 parent) {
    ModuleNode* node = ast.spans.create<ModuleNode>();
    if (node == nullptr) {
      fail_out_of_arena();
      return NO_MODULE;
    }
    node->path = std::move(path);
    node->file = file;
    node->items = items;
    modules.push_back(node);
    parents.push_back(parent);
    local_types.emplace_back();
    local_specs.emplace_back();
    local_values.emplace_back();
    local_modules.emplace_back();
    module_imports.emplace_back();
    module_scoped_imports.emplace_back();
    use_spans_by_module_.emplace_back();
    module_children.emplace_back();
    children_by_name_.emplace_back();
    exports_state.push_back(0);
    module_roots_.push_back(NO_PACKAGE_ROOT);
    return static_cast<u32>(modules.size() - 1);
  }

  bool has_name(const std::vector<NameEntry>& entries,
                std::string_view name) const {
    for (const NameEntry& entry : entries) {
      if (base::same_name(entry.name, name)) {
        return true;
      }
    }
    return false;
  }

  std::string_view module_name(u32 module) const {
    const std::string& path = modules[module]->path;
    const usize slash = path.find_last_of(':');
    if (slash == std::string::npos) {
      return std::string_view(path);
    }
    return std::string_view(path).substr(slash + 1);
  }

  // The module the package's own tree hangs from: the fileless root, or
  // the staged source a run of one staged package roots the tree at.
  u32 package_root_module() const {
    if (staged_root != NO_MODULE) {
      return staged_root;
    }
    for (u32 i = 0; i < static_cast<u32>(modules.size()); ++i) {
      if (modules[i]->path.empty()) {
        return i;
      }
    }
    return 0;
  }

  u32 find_child_module(u32 module, std::string_view name) const {
    const auto found = children_by_name_[module].find(name);
    return found == children_by_name_[module].end() ? NO_MODULE : found->second;
  }

  // The names a `use` path head could have meant: the child modules
  // of `module`, the package roots the tree carries, and the package's
  // own name.
  std::vector<std::string_view> head_candidates(u32 module) const {
    std::vector<std::string_view> out;
    for (const auto& [name, child] : children_by_name_[module]) {
      (void)child;
      out.push_back(name);
    }
    for (const PackageRoot& root : package_roots_) {
      out.push_back(root.head.empty() ? root.identity : root.head);
    }
    if (!package_name.empty()) {
      out.push_back(package_name);
    }
    return out;
  }

  // The names a member segment could have meant: what `module`
  // declares, its public re-exports, and its facade's surface. A name
  // a facade offers is as good a candidate as a declared one.
  std::vector<std::string_view> member_candidates(u32 module) const {
    std::vector<std::string_view> out;
    const auto add = [this, &out](u32 m) {
      for (const NameEntry& entry : local_types[m]) {
        out.push_back(entry.name);
      }
      for (const NameEntry& entry : local_specs[m]) {
        out.push_back(entry.name);
      }
      for (const NameEntry& entry : local_values[m]) {
        out.push_back(entry.name);
      }
      for (const NameEntry& entry : local_modules[m]) {
        out.push_back(entry.name);
      }
      for (const Import& import : module_imports[m]) {
        if (import.is_pub) {
          out.push_back(import.name);
        }
      }
    };
    add(module);
    const u32 facade = modules[module]->facade_module;
    if (facade != NO_MODULE && facade != module) {
      add(facade);
    }
    return out;
  }

  void build_tree() {
    u32 root_file = NO_MODULE;
    for (u32 i = 0; i < static_cast<u32>(file_data.size()); ++i) {
      if (file_data[i].id == root) {
        root_file = i;
      }
    }
    if (root_file == NO_MODULE) {
      // The root file may be a staged source instead: staging names the
      // module then, and the tree is checked for a root once it has run.
      root_in_staging = true;
      return;
    }
    // A root named after the module it is hangs under nothing and is that
    // module; a package's entry file names nothing and is the fileless
    // root its other modules sit under.
    if (!file_data[root_file].name.empty()) {
      root_module_ = attach_named_root(root_file);
      if (out_of_arena) {
        return;
      }
    }
    if (root_module_ == NO_MODULE) {
      root_module_ =
          add_module("", root, file_data[root_file].items, NO_MODULE);
      if (out_of_arena) {
        return;
      }
      file_data[root_file].module = root_module_;
    }
    const u32 root_module = root_module_;
    // A facade checked as the root is a facade still: its public surface
    // is in scope without a `use`, the way the staged copy's is.
    if (file_data[root_file].is_facade) {
      modules[root_module]->is_prelude = true;
      prelude_modules.push_back(root_module);
      modules[root_module]->facade_module = root_module;
    }

    for (u32 i = 0; i < static_cast<u32>(file_data.size()); ++i) {
      if (i == root_file) {
        continue;
      }
      attach_module(root_module, file_data[i].name, i);
      if (out_of_arena) {
        return;
      }
      // The manifest's `[lib]` file is the package's facade: a use that
      // opens the package reaches its surface without naming the module
      // it sits in. Unlike a staged prelude it is not in scope without
      // a `use`, so it is no prelude here.
      if (file_data[i].is_facade && file_data[i].module != NO_MODULE) {
        modules[root_module]->facade_module = file_data[i].module;
      }
    }

    for (const FileData& file : file_data) {
      if (file.module == NO_MODULE) {
        const u32 index = bag.emit<i18n::Key::AnalyzerSourceFileHasNoModule>(
            DiagCode::UnreachableFile, file.path);
        (void)index;
      }
    }
  }

  // Splits a slash-separated module name into segments, dropping a
  // trailing `.al` so a staged source path names the same module as the
  // manifest path it came from.
  static std::vector<std::string_view> split_segments(std::string_view name) {
    std::vector<std::string_view> segments;
    usize start = 0;
    while (start <= name.size()) {
      usize slash = name.find('/', start);
      if (slash == std::string_view::npos) {
        slash = name.size();
      }
      std::string_view segment = name.substr(start, slash - start);
      if (segment.ends_with(path::SOURCE_EXTENSION)) {
        segment.remove_suffix(path::SOURCE_EXTENSION.size());
      }
      if (!segment.empty()) {
        segments.push_back(segment);
      }
      start = slash + 1;
    }
    return segments;
  }

  // Attaches one listed file under the root, creating fileless
  // intermediate nodes for slash-separated names (`utils/io`
  // becomes root -> `utils` -> `utils::io`).
  void attach_module(u32 root_module, std::string_view slash_name, u32 file) {
    file_data[file].module = attach_chain(root_module, slash_name, file, false);
  }

  // The chain behind one listed file: the leaf module and the fileless
  // nodes above it. `NO_MODULE` as the parent makes the chain the top of
  // the tree, which a named root is. A staged chain is toolchain sources
  // wherever it sits, the way the prelude's is.
  u32 attach_chain(u32 root_module,
                   std::string_view slash_name,
                   u32 file,
                   bool staged) {
    u32 parent = root_module;
    std::string prefix;
    usize start = 0;
    while (start <= slash_name.size()) {
      usize slash = slash_name.find('/', start);
      if (slash == std::string_view::npos) {
        slash = slash_name.size();
      }
      const std::string_view segment = slash_name.substr(start, slash - start);
      const std::string child_path = prefix.empty()
                                         ? std::string(segment)
                                         : prefix + "::" + std::string(segment);
      const bool leaf = slash == slash_name.size();
      u32 child =
          parent == NO_MODULE ? NO_MODULE : find_child_module(parent, segment);
      if (child == NO_MODULE) {
        child = add_module(
            child_path, leaf ? file_data[file].id : source::UNKNOWN_FILE,
            leaf ? file_data[file].items : std::span<const ast::ItemIdx>{},
            parent);
        if (out_of_arena) {
          return NO_MODULE;
        }
        if (parent != NO_MODULE) {
          module_children[parent].push_back(child);
          children_by_name_[parent].emplace(module_name(child), child);
        }
        if (staged) {
          modules[child]->is_staged = true;
        }
      } else if (leaf) {
        diag::DiagnosticBuilder builder =
            bag.build<i18n::Key::AnalyzerDuplicateModule>(
                DiagCode::DuplicateModule, slash_name);
        if (file_data[file].id != source::UNKNOWN_FILE) {
          builder.primary(diag::file_origin(file_data[file].id));
        }
        (void)builder.emit();
        return NO_MODULE;
      }
      parent = child;
      prefix = child_path;
      start = slash + 1;
    }
    return parent;
  }

  // A root named after the module it is: a single-file check of a project
  // source names the member's path, so the file is that member rather
  // than a fileless root beside the staged copy of it. The name is the
  // member's path within its package, so the modules above the leaf are
  // the package's, and a package is the toolchain's exactly when the
  // policies say so.
  u32 attach_named_root(u32 root_file) {
    const std::vector<std::string_view> segments =
        split_segments(file_data[root_file].name);
    if (segments.empty()) {
      return NO_MODULE;
    }
    // The segments carry no source extension, and a module path does not
    // either, so the chain is built from them rather than from the file
    // name.
    std::string slash;
    for (const std::string_view segment : segments) {
      if (!slash.empty()) {
        slash.push_back('/');
      }
      slash.append(segment);
    }
    const u32 leaf = attach_chain(NO_MODULE, slash, root_file,
                                  is_policy_package(segments.front()));
    if (leaf != NO_MODULE) {
      file_data[root_file].module = leaf;
    }
    return leaf;
  }

  // Whether the caller's policies name `package`: the package's own, the
  // project's members, and the path dependencies all appear there.
  bool is_policy_package(std::string_view package) const {
    for (const PackagePolicy& policy : package_policies_) {
      if (policy.package == package) {
        return true;
      }
    }
    return false;
  }

  // Attaches one module of a dependency under the fileless root the
  // package opens, nesting slash-separated names the way attach_module
  // nests a package's own files under the entry module. The module
  // belongs to the dependency, so a `use` from inside the package
  // stays inside it and the export list does not trim it.
  void attach_dependency_module(u32 root_module,
                                u32 dependency,
                                std::string_view slash_name,
                                const ParsedModule& input) {
    if (slash_name.empty()) {
      // A summary's root module: the items sit on the fileless root the
      // package was staged behind.
      const u32 root = root_module;
      modules[root]->items = input.items;
      modules[root]->is_summary = input.input.id == source::UNKNOWN_FILE;
      modules[root]->summary_symbols = input.input.summary_symbols;
      modules[root]->summary_generic_names = input.input.summary_generic_names;
      modules[root]->summary_storage = input.input.summary_storage;
      modules[root]->summary_strings = input.input.summary_strings;
      modules[root]->summary_needs_drop = input.input.summary_needs_drop;
      modules[root]->summary_not_movable = input.input.summary_not_movable;
      return;
    }
    u32 parent = root_module;
    std::string prefix(std::string(modules[root_module]->path));
    usize start = 0;
    while (start <= slash_name.size()) {
      usize slash = slash_name.find('/', start);
      if (slash == std::string_view::npos) {
        slash = slash_name.size();
      }
      const std::string_view segment = slash_name.substr(start, slash - start);
      const std::string child_path = prefix + "::" + std::string(segment);
      const bool leaf = slash == slash_name.size();
      u32 child = find_child_module(parent, segment);
      if (child == NO_MODULE) {
        child = add_module(
            child_path, leaf ? input.input.id : source::UNKNOWN_FILE,
            leaf ? input.items : std::span<const ast::ItemIdx>{}, parent);
        if (leaf && input.input.id == source::UNKNOWN_FILE) {
          // A summary spelled this module's items; nothing in it lowers,
          // and its symbols are what a call out of the package links by.
          modules[child]->is_summary = true;
          modules[child]->summary_symbols = input.input.summary_symbols;
          modules[child]->summary_generic_names =
              input.input.summary_generic_names;
          modules[child]->summary_storage = input.input.summary_storage;
          modules[child]->summary_strings = input.input.summary_strings;
          modules[child]->summary_needs_drop = input.input.summary_needs_drop;
          modules[child]->summary_not_movable = input.input.summary_not_movable;
        }
        if (out_of_arena) {
          return;
        }
        module_children[parent].push_back(child);
        children_by_name_[parent].emplace(module_name(child), child);
        module_roots_[child] = dependency;
      } else if (leaf) {
        diag::DiagnosticBuilder builder =
            bag.build<i18n::Key::AnalyzerDuplicateModule>(
                DiagCode::DuplicateModule, slash_name);
        if (input.input.id != source::UNKNOWN_FILE) {
          builder.primary(diag::file_origin(input.input.id));
        }
        (void)builder.emit();
        return;
      }
      parent = child;
      prefix = child_path;
      start = slash + 1;
    }
  }

  // Stages the path dependencies behind their fileless package roots,
  // the way the staged standard library sits behind its project roots,
  // but as ordinary modules: a dependency's surface is its `[modules]
  // export` list, reached by `use`, never an implicit prelude, and
  // nothing reserves its names the way the standard library's do.
  bool stage_dependencies(std::span<const DependencyPackage> dependencies) {
    for (const DependencyPackage& dependency : dependencies) {
      u32 root_module = NO_MODULE;
      for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
        if (modules[m]->path == dependency.identity &&
            parents[m] == NO_MODULE) {
          root_module = m;
          break;
        }
      }
      // The pipeline names a package that would share a root before
      // resolution, so reaching this means a tree was assembled by
      // hand: two packages behind one spelling cannot both be right.
      if (root_module != NO_MODULE) {
        const u32 index = bag.emit<i18n::Key::AnalyzerDuplicateModule>(
            DiagCode::DuplicateModule, diag::Span{}, dependency.identity);
        (void)index;
        return false;
      }
      root_module =
          add_module(std::string(dependency.identity), source::UNKNOWN_FILE,
                     std::span<const ast::ItemIdx>{}, NO_MODULE);
      if (out_of_arena) {
        return false;
      }
      const u32 root_index = static_cast<u32>(package_roots_.size());
      package_roots_.push_back(PackageRoot{dependency.identity, dependency.head,
                                           root_module, true,
                                           dependency.exports});
      module_roots_[root_module] = root_index;
      for (const ParsedModule& input : dependency.modules) {
        attach_dependency_module(root_module, root_index, input.input.name,
                                 input);
        if (out_of_arena) {
          return false;
        }
      }
    }
    return true;
  }

  void collect_locals() {
    for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
          profiler, modules[m]->trace_name(), "frontend");
      for (ast::ItemIdx item : modules[m]->items) {
        const ast::ItemNode& node = ast.items[item];
        std::string_view name = node.name();
        using I = ast::ItemKind;
        switch (node.kind) {
          case I::Struct:
          case I::Enum: {
            local_types[m].push_back(NameEntry{name});
            local_values[m].push_back(NameEntry{name});
            break;
          }
          case I::Spec: {
            local_specs[m].push_back(NameEntry{name});
            break;
          }
          case I::Fn:
          case I::Intrinsic:
          case I::Static:
          case I::Const: {
            local_values[m].push_back(NameEntry{name});
            break;
          }
          case I::Extern: {
            for (const ast::ItemExternFn& fn :
                 node.payload.get<ast::ItemExtern>().fns) {
              local_values[m].push_back(NameEntry{fn.name.name});
            }
            break;
          }
          case I::Use:
          case I::Impl: break;
        }
      }
      for (u32 child : module_children[m]) {
        local_modules[m].push_back(NameEntry{module_name(child)});
      }
    }
  }

  // Injects implicit imports of every public prelude item into
  // every non-prelude module. Locals and explicit uses win silently;
  // the imports never re-export (is_pub false).
  void inject_prelude() {
    // Every name a module already answers to: its own declarations, and the
    // imports it wrote itself. The injection below asks that of every module
    // for every name the prelude offers, and answering it by scanning items
    // and a list that grows with the injection is what made the prelude cost
    // the square of its own surface.
    std::vector<std::unordered_set<NameKey, NameKeyHash>> own_names(
        modules.size());
    for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
      for (const NameEntry& entry : local_types[m]) {
        own_names[m].insert(make_name_key(entry.name, Namespace::Type));
      }
      for (const NameEntry& entry : local_specs[m]) {
        own_names[m].insert(make_name_key(entry.name, Namespace::Spec));
      }
      for (const NameEntry& entry : local_values[m]) {
        own_names[m].insert(make_name_key(entry.name, Namespace::Value));
      }
      for (const NameEntry& entry : local_modules[m]) {
        own_names[m].insert(make_name_key(entry.name, Namespace::Module));
      }
      for (const Import& import : module_imports[m]) {
        own_names[m].insert(make_name_key(import.name, import.ns));
      }
    }
    std::unordered_set<NameKey, NameKeyHash> injected;
    // The requests the preludes make, in call order, deduplicated by the
    // first facade to offer a name. The per-module pass below reads these
    // instead of walking every module once per name: a module answers
    // for its own handful of names, and the requests it does not answer
    // become its imports in request order.
    struct InjectRequest {
      std::string_view name;
      Namespace ns;
      u32 target;
      std::string_view member;
      u32 skip;
    };
    std::vector<InjectRequest> requests;
    std::unordered_map<NameKey, u32, NameKeyHash> request_slot;
    for (u32 prelude : prelude_modules) {
      // A facade's re-exports resolve first: a `pub use` names the
      // surface the facade stands in for, and resolution is idempotent,
      // so the later sweep over every module is unaffected.
      resolve_exports(prelude);
      for (ast::ItemIdx item : modules[prelude]->items) {
        const ast::ItemNode& node = ast.items[item];
        if (!node.is_pub) {
          continue;
        }
        const std::string_view name = node.name();
        using I = ast::ItemKind;
        const Namespace namespaces[] = {Namespace::Type, Namespace::Spec,
                                        Namespace::Value, Namespace::Module};
        for (Namespace ns : namespaces) {
          const bool declared =
              (ns == Namespace::Type &&
               (node.kind == I::Struct || node.kind == I::Enum)) ||
              (ns == Namespace::Spec && node.kind == I::Spec) ||
              (ns == Namespace::Value &&
               (node.kind == I::Struct || node.kind == I::Enum ||
                node.kind == I::Fn || node.kind == I::Intrinsic ||
                node.kind == I::Static || node.kind == I::Const));
          if (!declared) {
            continue;
          }
          const NameKey key = make_name_key(name, ns);
          if (injected.insert(key).second) {
            request_slot.emplace(key, static_cast<u32>(requests.size()));
            requests.push_back(InjectRequest{name, ns, prelude, name, prelude});
          }
        }
      }
      // A facade re-exports what its siblings declare, so the resolved
      // import rides along: the name stays visible without a `use`, and
      // the target is the declaration itself rather than the facade.
      for (const Import& reexport : module_imports[prelude]) {
        if (!reexport.is_pub) {
          continue;
        }
        const NameKey key = make_name_key(reexport.name, reexport.ns);
        if (injected.insert(key).second) {
          request_slot.emplace(key, static_cast<u32>(requests.size()));
          requests.push_back(InjectRequest{reexport.name, reexport.ns,
                                           reexport.target_module,
                                           reexport.member, prelude});
        }
      }
    }
    // A module's own names answer the requests they match, so the marks
    // are set from the snapshot the sets above took and the rest of the
    // requests become the module's imports in request order.
    std::vector<u8> answered(requests.size(), 0);
    for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
      std::fill(answered.begin(), answered.end(), 0);
      const auto mark = [&](std::string_view name, Namespace ns) {
        const auto found = request_slot.find(make_name_key(name, ns));
        if (found != request_slot.end()) {
          answered[found->second] = 1;
        }
      };
      for (const NameEntry& entry : local_types[m]) {
        mark(entry.name, Namespace::Type);
      }
      for (const NameEntry& entry : local_specs[m]) {
        mark(entry.name, Namespace::Spec);
      }
      for (const NameEntry& entry : local_values[m]) {
        mark(entry.name, Namespace::Value);
      }
      for (const NameEntry& entry : local_modules[m]) {
        mark(entry.name, Namespace::Module);
      }
      for (const Import& import : module_imports[m]) {
        mark(import.name, import.ns);
      }
      for (u32 r = 0; r < requests.size(); ++r) {
        const InjectRequest& request = requests[r];
        if (request.skip == m || answered[r]) {
          continue;
        }
        module_imports[m].push_back(Import{request.name, request.ns,
                                           request.target, request.member,
                                           false, /*injected=*/true});
      }
    }
  }

  // Resolves one module's imports, chasing re-exports recursively.
  // Public uses resolve first so later uses (including `self::` ones)
  // observe a complete export set regardless of declaration order.
  void resolve_exports(u32 module) {
    if (exports_state[module] == 2) {
      return;
    }
    if (exports_state[module] == 1) {
      const u32 index = bag.emit<i18n::Key::PkgDependencyCycleInReExports>(
          DiagCode::UnresolvedImport,
          modules[module]->items.empty()
              ? diag::Span{}
              : ast.items[modules[module]->items[0]].span);
      (void)index;
      exports_state[module] = 2;
      return;
    }
    exports_state[module] = 1;

    // Resolve public uses
    for (ast::ItemIdx item : modules[module]->items) {
      if (ast.items[item].kind != ast::ItemKind::Use) {
        continue;
      }
      if (ast.items[item].is_pub) {
        resolve_use(module, item, ast::StmtIdx::invalid());
      }
    }

    // Resolve private uses
    for (ast::ItemIdx item : modules[module]->items) {
      if (ast.items[item].kind != ast::ItemKind::Use) {
        continue;
      }
      if (!ast.items[item].is_pub) {
        resolve_use(module, item, ast::StmtIdx::invalid());
      }
    }
    exports_state[module] = 2;
  }

  const std::vector<NameEntry>& names_in(u32 module, Namespace ns) const {
    return ns == Namespace::Type    ? local_types[module]
           : ns == Namespace::Spec  ? local_specs[module]
           : ns == Namespace::Value ? local_values[module]
                                    : local_modules[module];
  }

  void add_import(u32 module,
                  ast::ItemIdx use,
                  std::string_view name,
                  Namespace ns,
                  u32 target,
                  std::string_view member) {
    const ast::ItemNode& use_node = ast.items[use];
    // Whether the use names what a facade already put in scope: set
    // when the import below replaces the facade's.
    bool redundant = false;
    if (has_name(names_in(module, ns), name)) {
      const u32 index = bag.emit<i18n::Key::AnalyzerConflictsWithLocalItem>(
          DiagCode::AmbiguousImport, use_node.span, name);
      (void)index;
      return;
    }
    for (usize i = 0; i < module_imports[module].size(); ++i) {
      const Import& prior = module_imports[module][i];
      if (prior.ns != ns || prior.name != name) {
        continue;
      }
      // An explicit import shadows the facade's; two explicit imports
      // under one name are still an ambiguity (two
      // surfaces: the facade is a default, not a lock).
      if (!prior.injected) {
        const auto prior_span =
            use_spans_by_module_[module].find(NameKey{name, ns});
        // An import naming exactly what an earlier import already names
        // changes nothing: the first binding stands, the repeat is a
        // warning, and the editor grays it. Two imports under one name
        // that resolve differently keep the ambiguity error.
        if (prior.target_module == target && prior.member == member) {
          diag::DiagnosticBuilder builder =
              bag.build<i18n::Key::AnalyzerRepeatedImport>(
                  DiagCode::DuplicateImport, name);
          builder.primary(use_node.span);
          if (prior_span != use_spans_by_module_[module].end()) {
            builder.related(
                prior_span->second,
                i18n::text<i18n::Key::AnalyzerPreviouslyImportedHere>(
                    bag.language()));
          }
          (void)builder.emit();
          return;
        }
        diag::DiagnosticBuilder builder =
            bag.build<i18n::Key::AnalyzerDuplicateImport>(
                DiagCode::AmbiguousImport, name);
        builder.primary(use_node.span);
        if (prior_span != use_spans_by_module_[module].end()) {
          builder.related(prior_span->second,
                          i18n::text<i18n::Key::AnalyzerPreviouslyImportedHere>(
                              bag.language()));
        }
        (void)builder.emit();
        return;
      }
      // An explicit import that names exactly what the facade put in
      // scope is the same import twice: the linter reads the mark off
      // the import that replaces it. An aliased use lands here under
      // its alias's name, which no facade import matches, so it never
      // reads as redundant.
      redundant = prior.target_module == target && prior.member == member;
      module_imports[module].erase(module_imports[module].begin() +
                                   static_cast<isize>(i));
      break;
    }
    use_spans_by_module_[module].insert_or_assign(NameKey{name, ns},
                                                  use_node.span);
    module_imports[module].push_back(
        Import{name, ns, target, member, use_node.is_pub, false, redundant});
  }

  bool lookup_local(u32 module, std::string_view member, Namespace ns) const {
    return has_name(names_in(module, ns), member);
  }

  // Binds one resolved use. An item-level use binds into the module's
  // namespaces, where the duplicate and ambiguity rules the block
  // structure cannot express are enforced; a block-scoped one is only
  // recorded, and the checker enforces the scoping rules against the
  // block structure it walks.
  void bind(u32 module,
            ast::ItemIdx use,
            ast::StmtIdx stmt,
            std::string_view name,
            Namespace ns,
            u32 target,
            std::string_view member) {
    if (!stmt.is_valid()) {
      add_import(module, use, name, ns, target, member);
      return;
    }
    if (ns == Namespace::Module) {
      // A module import binds the module itself: the checker's path
      // walk reads the module the name reached, so the record carries
      // the module index rather than a (module, member) pair.
      const u32 opened = find_child_module(target, member);
      FPAG_DCHECK_MSG(opened != NO_MODULE,
                      "a module import binds a module the walk reached");
      module_scoped_imports[module].push_back(ScopedImport{
          stmt, Import{name, ns, opened, member, false, false, false}});
      return;
    }
    module_scoped_imports[module].push_back(ScopedImport{
        stmt, Import{name, ns, target, member, false, false, false}});
  }

  // Walks one module's bodies for the uses they declare, resolving each
  // the way an item-level use is. A use is a statement, so the walk
  // descends through the statements and the expressions that hold
  // blocks: nested blocks, the branches of an if, the arms of a match,
  // loop bodies, and closure bodies.
  void collect_scoped_uses(u32 module) {
    for (ast::ItemIdx item : modules[module]->items) {
      const ast::ItemNode& node = ast.items[item];
      switch (node.kind) {
        case ast::ItemKind::Fn: {
          collect_block_uses(module, node.payload.get<ast::ItemFn>().body);
          break;
        }
        case ast::ItemKind::Impl: {
          for (ast::ItemIdx method :
               node.payload.get<ast::ItemImpl>().methods) {
            collect_block_uses(
                module, ast.items[method].payload.get<ast::ItemFn>().body);
          }
          for (ast::ItemIdx const_item :
               node.payload.get<ast::ItemImpl>().consts) {
            collect_expr_uses(
                module,
                ast.items[const_item].payload.get<ast::ItemConst>().init);
          }
          break;
        }
        // An initializer is checked in the module's scope, so a use it
        // declares binds for the reads inside it.
        case ast::ItemKind::Const: {
          collect_expr_uses(module, node.payload.get<ast::ItemConst>().init);
          break;
        }
        case ast::ItemKind::Static: {
          collect_expr_uses(module, node.payload.get<ast::ItemStatic>().init);
          break;
        }
        default: break;
      }
    }
  }

  void collect_block_uses(u32 module, ast::BlockIdx block) {
    if (!block.is_valid() || ast.exhausted()) {
      return;
    }
    for (ast::StmtIdx stmt : ast.blocks[block].statements) {
      const ast::StmtNode& node = ast.stmts[stmt];
      switch (node.kind) {
        case ast::StmtKind::Use: {
          resolve_use(module, ast::ItemIdx::invalid(), stmt);
          break;
        }
        case ast::StmtKind::Decl: {
          collect_expr_uses(module, node.payload.get<ast::StmtDecl>().init);
          break;
        }
        case ast::StmtKind::Reassign: {
          collect_expr_uses(module,
                            node.payload.get<ast::StmtReassign>().place);
          collect_expr_uses(module,
                            node.payload.get<ast::StmtReassign>().value);
          break;
        }
        case ast::StmtKind::Expr: {
          collect_expr_uses(module, node.payload.get<ast::StmtExpr>().value);
          break;
        }
      }
    }
    // A block's trailing expression is checked with the block's scope,
    // so a use it holds binds for the reads inside it too.
    if (ast.blocks[block].value.is_valid()) {
      collect_expr_uses(module, ast.blocks[block].value);
    }
  }

  void collect_expr_uses(u32 module, ast::ExprIdx expr) {
    if (!expr.is_valid() || ast.exhausted()) {
      return;
    }
    const ast::ExprNode& node = ast.exprs[expr];
    switch (node.kind) {
      case ast::ExprKind::Literal:
      case ast::ExprKind::Path:
      case ast::ExprKind::Break:
      case ast::ExprKind::Continue:
      case ast::ExprKind::Asm: break;
      case ast::ExprKind::Struct: {
        for (const ast::ExprFieldInit& field :
             node.payload.get<ast::ExprStruct>().init) {
          collect_expr_uses(module, field.value);
        }
        collect_expr_uses(module,
                          node.payload.get<ast::ExprStruct>().base_expr);
        break;
      }
      case ast::ExprKind::Tuple: {
        for (ast::ExprIdx element :
             node.payload.get<ast::ExprTuple>().elements) {
          collect_expr_uses(module, element);
        }
        break;
      }
      case ast::ExprKind::Array: {
        for (ast::ExprIdx element :
             node.payload.get<ast::ExprArray>().elements) {
          collect_expr_uses(module, element);
        }
        collect_expr_uses(module, node.payload.get<ast::ExprArray>().repeat);
        break;
      }
      case ast::ExprKind::Unary:
        collect_expr_uses(module, node.payload.get<ast::ExprUnary>().inner);
        break;
      case ast::ExprKind::Borrow:
        collect_expr_uses(module, node.payload.get<ast::ExprBorrow>().inner);
        break;
      case ast::ExprKind::Deref:
        collect_expr_uses(module, node.payload.get<ast::ExprDeref>().inner);
        break;
      case ast::ExprKind::Binary:
        collect_expr_uses(module, node.payload.get<ast::ExprBinary>().lhs);
        collect_expr_uses(module, node.payload.get<ast::ExprBinary>().rhs);
        break;
      case ast::ExprKind::Cast:
        collect_expr_uses(module, node.payload.get<ast::ExprCast>().inner);
        break;
      case ast::ExprKind::Call: {
        collect_expr_uses(module, node.payload.get<ast::ExprCall>().callee);
        for (ast::ExprIdx argument : node.payload.get<ast::ExprCall>().args) {
          collect_expr_uses(module, argument);
        }
        break;
      }
      case ast::ExprKind::MethodCall: {
        collect_expr_uses(module,
                          node.payload.get<ast::ExprMethodCall>().receiver);
        for (ast::ExprIdx argument :
             node.payload.get<ast::ExprMethodCall>().args) {
          collect_expr_uses(module, argument);
        }
        break;
      }
      case ast::ExprKind::Field:
        collect_expr_uses(module, node.payload.get<ast::ExprField>().receiver);
        break;
      case ast::ExprKind::Index:
        collect_expr_uses(module, node.payload.get<ast::ExprIndex>().receiver);
        collect_expr_uses(module, node.payload.get<ast::ExprIndex>().index);
        break;
      case ast::ExprKind::Question:
        collect_expr_uses(module, node.payload.get<ast::ExprQuestion>().inner);
        break;
      case ast::ExprKind::If: {
        collect_cond_uses(module, node.payload.get<ast::ExprIf>().cond);
        collect_block_uses(module, node.payload.get<ast::ExprIf>().then_block);
        collect_block_uses(module, node.payload.get<ast::ExprIf>().else_block);
        break;
      }
      case ast::ExprKind::Match: {
        collect_expr_uses(module, node.payload.get<ast::ExprMatch>().scrutinee);
        for (const ast::ExprMatchArm& arm :
             node.payload.get<ast::ExprMatch>().arms) {
          collect_expr_uses(module, arm.guard);
          collect_expr_uses(module, arm.body);
        }
        break;
      }
      case ast::ExprKind::Loop:
        collect_block_uses(module, node.payload.get<ast::ExprLoop>().body);
        break;
      case ast::ExprKind::While: {
        collect_cond_uses(module, node.payload.get<ast::ExprWhile>().cond);
        collect_block_uses(module, node.payload.get<ast::ExprWhile>().body);
        break;
      }
      case ast::ExprKind::Block:
        collect_block_uses(module, node.payload.get<ast::ExprBlock>().block);
        break;
      case ast::ExprKind::Return:
        collect_expr_uses(module, node.payload.get<ast::ExprReturn>().value);
        break;
      case ast::ExprKind::Range:
        collect_expr_uses(module, node.payload.get<ast::ExprRange>().start);
        collect_expr_uses(module, node.payload.get<ast::ExprRange>().end);
        break;
      case ast::ExprKind::Closure:
        collect_expr_uses(module, node.payload.get<ast::ExprClosure>().body);
        break;
    }
  }

  void collect_cond_uses(u32 module, ast::CondIdx cond) {
    if (!cond.is_valid()) {
      return;
    }
    collect_expr_uses(module, ast.conds[cond].init);
  }

  // The item that declares `member` in `module`'s `ns` namespace, or an
  // invalid index when the name is a module rather than an item.
  ast::ItemIdx find_declaration(u32 module,
                                std::string_view member,
                                Namespace ns) const {
    using I = ast::ItemKind;
    if (ns == Namespace::Module) {
      return ast::ItemIdx::invalid();
    }
    for (ast::ItemIdx item : modules[module]->items) {
      const ast::ItemNode& node = ast.items[item];
      const bool in_ns = (ns == Namespace::Type &&
                          (node.kind == I::Struct || node.kind == I::Enum)) ||
                         (ns == Namespace::Spec && node.kind == I::Spec) ||
                         (ns == Namespace::Value &&
                          (node.kind == I::Struct || node.kind == I::Enum ||
                           node.kind == I::Fn || node.kind == I::Intrinsic ||
                           node.kind == I::Static || node.kind == I::Const));
      if (in_ns && node.name() == member) {
        return item;
      }
      if (ns == Namespace::Value && node.kind == I::Extern) {
        for (const ast::ItemExternFn& fn :
             node.payload.get<ast::ItemExtern>().fns) {
          if (fn.name.name == member) {
            return item;
          }
        }
      }
    }
    return ast::ItemIdx::invalid();
  }

  // Whether `item` declared by `declaring` is reachable from `from`:
  // its own module always, every other module only when it is `pub`. A
  // module path that crossed a package boundary was already trimmed to
  // the dependency's export list.
  bool declaration_visible(u32 from, u32 declaring, ast::ItemIdx item) const {
    if (from == declaring || !item.is_valid()) {
      return true;
    }
    return ast.items[item].is_pub;
  }

  // Looks a member up in a module's public imports (re-exports).
  bool lookup_reexport(u32 module,
                       std::string_view member,
                       Namespace ns,
                       u32& target_out,
                       std::string_view& member_out) const {
    for (const Import& import : module_imports[module]) {
      if (import.is_pub && import.ns == ns && import.name == member) {
        target_out = import.target_module;
        member_out = import.member;
        return true;
      }
    }
    return false;
  }

  // The item `name` answers to in the importing module's own scope:
  // its locals, then every import the module carries, its own and the
  // prelude's. What a use's head can name before the walk opens
  // anything. Nullopt when the name is no member there.
  std::optional<ast::ItemIdx> find_head_declaration(u32 module,
                                                    std::string_view name,
                                                    Namespace ns) const {
    if (ns == Namespace::Module) {
      return std::nullopt;
    }
    if (lookup_local(module, name, ns)) {
      return find_declaration(module, name, ns);
    }
    for (const Import& import : module_imports[module]) {
      if (import.ns == ns && import.name == name) {
        return find_declaration(import.target_module, import.member, ns);
      }
    }
    return std::nullopt;
  }

  std::string_view namespace_kind_name(Namespace ns) const {
    switch (ns) {
      case Namespace::Type: return "type";
      case Namespace::Spec: return "spec";
      case Namespace::Value: return "value";
      case Namespace::Module: return "module";
    }
    return "module";
  }

  // The item `name` declares in `scope`'s namespaces, following the
  // facade a package root opens onto and the re-exports both carry:
  // what a member of the walk's position can be. Nullopt when the name
  // is no member there.
  std::optional<ast::ItemIdx> find_member_declaration(u32 scope,
                                                      std::string_view name,
                                                      Namespace ns) {
    if (ns == Namespace::Module) {
      return std::nullopt;
    }
    if (lookup_local(scope, name, ns)) {
      return find_declaration(scope, name, ns);
    }
    const u32 facade = modules[scope]->facade_module;
    if (facade == NO_MODULE || facade == scope) {
      return std::nullopt;
    }
    if (lookup_local(facade, name, ns)) {
      return find_declaration(facade, name, ns);
    }
    u32 target = NO_MODULE;
    std::string_view member;
    if (exports_state[facade] == 0) {
      resolve_exports(facade);
    }
    if (lookup_reexport(facade, name, ns, target, member) &&
        target != NO_MODULE) {
      return find_declaration(target, member, ns);
    }
    return std::nullopt;
  }

  // Reports the segment of a `use` path that names a type, spec, or
  // value where only a module can stand: the walk opens modules, and a
  // member rides on the type only in a path expression. When the final
  // segment is a variant of the enum the segment names, the diagnostic
  // says so at the enum, since the variant is what the spelling is
  // usually after.
  void emit_rides_on_type(u32 scope,
                          const ast::Ident& segment,
                          std::string_view member,
                          Namespace ns) {
    diag::DiagnosticBuilder builder =
        bag.build<i18n::Key::AnalyzerImportRidesOnType>(
            DiagCode::ImportRidesOnType, segment.name, namespace_kind_name(ns));
    builder.primary(segment.span);
    if (ns == Namespace::Type) {
      const std::optional<ast::ItemIdx> declaration =
          find_member_declaration(scope, segment.name, ns);
      if (declaration.has_value() && declaration->is_valid() &&
          ast.items[*declaration].kind == ast::ItemKind::Enum) {
        for (const ast::ItemEnumVariant& variant :
             ast.items[*declaration].payload.get<ast::ItemEnum>().variants) {
          if (variant.name.name == member) {
            builder.related(
                ast.items[*declaration].span,
                i18n::format<i18n::Key::AnalyzerImportVariantOfEnum>(
                    bag.language(), member));
            break;
          }
        }
      }
    }
    (void)builder.emit();
  }

  // Resolves one use, item-level or block-scoped. An item-level one
  // binds into the module's namespaces; a block-scoped one is recorded
  // with its statement for the checker to bind positionally.
  void resolve_use(u32 module, ast::ItemIdx use, ast::StmtIdx stmt) {
    const ast::ItemUse& payload =
        stmt.is_valid() ? ast.stmts[stmt].payload.get<ast::ItemUse>()
                        : ast.items[use].payload.get<ast::ItemUse>();
    const diag::Span span =
        stmt.is_valid() ? ast.stmts[stmt].span : ast.items[use].span;
    const ast::Path& path = ast.paths[payload.path];
    std::vector<std::string_view> segments;
    for (const ast::Ident& segment : path.segments) {
      segments.push_back(segment.name);
    }
    if (segments.size() < 2) {
      const u32 index = bag.emit<i18n::Key::AnalyzerImportNotQualified>(
          DiagCode::UnresolvedImport, span);
      (void)index;
      return;
    }
    u32 current = NO_MODULE;
    const std::string_view head = segments[0];
    // The head opens a package when it spells one of the tree's
    // package roots: the staged standard library's members and the
    // path dependencies. A package root wins over a module of the
    // same name, so a dependency is reached by its identity and a
    // same-named module by `package::` or `self::`.
    u32 opened_root = NO_PACKAGE_ROOT;
    // The head spent two segments opening the member root: a project
    // head names the project, and the segment after it names the
    // member package.
    bool nested = false;
    if (head == "package") {
      // The root of the package this module belongs to: each package's
      // modules hang under their own root, so the top of the parent
      // chain is that root.
      current = module;
      while (parents[current] != NO_MODULE) {
        current = parents[current];
      }
    } else if (head == package_name) {
      current = package_root_module();
    } else if (head == "self") {
      current = module;
    } else {
      // A project head opens a member's root: the head names the
      // project the dependency line bound, and the segment after it
      // names the member package. The member root is the walk's
      // starting module, one segment deeper than a flat head's.
      bool project_head = false;
      for (u32 i = 0; i < static_cast<u32>(package_roots_.size()); ++i) {
        if (!package_roots_[i].head.empty() && package_roots_[i].head == head) {
          project_head = true;
          if (segments.size() >= 3 &&
              package_roots_[i].identity == segments[1]) {
            current = package_roots_[i].module;
            opened_root = i;
            nested = true;
            break;
          }
        }
      }
      if (project_head && !nested && segments.size() >= 2) {
        // A member the project declares but this build does not select
        // is a manifest line away, so the diagnostic names the member
        // and the dependency that would select it rather than reading
        // the segment as an unresolved name.
        const std::string_view member = segments[1];
        const std::string_view hinted = std_hint_package(std_hints_, member);
        if (!hinted.empty()) {
          const u32 index =
              bag.emit<i18n::Key::AnalyzerProjectMemberNotSelected>(
                  DiagCode::UnresolvedImport, path.segments[1].span, member,
                  head, hinted);
          (void)index;
          return;
        }
        const u32 index = bag.emit<i18n::Key::AnalyzerProjectMemberMissing>(
            DiagCode::UnresolvedImport, path.segments[1].span, member, head);
        (void)index;
        return;
      }
      if (!nested) {
        for (u32 i = 0; i < static_cast<u32>(package_roots_.size()); ++i) {
          if (package_roots_[i].head.empty() &&
              package_roots_[i].identity == head) {
            current = package_roots_[i].module;
            opened_root = i;
            break;
          }
        }
      }
      if (opened_root == NO_PACKAGE_ROOT) {
        current = find_child_module(module, head);
      }
      if (current == NO_MODULE) {
        // `super` and `crate` are habits from neighboring languages and
        // name nothing here; say what the root is.
        if (head == "super" || head == "crate") {
          const u32 index = bag.emit<i18n::Key::AnalyzerPathHeadNotSupported>(
              DiagCode::SpellingSuggestion, path.segments[0].span, head);
          (void)index;
          return;
        }
        // A head that names a member is a use riding a type: the head
        // opens packages and modules only.
        for (Namespace ns : MEMBER_NAMESPACES) {
          if (find_head_declaration(module, head, ns).has_value()) {
            emit_rides_on_type(module, path.segments[0], segments.back(), ns);
            return;
          }
        }
        const std::vector<std::string_view> candidates =
            head_candidates(module);
        emit_unresolved(bag, DiagCode::UnresolvedImport, span, std_hints_,
                        "import", head, text::best_match(head, candidates),
                        path.segments[0].span);
        return;
      }
    }
    // A nested head (`std::core::...`) spent two segments opening the
    // member's root, so the module walk starts one segment deeper than
    // a flat head's.
    const usize walk_from = nested ? 2 : 1;
    for (usize i = walk_from; i + 1 < segments.size(); ++i) {
      const u32 parent = current;
      const u32 opened = find_child_module(current, segments[i]);
      if (opened == NO_MODULE) {
        // A segment that names a member is a use riding a type: the
        // walk opens modules, and `Type::variant` rides on the type
        // only in a path expression.
        for (Namespace ns : MEMBER_NAMESPACES) {
          if (find_member_declaration(current, segments[i], ns).has_value()) {
            emit_rides_on_type(current, path.segments[i], segments.back(), ns);
            return;
          }
        }
        std::vector<std::string_view> candidates;
        for (const auto& [name, child] : children_by_name_[parent]) {
          (void)child;
          candidates.push_back(name);
        }
        emit_unresolved(bag, DiagCode::UnresolvedImport, span, std_hints_,
                        "import", segments[i],
                        text::best_match(segments[i], candidates),
                        path.segments[i].span);
        return;
      }
      current = opened;
    }
    const std::string_view member = segments.back();
    // A use that crosses into a dependency reaches only that
    // package's `[modules] export` list. The module the member
    // lives in is the walk's result; a member that is itself a
    // module is imported by its own path, so the list names the
    // module the use imports rather than the one it names it from.
    // A use from inside the dependency stays inside it.
    if (opened_root != NO_PACKAGE_ROOT) {
      std::string module_path;
      for (usize i = walk_from; i + 1 < segments.size(); ++i) {
        if (!module_path.empty()) {
          module_path.push_back('/');
        }
        module_path.append(segments[i]);
      }
      if (lookup_local(current, member, Namespace::Module)) {
        if (module_path.empty()) {
          module_path = std::string(member);
        } else {
          module_path.push_back('/');
          module_path.append(member);
        }
      }
      if (!module_path.empty() &&
          emit_withheld_module(package_roots_, module_roots_, module,
                               opened_root, module_path, span, bag)) {
        return;
      }
    }
    const std::string_view name =
        payload.has_alias ? payload.alias.name : member;
    // Locals first: that needs no recursion, and a self-target cannot
    // cycle. Re-exports follow only for members locals lack.
    bool resolved = false;
    bool private_seen = false;
    u32 target = NO_MODULE;
    std::string_view final_member;
    // A struct or enum name occupies the type and value namespaces alike.
    const Namespace namespaces[] = {Namespace::Module, Namespace::Type,
                                    Namespace::Spec, Namespace::Value};
    // Reads `member` in one module's namespaces: locals, then the
    // module's public imports. A private hit reports itself and keeps
    // the caller from reading "unresolved" instead.
    const auto try_member = [&](u32 m) {
      for (Namespace ns : namespaces) {
        if (!lookup_local(m, member, ns)) {
          continue;
        }
        if (!declaration_visible(module, m, find_declaration(m, member, ns))) {
          if (!private_seen) {
            private_seen = true;
            const u32 index = bag.emit<i18n::Key::AnalyzerPrivateItem>(
                DiagCode::PrivateAccess, span, member);
            (void)index;
          }
          continue;
        }
        bind(module, use, stmt, name, ns, m, member);
        resolved = true;
      }
      if (resolved) {
        return;
      }
      if (m != module) {
        resolve_exports(m);
      }
      for (Namespace ns : namespaces) {
        if (!lookup_reexport(m, member, ns, target, final_member)) {
          continue;
        }
        if (!declaration_visible(module, target,
                                 find_declaration(target, final_member, ns))) {
          if (!private_seen) {
            private_seen = true;
            const u32 index = bag.emit<i18n::Key::AnalyzerPrivateItem>(
                DiagCode::PrivateAccess, span, member);
            (void)index;
          }
          continue;
        }
        bind(module, use, stmt, name, ns, target, final_member);
        resolved = true;
      }
    };
    try_member(current);
    // A name the package's prelude offers lives on the facade, not on
    // the fileless root the head opened: an explicit use reaches it the
    // way the injected import does, and shadows it.
    if (!resolved && !private_seen) {
      const u32 facade = modules[current]->facade_module;
      if (facade != NO_MODULE && facade != current) {
        try_member(facade);
      }
    }
    if (!resolved && !private_seen) {
      // A generic item is in the package, and a summary named it; what
      // a summary does not carry yet is its body. Saying so is the
      // difference between a missing item and one that cannot be used
      // yet.
      if (is_generic_item(modules[current]->summary_generic_names, member)) {
        const u32 index = bag.emit<i18n::Key::AnalyzerGenericItemUnavailable>(
            DiagCode::GenericItemUnavailable, span, member);
        (void)index;
        return;
      }
      const std::vector<std::string_view> candidates =
          member_candidates(current);
      emit_unresolved(bag, DiagCode::UnresolvedImport, span, std_hints_,
                      "import", member, text::best_match(member, candidates),
                      path.segments.back().span);
    }
  }

  ModuleTree run(source::FileId root_id,
                 std::span<const ParsedModule> inputs,
                 std::string_view package_name_in,
                 std::span<const ParsedModule> prelude,
                 std::span<const StdHint> std_hints,
                 std::span<const DependencyPackage> dependencies,
                 std::span<const PackagePolicy> package_policies) {
    package_name = package_name_in;
    root = root_id;
    std_hints_ = std_hints;
    package_policies_.assign(package_policies.begin(), package_policies.end());
    file_data.reserve(inputs.size());
    for (const ParsedModule& input : inputs) {
      file_data.push_back({input.input.id, input.input.name,
                           input.path.as_view(), input.items,
                           input.input.is_facade});
    }
    prelude_data.reserve(prelude.size());
    for (const ParsedModule& input : prelude) {
      prelude_data.push_back({input.input.id, input.input.name,
                              input.path.as_view(), input.items,
                              input.input.is_facade});
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "build-tree",
                                               "frontend");
      build_tree();
    }
    if (out_of_arena) {
      return ModuleTree{};
    }
    // A prelude package is a tree: slash-separated names nest, so
    // `core/prelude.al` and `core/mem.al` share a fileless `core` root
    // and can reach each other. Only a facade is a prelude, so only its
    // public surface is in scope without a `use`.
    const u32 modules_before = static_cast<u32>(modules.size());
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "stage-prelude",
                                               "frontend");
      for (FileData& file : prelude_data) {
        const std::vector<std::string_view> segments =
            split_segments(file.name);
        u32 parent = NO_MODULE;
        std::string prefix;
        for (usize seg = 0; seg < segments.size(); ++seg) {
          const bool leaf = seg + 1 == segments.size();
          const std::string child_path =
              prefix.empty() ? std::string(segments[seg])
                             : prefix + "::" + std::string(segments[seg]);
          u32 child = NO_MODULE;
          for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
            if (modules[m]->path == child_path && parents[m] == parent) {
              child = m;
              break;
            }
          }
          if (child == NO_MODULE) {
            child = add_module(
                child_path, leaf ? file.id : source::UNKNOWN_FILE,
                leaf ? file.items : std::span<const ast::ItemIdx>{}, parent);
            if (out_of_arena) {
              return ModuleTree{};
            }
            // The whole staged tree is toolchain sources, facades and
            // siblings alike; only facades are preludes.
            modules[child]->is_staged = true;
            if (leaf && file.id == root) {
              staged_root = child;
            }
          } else if (leaf) {
            // Two staged sources resolved to the same leaf: the later one
            // would silently overwrite the earlier module's items.
            const u32 index =
                bag.emit<i18n::Key::AnalyzerDuplicatePreludeModule>(
                    DiagCode::DuplicateModule,
                    file.id == source::UNKNOWN_FILE ? diag::Span{}
                                                    : diag::Span{file.id, 0, 0},
                    child_path);
            (void)index;
            continue;
          }
          // A top-level module has no parent to hang off, so the root
          // case skips the edge entirely.
          if (parent != NO_MODULE) {
            module_children[parent].push_back(child);
            children_by_name_[parent].emplace(module_name(child), child);
          }
          prefix = child_path;
          parent = child;
        }
        file.module = parent;
        if (file.is_facade) {
          modules[parent]->is_prelude = true;
          prelude_modules.push_back(parent);
          // The facade is the package's implicit surface: the fileless
          // root the facade hangs under remembers it, so a use that
          // opens the package reaches the surface without naming the
          // facade's own module.
          u32 root = parent;
          while (parents[root] != NO_MODULE) {
            root = parents[root];
          }
          modules[root]->facade_module = parent;
        }
      }
    }
    // The staged count stops at the standard library: a path
    // dependency's modules are the program's own, counted like any
    // other module rather than read as toolchain sources.
    const u32 staged_modules =
        static_cast<u32>(modules.size()) - modules_before;
    if (root_in_staging && staged_root == NO_MODULE) {
      // Neither the package's files nor the staged ones hold the root
      // file, so there is nothing to attach a tree to.
      const u32 index = bag.emit<i18n::Key::AnalyzerRootFileNotAModuleInput>(
          DiagCode::InvalidPath, diag::Span{});
      (void)index;
      return ModuleTree{};
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "stage-dependencies",
                                               "frontend");
      if (!stage_dependencies(dependencies)) {
        return ModuleTree{};
      }
    }
    // A selected standard-library member is a package root: a `use`
    // head names one (`sys::raw::write`), from the user's package and
    // from a member beside it (follow-up). Reachability is
    // not trimmed to a member's `[modules] export` yet, and a member's
    // facade stays the only implicit surface.
    for (const PackagePolicy& policy : package_policies_) {
      u32 member_root = NO_MODULE;
      for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
        if (modules[m]->path == policy.package && parents[m] == NO_MODULE &&
            modules[m]->is_staged) {
          member_root = m;
          break;
        }
      }
      if (member_root == NO_MODULE) {
        continue;
      }
      const u32 member_index = static_cast<u32>(package_roots_.size());
      package_roots_.push_back(PackageRoot{
          policy.package, policy.head, member_root, /*trimmed=*/false, {}});
      module_roots_[member_root] = member_index;
    }
    // Every module now exists and every edge is in place, so the
    // children spans are taken here rather than in build_tree: the
    // prelude and the dependencies stage their modules behind
    // fileless roots the package's own files never name, and the
    // checker walks these spans the way resolution walks the edges.
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "link-children",
                                               "frontend");
      for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
        std::vector<ModuleNode*> children;
        children.reserve(module_children[m].size());
        for (u32 child : module_children[m]) {
          children.push_back(modules[child]);
        }
        modules[m]->children = ast::copy_to_arena(ast.spans, children);
        if (ast.exhausted()) {
          fail_out_of_arena();
          return ModuleTree{};
        }
      }
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "collect-locals",
                                               "frontend");
      collect_locals();
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "inject-prelude",
                                               "frontend");
      inject_prelude();
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "resolve-exports",
                                               "frontend");
      for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
        PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(
            profiler, modules[m]->trace_name(), "frontend");
        resolve_exports(m);
        collect_scoped_uses(m);
      }
    }
    {
      PROFILE_SCOPE_WITH_CATEGORY_AND_PROFILER(profiler, "link-imports",
                                               "frontend");
      for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
        modules[m]->imports = ast::copy_to_arena(ast.spans, module_imports[m]);
        modules[m]->scoped_imports =
            ast::copy_to_arena(ast.spans, module_scoped_imports[m]);
      }
    }
    // Every staged item, sorted so the question "is this item the
    // toolchain's" costs a binary search: a `format` or `println` call asks
    // it once per call site.
    std::vector<std::pair<u32, u32>> staged_items;
    for (u32 m = 0; m < static_cast<u32>(modules.size()); ++m) {
      if (!modules[m]->is_staged) {
        continue;
      }
      for (ast::ItemIdx item : modules[m]->items) {
        staged_items.emplace_back(item.idx, m);
      }
    }
    std::sort(staged_items.begin(), staged_items.end());
    const u32 root_index = package_root_module();
    ModuleTree tree;
    tree.modules = ast::copy_to_arena(
        ast.spans, std::vector<ModuleNode*>(modules.begin(), modules.end()));
    tree.package_roots = ast::copy_to_arena(ast.spans, package_roots_);
    tree.module_roots = ast::copy_to_arena(ast.spans, module_roots_);
    tree.package_policies = ast::copy_to_arena(ast.spans, package_policies_);
    tree.staged_items = ast::copy_to_arena(ast.spans, staged_items);
    tree.package_name = package_name;
    if (ast.exhausted()) {
      fail_out_of_arena();
      return ModuleTree{};
    }
    tree.root = root_index;
    tree.prelude_modules = static_cast<u32>(prelude_modules.size());
    tree.staged_modules = staged_modules;
    return tree;
  }
};

}  // namespace

bool ModuleTree::is_staged_item(std::string_view package,
                                ast::ItemIdx item) const {
  if (!staged_items.empty()) {
    const auto found =
        std::lower_bound(staged_items.begin(), staged_items.end(), item.idx,
                         [](const std::pair<u32, u32>& entry, u32 what) {
                           return entry.first < what;
                         });
    if (found == staged_items.end() || found->first != item.idx) {
      return false;
    }
    const ModuleNode* module = modules[found->second];
    return module->is_staged && is_package_path(module->path, package);
  }
  // A tree built by hand carries no index, and the walk is what answers
  // for it.
  for (const ModuleNode* module : modules) {
    if (!module->is_staged || !is_package_path(module->path, package)) {
      continue;
    }
    for (ast::ItemIdx candidate : module->items) {
      if (candidate == item) {
        return true;
      }
    }
  }
  return false;
}

base::Result<ModuleTree, diag::Reported> resolve_modules(
    source::FileId root,
    std::span<const ParsedModule> modules,
    std::string_view package_name,
    ast::AstArena& ast,
    diag::DiagBag& bag,
    std::span<const ParsedModule> prelude,
    std::span<const StdHint> std_hints,
    std::span<const DependencyPackage> dependencies,
    std::span<const PackagePolicy> package_policies,
    debug::Profiler* profiler,
    ModuleTree* recovered_out) {
  Resolver resolver{ast, bag, profiler};
  ModuleTree tree = resolver.run(root, modules, package_name, prelude,
                                 std_hints, dependencies, package_policies);
  if (bag.has_errors()) {
    if (recovered_out != nullptr) {
      *recovered_out = tree;
    }
    return base::make_err(diag::Reported{});
  }
  return base::make_ok(tree);
}

bool emit_withheld_module(std::span<const PackageRoot> roots,
                          std::span<const u32> module_roots,
                          u32 from_module,
                          u32 root,
                          std::string_view module_path,
                          diag::Span span,
                          diag::DiagBag& bag) {
  const PackageRoot& package = roots[root];
  if (!package.trimmed) {
    return false;
  }
  // A path from inside the package stays inside it, where the
  // package's own modules are all visible.
  if (!module_roots.empty() && module_roots[from_module] == root) {
    return false;
  }
  for (std::string_view exported : package.exports) {
    if (exported == module_path) {
      return false;
    }
  }
  const u32 index = bag.emit<i18n::Key::AnalyzerExportWithheld>(
      DiagCode::ExportWithheld, span, package.identity, module_path);
  (void)index;
  return true;
}

base::Result<void, ModuleTreeError> verify_module_tree(const ModuleTree& tree) {
  PROFILE_SCOPE_WITH_CATEGORY("verify-tree", "frontend");
  if (tree.modules.empty()) {
    return base::make_err(ModuleTreeError::Empty);
  }
  if (tree.root >= tree.modules.size()) {
    return base::make_err(ModuleTreeError::RootOutOfRange);
  }
  for (const ModuleNode* module : tree.modules) {
    if (module == nullptr) {
      return base::make_err(ModuleTreeError::NullModule);
    }
  }
  if (tree.prelude_modules > tree.modules.size()) {
    return base::make_err(ModuleTreeError::BadPreludeCount);
  }
  if (!tree.module_roots.empty() &&
      tree.module_roots.size() != tree.modules.size()) {
    return base::make_err(ModuleTreeError::BadModuleRootCount);
  }
  for (const PackageRoot& package_root : tree.package_roots) {
    if (package_root.module >= tree.modules.size()) {
      return base::make_err(ModuleTreeError::RootOutOfRange);
    }
  }
  return base::make_ok();
}

std::string_view describe_module_tree_error(ModuleTreeError error) {
  switch (error) {
    case ModuleTreeError::Empty: return "module tree has no modules";
    case ModuleTreeError::RootOutOfRange:
      return "module tree root names no module";
    case ModuleTreeError::NullModule: return "module tree holds a null module";
    case ModuleTreeError::BadPreludeCount:
      return "module tree prelude count exceeds the module count";
    case ModuleTreeError::BadModuleRootCount:
      return "module tree module roots do not cover the module count";
  }
  return "invalid module tree";
}

}  // namespace analyzer
