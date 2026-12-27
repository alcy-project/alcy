// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "ssg/discover.h"

#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "fpag/io/io_util.h"
#include "ssg/catalog.h"
#include "ssg/documents.h"
#include "ssg/markdown.h"
#include "ssg/paths.h"

namespace ssg {
namespace {

base::Result<Blocks, std::string> parse_source(std::string_view path,
                                               std::string_view source_rel) {
  std::string source;
  if (!io::try_read_file(std::string(path), source)) {
    return base::make_err(std::string(source_rel) + ": cannot read " +
                          std::string(path));
  }
  base::Result<Blocks, std::string> blocks = parse_markdown(std::move(source));
  if (blocks.is_err()) {
    return base::make_err(std::string(source_rel) + ": " +
                          std::move(blocks).unwrap_err());
  }
  return base::make_ok(std::move(blocks).unwrap());
}

std::string strip_md(std::string_view name) {
  return std::string(
      name.substr(0, name.size() - std::string_view(".md").size()));
}

base::Result<DocSource, std::string> make_doc_source(
    std::string_view dir,
    std::string_view route_prefix,
    std::string_view segment,
    std::string_view language,
    std::string_view name,
    usize order) {
  base::Result<Blocks, std::string> parsed =
      parse_source(join_posix({dir, name}),
                   std::string(route_prefix) + "/" + std::string(name));
  if (parsed.is_err()) {
    return base::make_err(std::move(parsed).unwrap_err());
  }
  Blocks blocks = std::move(parsed).unwrap();
  base::Result<std::string, std::string> title =
      title_of(blocks, std::string(route_prefix) + std::string(name));
  if (title.is_err()) {
    return base::make_err(std::move(title).unwrap_err());
  }
  DocSource source;
  source.source_rel = std::string(name);
  source.language = std::string(language);
  source.path = join_posix({segment, strip_md(name) + ".html"});
  source.order = order;
  source.title = std::move(title).unwrap();
  source.blocks = std::move(blocks);
  return base::make_ok(std::move(source));
}

// The guide's tree is walked in name order, so the discovery is
// deterministic regardless of the OS's directory order: every file
// becomes a relative path under `dir`, and each level's names are
// sorted before the walk descends.
base::Result<void, std::string> walk_markdown_files(
    std::string_view dir,
    std::string_view prefix,
    std::vector<std::string>* files) {
  std::vector<std::string> subdirs;
  auto listed = list_directory(dir, &subdirs);
  if (listed.is_err()) {
    return base::make_err(std::move(listed).unwrap_err());
  }
  for (std::string& name : std::move(listed).unwrap()) {
    if (name.ends_with(".md")) {
      files->push_back(prefix.empty() ? std::move(name)
                                      : join_posix({prefix, name}));
    }
  }
  for (std::string& subdir : subdirs) {
    const std::string next =
        prefix.empty() ? subdir : join_posix({prefix, subdir});
    base::Result<void, std::string> walked =
        walk_markdown_files(join_posix({dir, subdir}), next, files);
    if (walked.is_err()) {
      return walked;
    }
  }
  return base::make_ok();
}

}  // namespace

// The prose of the reference and the tools tree names sibling pages as
// backticked file.md; the ones with a page become links, the rest stay
// text. A page that is not published is mentioned without a link.
Blocks link_sibling_references(Blocks blocks,
                               const std::set<std::string>& published) {
  const auto rewrite = [&published](std::string& text) {
    std::string out;
    out.reserve(text.size());
    usize index = 0;
    while (index < text.size()) {
      if (text[index] != '`') {
        out += text[index];
        index++;
        continue;
      }
      const usize close = text.find('`', index + 1);
      if (close == std::string::npos) {
        out += text[index];
        index++;
        continue;
      }
      const std::string name(text.substr(index + 1, close - index - 1));
      const bool is_file = name.ends_with(".md");
      const bool is_published =
          is_file && published.find(name) != published.end();
      if (is_published) {
        out += "[`" + name + "`](" + strip_md(name) + ".html)";
      } else {
        out += '`' + name + '`';
      }
      index = close + 1;
    }
    text = std::move(out);
  };
  for (Block& block : blocks) {
    if (block.type == BlockType::Code) {
      continue;
    }
    if (block.type == BlockType::List) {
      for (std::string& item : block.items) {
        rewrite(item);
      }
      continue;
    }
    if (block.type == BlockType::Table) {
      for (std::vector<std::string>& row : block.rows) {
        for (std::string& cell : row) {
          rewrite(cell);
        }
      }
      continue;
    }
    rewrite(block.text);
  }
  return blocks;
}

base::Result<std::vector<DocSource>, std::string> discover_guide(
    std::string_view docs_dir,
    const Catalog& catalog) {
  std::vector<DocSource> pages;
  // Every language has its own directory. The default language is
  // special only in that a page missing from another tree falls back
  // to it; the layout and the route of every source are the same.
  for (const std::string& language : catalog.languages) {
    const std::string tree_dir = join_posix({docs_dir, language});
    // A language nobody has written yet has no directory in git; its
    // pages fall back to the default language instead of failing the build.
    if (!io::is_dir(tree_dir)) {
      continue;
    }
    std::vector<std::string> files;
    base::Result<void, std::string> walked =
        walk_markdown_files(tree_dir, "", &files);
    if (walked.is_err()) {
      return base::make_err(std::move(walked).unwrap_err());
    }
    for (std::string& file : files) {
      file = join_posix({language, file});
    }
    std::sort(files.begin(), files.end());
    std::unordered_map<usize, std::string> orders;
    for (const std::string& source_rel : files) {
      const std::string file_name = basename_posix(source_rel);
      const std::string stem = file_name.substr(
          0, file_name.size() - std::string_view(".md").size());
      const usize dash = stem.find('-');
      usize number_len = dash == std::string::npos ? stem.size() : dash;
      for (usize i = 0; i < number_len; i++) {
        const char c = stem[i];
        if (c < '0' || c > '9') {
          number_len = 0;
          break;
        }
      }
      if (number_len == 0) {
        return base::make_err(source_rel +
                              ": guide files are named NN-slug.md");
      }
      // The digits are verified above, so the value is read by hand:
      // stoul would throw, and the build runs with -fno-exceptions.
      usize order = 0;
      for (usize i = 0; i < number_len; i++) {
        order = order * 10 + static_cast<usize>(stem[i] - '0');
      }
      const auto previous = orders.find(order);
      if (previous != orders.end()) {
        return base::make_err(source_rel + ": the number " +
                              std::to_string(order) + " is already used by " +
                              previous->second);
      }
      orders[order] = source_rel;
      base::Result<Blocks, std::string> parsed =
          parse_source(join_posix({docs_dir, source_rel}), source_rel);
      if (parsed.is_err()) {
        return base::make_err(std::move(parsed).unwrap_err());
      }
      Blocks blocks = std::move(parsed).unwrap();
      base::Result<std::string, std::string> title =
          title_of(blocks, source_rel);
      if (title.is_err()) {
        return base::make_err(std::move(title).unwrap_err());
      }
      const std::string dir = dirname_posix(source_rel);
      const std::string file_name_html =
          std::string(stem.substr(dash + 1)) + ".html";
      DocSource page;
      page.source_rel = source_rel;
      page.language = language;
      // The language directory is a source location, not part of the
      // route: every tree publishes guide/NN-slug.html.
      const std::string subdir =
          dir == language ? "." : dir.substr(language.size() + 1);
      page.path = subdir == "." ? join_posix({"guide", file_name_html})
                                : join_posix({"guide", subdir, file_name_html});
      page.order = order;
      page.title = std::move(title).unwrap();
      page.blocks = std::move(blocks);
      pages.push_back(std::move(page));
    }
  }
  bool has_default = false;
  for (const DocSource& page : pages) {
    if (page.language == catalog.default_language) {
      has_default = true;
      break;
    }
  }
  if (!has_default) {
    return base::make_err(
        join_posix({docs_dir, catalog.default_language}) +
        " has no guide pages; the default language defines the page set");
  }
  // A translation replaces the default source at the same path. One
  // whose slug or directory differs would never be published, so name
  // the mistake instead of dropping the page silently.
  std::unordered_set<std::string> default_paths;
  for (const DocSource& page : pages) {
    if (page.language == catalog.default_language) {
      default_paths.insert(page.path);
    }
  }
  for (const DocSource& page : pages) {
    if (page.language != catalog.default_language &&
        !default_paths.contains(page.path)) {
      return base::make_err(page.source_rel + ": no " +
                            catalog.default_language + " page at " + page.path);
    }
  }
  std::sort(pages.begin(), pages.end(),
            [](const DocSource& a, const DocSource& b) {
              return a.order < b.order ||
                     (a.order == b.order &&
                      (a.path < b.path ||
                       (a.path == b.path && a.language < b.language)));
            });
  return base::make_ok(std::move(pages));
}

namespace {

base::Result<std::vector<DocSource>, std::string> discover_ordered(
    std::string_view dir,
    const std::vector<std::string>& order,
    std::string_view segment,
    std::string_view route_prefix) {
  base::Result<std::vector<std::string>, std::string> names =
      markdown_files(dir);
  if (names.is_err()) {
    return base::make_err(std::move(names).unwrap_err());
  }
  const std::vector<std::string> names_list = std::move(names).unwrap();
  const std::set<std::string> published(names_list.begin(), names_list.end());
  std::vector<DocSource> pages;
  pages.reserve(published.size());
  for (const std::string& name : published) {
    const std::string full_name = std::string(route_prefix) + "/" + name;
    base::Result<DocSource, std::string> source = make_doc_source(
        dir, route_prefix, segment, "", name,
        static_cast<usize>(
            std::find(order.begin(), order.end(), name) == order.end()
                ? order.size()
                : static_cast<usize>(
                      std::find(order.begin(), order.end(), name) -
                      order.begin())));
    if (source.is_err()) {
      return base::make_err(std::move(source).unwrap_err());
    }
    DocSource page = std::move(source).unwrap();
    page.blocks = link_sibling_references(std::move(page.blocks), published);
    pages.push_back(std::move(page));
  }
  std::sort(
      pages.begin(), pages.end(), [](const DocSource& a, const DocSource& b) {
        return a.order < b.order || (a.order == b.order && a.path < b.path);
      });
  return base::make_ok(std::move(pages));
}

}  // namespace

base::Result<std::vector<DocSource>, std::string> discover_spec(
    std::string_view spec_dir) {
  static const std::vector<std::string> spec_order = {
      "overview.md",  "keywords.md",  "values.md",   "types.md",
      "grammar.md",   "items.md",     "modules.md",  "control.md",
      "ownership.md", "summaries.md", "ffi.md",      "fmt.md",
      "comp.md",      "errors.md",    "deferred.md",
  };
  return discover_ordered(spec_dir, spec_order, "reference", "spec");
}

base::Result<std::vector<SpecAsset>, std::string> discover_spec_assets(
    std::string_view spec_dir) {
  std::vector<SpecAsset> assets;
  auto listed = list_directory(spec_dir, nullptr);
  if (listed.is_err()) {
    return base::make_err(std::move(listed).unwrap_err());
  }
  for (const std::string& name : std::move(listed).unwrap()) {
    const usize dot = name.rfind('.');
    const std::string extension =
        dot == std::string::npos ? std::string() : name.substr(dot + 1);
    if (extension != "ebnf" && extension != "txt") {
      continue;
    }
    assets.push_back(
        {.source_rel = name, .path = join_posix({"reference", name})});
  }
  std::sort(
      assets.begin(), assets.end(),
      [](const SpecAsset& a, const SpecAsset& b) { return a.path < b.path; });
  return base::make_ok(std::move(assets));
}

base::Result<std::vector<DocSource>, std::string> discover_roadmap(
    std::string_view path) {
  const std::string dirname = dirname_posix(path);
  const std::string name = basename_posix(path);
  if (name.empty() || name == "." || dirname.empty()) {
    return base::make_err(std::string(path) +
                          " is not a readable markdown file");
  }
  base::Result<DocSource, std::string> source =
      make_doc_source(dirname, "roadmap", /*segment=*/"", /*language=*/"", name,
                      /*order=*/0);
  if (source.is_err()) {
    return base::make_err(std::move(source).unwrap_err());
  }
  std::vector<DocSource> pages;
  pages.push_back(std::move(source).unwrap());
  return base::make_ok(std::move(pages));
}

base::Result<std::vector<DocSource>, std::string> discover_std(
    std::string_view std_dir) {
  // The overview first, then the packages in name order: a README per
  // package that carries one, each published at `std/<package>.html`.
  std::vector<DocSource> pages;
  base::Result<DocSource, std::string> overview =
      make_doc_source(std_dir, "std", "std", "", "README.md", 0);
  if (overview.is_err()) {
    return base::make_err(std::move(overview).unwrap_err());
  }
  DocSource index_page = std::move(overview).unwrap();
  index_page.source_rel = "overview.md";
  index_page.path = join_posix({"std", "overview.html"});
  pages.push_back(std::move(index_page));

  std::vector<std::string> package_dirs;
  base::Result<std::vector<std::string>, std::string> listed =
      list_directory(std_dir, &package_dirs);
  if (listed.is_err()) {
    return base::make_err(std::move(listed).unwrap_err());
  }
  std::set<std::string> published;
  published.insert("overview.md");
  struct Package {
    std::string name;
    std::string readme;
  };
  std::vector<Package> packages;
  for (const std::string& name : package_dirs) {
    const std::string readme = join_posix({std_dir, name, "README.md"});
    base::Result<Blocks, std::string> parsed =
        parse_source(readme, std::string("std/") + name + ".md");
    if (parsed.is_err()) {
      continue;
    }
    packages.push_back({name, readme});
    published.insert(name + ".md");
  }
  for (const Package& package : packages) {
    base::Result<Blocks, std::string> parsed =
        parse_source(package.readme, "std/" + package.name + ".md");
    if (parsed.is_err()) {
      return base::make_err(std::move(parsed).unwrap_err());
    }
    Blocks blocks = std::move(parsed).unwrap();
    blocks = link_sibling_references(std::move(blocks), published);
    base::Result<std::string, std::string> title =
        title_of(blocks, "std/" + package.name);
    if (title.is_err()) {
      return base::make_err(std::move(title).unwrap_err());
    }
    DocSource page;
    page.source_rel = package.name + ".md";
    page.language = "";
    page.path = join_posix({"std", package.name + ".html"});
    page.order = 1;
    page.title = std::move(title).unwrap();
    page.blocks = std::move(blocks);
    pages.push_back(std::move(page));
  }
  return base::make_ok(std::move(pages));
}

base::Result<std::vector<DocSource>, std::string> discover_tools(
    std::string_view tools_dir) {
  static const std::vector<std::string> tools_order = {
      "index.md", "build.md", "compile.md", "check.md", "test.md", "run.md",
      "fmt.md",   "lint.md",  "lsp.md",     "new.md",   "init.md",
  };
  return discover_ordered(tools_dir, tools_order, "tools", "tools");
}
}  // namespace ssg
