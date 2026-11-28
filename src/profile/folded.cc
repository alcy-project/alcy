// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "profile/folded.h"

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "text/json.h"

namespace profile {
namespace {

std::string_view trim(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                            value.back() == '\r')) {
    value.remove_suffix(1);
  }
  return value;
}

std::string_view frame_name(std::string_view line) {
  const std::string_view text = trim(line);
  const usize paren = text.find('(');
  std::string_view name =
      trim(paren == std::string_view::npos ? text : text.substr(0, paren));
  // perf prints an address before the symbol: "ffffffff81000000 leaf".
  const usize space = name.find_last_of(" \t");
  if (space != std::string_view::npos) {
    name = name.substr(space + 1);
  }
  return name.empty() ? std::string_view("[unknown]") : name;
}

FoldedStacks merged(const FoldedStacks& stacks) {
  std::map<std::string, u64, std::less<>> counts;
  for (const FoldedStack& stack : stacks) {
    counts[stack.frames] += stack.count;
  }
  FoldedStacks out;
  out.reserve(counts.size());
  for (auto& [frames, count] : counts) {
    out.push_back({frames, count});
  }
  return out;
}

std::string join_root_first(std::vector<std::string> frames) {
  std::reverse(frames.begin(), frames.end());
  std::string joined;
  for (const std::string& frame : frames) {
    if (!joined.empty()) {
      joined.push_back(';');
    }
    joined.append(frame);
  }
  return joined;
}

void push_sample(FoldedStacks& out, std::vector<std::string>& frames) {
  if (frames.empty()) {
    return;
  }
  out.push_back({join_root_first(frames), 1});
  frames.clear();
}

}  // namespace

FoldedResult from_perf_script(std::string_view text) {
  FoldedStacks out;
  std::vector<std::string> frames;
  usize begin = 0;
  while (begin <= text.size()) {
    const usize end = text.find('\n', begin);
    const std::string_view line =
        text.substr(begin, end == std::string_view::npos ? end : end - begin);
    if (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
      frames.emplace_back(frame_name(line));
    } else {
      push_sample(out, frames);
    }
    if (end == std::string_view::npos) {
      break;
    }
    begin = end + 1;
  }
  push_sample(out, frames);
  return base::make_ok(merged(out));
}

FoldedResult from_cpuprofile(std::string_view json) {
  auto parsed = text::parse_json(json);
  if (parsed.is_err()) {
    return base::make_err(FoldedError{"invalid cpuprofile JSON"});
  }
  const text::JsonValue root = std::move(parsed).unwrap();
  const text::JsonValue* nodes = root.find("nodes");
  const text::JsonValue* samples = root.find("samples");
  if (nodes == nullptr || samples == nullptr) {
    return base::make_err(FoldedError{"cpuprofile has no nodes or samples"});
  }
  std::map<usize, usize> parent;
  std::map<usize, std::string> names;
  for (const text::JsonValue& node : nodes->as_array()) {
    const text::JsonValue* id_value = node.find("id");
    if (id_value == nullptr) {
      continue;
    }
    const usize id = static_cast<usize>(id_value->number_or(-1));
    const text::JsonValue* frame = node.find("callFrame");
    const text::JsonValue* function =
        frame == nullptr ? nullptr : frame->find("functionName");
    const text::JsonValue* url =
        frame == nullptr ? nullptr : frame->find("url");
    std::string name = function != nullptr && !function->string_or("").empty()
                           ? std::string(function->string_or(""))
                       : url != nullptr && !url->string_or("").empty()
                           ? std::string(url->string_or(""))
                           : std::string("[unknown]");
    if (name.empty()) {
      name = "[unknown]";
    }
    names[id] = std::move(name);
    const text::JsonValue* children = node.find("children");
    if (children == nullptr) {
      continue;
    }
    for (const text::JsonValue& child : children->as_array()) {
      parent[static_cast<usize>(child.number_or(-1))] = id;
    }
  }
  std::map<std::string, u64, std::less<>> counts;
  for (const text::JsonValue& sample : samples->as_array()) {
    usize id = static_cast<usize>(sample.number_or(-1));
    std::vector<std::string> frames;
    while (names.contains(id)) {
      frames.push_back(names[id]);
      const auto found = parent.find(id);
      if (found == parent.end()) {
        break;
      }
      id = found->second;
    }
    std::string joined = join_root_first(frames);
    if (!joined.empty()) {
      counts[std::move(joined)] += 1;
    }
  }
  FoldedStacks out;
  out.reserve(counts.size());
  for (auto& [frames, count] : counts) {
    out.push_back({frames, count});
  }
  return base::make_ok(std::move(out));
}

FoldedResult from_xctrace_xml(std::string_view xml) {
  FoldedStacks out;
  std::vector<std::string> frames;
  bool in_frame = false;
  std::string frame_text;
  usize cursor = 0;
  while (cursor < xml.size()) {
    const usize tag = xml.find('<', cursor);
    if (tag == std::string_view::npos) {
      break;
    }
    if (in_frame) {
      const std::string_view text = trim(xml.substr(cursor, tag - cursor));
      if (!text.empty()) {
        frame_text.append(text);
      }
    }
    const usize close = xml.find('>', tag);
    if (close == std::string_view::npos) {
      break;
    }
    const std::string_view element = xml.substr(tag, close - tag + 1);
    if (element.starts_with("<frame")) {
      const usize quote = element.find("name=\"");
      if (quote != std::string_view::npos) {
        const usize start = quote + 6;
        const usize end = element.find('"', start);
        if (end != std::string_view::npos) {
          frames.emplace_back(element.substr(start, end - start));
          in_frame = false;
          frame_text.clear();
        }
      } else if (element.find("/>") == std::string_view::npos) {
        in_frame = true;
        frame_text.clear();
      }
    } else if (element.starts_with("</frame")) {
      if (in_frame && !trim(frame_text).empty()) {
        frames.emplace_back(trim(frame_text));
      }
      in_frame = false;
      frame_text.clear();
    } else if (element.starts_with("</stack") ||
               element.starts_with("</sample") ||
               element.starts_with("</trace")) {
      std::reverse(frames.begin(), frames.end());
      push_sample(out, frames);
    }
    cursor = close + 1;
  }
  std::reverse(frames.begin(), frames.end());
  push_sample(out, frames);
  return base::make_ok(merged(out));
}

std::string to_text(const FoldedStacks& stacks) {
  FoldedStacks sorted = stacks;
  std::sort(sorted.begin(), sorted.end(),
            [](const FoldedStack& a, const FoldedStack& b) {
              return a.frames < b.frames;
            });
  std::string out;
  for (const FoldedStack& stack : sorted) {
    out.append(stack.frames);
    out.push_back(' ');
    out.append(std::to_string(stack.count));
    out.push_back('\n');
  }
  return out;
}

}  // namespace profile
