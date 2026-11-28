// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "profile/report.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "profile/folded.h"

namespace profile {
namespace {

struct Message {
  std::vector<u8> bytes;

  void varint(u64 value) {
    while (value >= 0x80) {
      bytes.push_back(static_cast<u8>((value & 0x7f) | 0x80));
      value >>= 7;
    }
    bytes.push_back(static_cast<u8>(value));
  }

  void field_varint(u32 field, u64 value) {
    varint((static_cast<u64>(field) << 3) | 0);
    varint(value);
  }

  void field_bytes(u32 field, std::string_view value) {
    varint((static_cast<u64>(field) << 3) | 2);
    varint(value.size());
    bytes.insert(bytes.end(), value.begin(), value.end());
  }

  void field_message(u32 field, const std::vector<u8>& value) {
    field_bytes(field,
                std::string_view(reinterpret_cast<const char*>(value.data()),
                                 value.size()));
  }
};

std::vector<std::string_view> split_frames(std::string_view stack) {
  std::vector<std::string_view> frames;
  usize begin = 0;
  while (begin <= stack.size()) {
    const usize end = stack.find(';', begin);
    frames.push_back(
        stack.substr(begin, end == std::string_view::npos ? end : end - begin));
    if (end == std::string_view::npos) {
      break;
    }
    begin = end + 1;
  }
  return frames;
}

std::string xml_escape(std::string_view text) {
  std::string out;
  for (const char ch : text) {
    switch (ch) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      default: out.push_back(ch); break;
    }
  }
  return out;
}

struct FlameNode {
  std::string name;
  u64 count = 0;
  std::map<std::string, std::unique_ptr<FlameNode>, std::less<>> children;
};

struct Rect {
  std::string name;
  u64 count = 0;
  u32 depth = 0;
  f64 left = 0;
  f64 right = 0;
};

void layout(const FlameNode& node,
            u32 depth,
            f64 left,
            f64 right,
            f64 total,
            std::vector<Rect>& rects) {
  if (node.count == 0 || total == 0) {
    return;
  }
  rects.push_back({node.name, node.count, depth, left / total * 1000.0,
                   right / total * 1000.0});
  f64 cursor = left;
  for (const auto& [name, child] : node.children) {
    (void)name;
    const f64 width = static_cast<f64>(child->count);
    layout(*child, depth + 1, cursor, cursor + width, total, rects);
    cursor += width;
  }
}

}  // namespace

namespace {

struct PprofSample {
  std::string_view frames;
  std::vector<u64> values;
};

std::vector<u8> encode_pprof(std::span<const PprofSample> samples,
                             std::string_view first_type,
                             std::string_view first_unit,
                             std::string_view second_type,
                             std::string_view second_unit) {
  std::vector<std::string> strings{""};
  std::map<std::string, u64, std::less<>> string_ids;
  const auto intern = [&](std::string_view text) -> u64 {
    const auto found = string_ids.find(text);
    if (found != string_ids.end()) {
      return found->second;
    }
    const u64 id = strings.size();
    string_ids.emplace(std::string(text), id);
    strings.emplace_back(text);
    return id;
  };
  const auto value_type = [&](std::string_view type, std::string_view unit) {
    Message value;
    value.field_varint(1, intern(type));
    value.field_varint(2, intern(unit));
    return value.bytes;
  };

  std::map<std::string, u64, std::less<>> function_ids;
  std::map<std::string, u64, std::less<>> location_ids;
  std::vector<std::pair<std::string, u64>> functions;
  std::vector<std::pair<std::string, u64>> locations;
  const auto intern_frame = [&](std::string_view frame) -> u64 {
    const auto found = location_ids.find(frame);
    if (found != location_ids.end()) {
      return found->second;
    }
    const u64 function_id = function_ids.size() + 1;
    const u64 location_id = location_ids.size() + 1;
    function_ids.emplace(std::string(frame), function_id);
    location_ids.emplace(std::string(frame), location_id);
    functions.emplace_back(std::string(frame), function_id);
    locations.emplace_back(std::string(frame), location_id);
    return location_id;
  };

  Message root;
  root.field_message(1, value_type(first_type, first_unit));
  if (!second_type.empty()) {
    root.field_message(1, value_type(second_type, second_unit));
    // pprof's default view of an allocation profile is the byte total.
    root.field_varint(14, 1);
  }
  for (const PprofSample& sample : samples) {
    Message encoded;
    const std::vector<std::string_view> frames = split_frames(sample.frames);
    // pprof lists sample locations from the leaf back to the root.
    const std::vector<std::string_view> reversed(frames.rbegin(),
                                                 frames.rend());
    for (const std::string_view frame : reversed) {
      encoded.field_varint(1, intern_frame(frame));
    }
    for (const u64 value : sample.values) {
      encoded.field_varint(2, value);
    }
    root.field_message(2, encoded.bytes);
  }
  Message mapping;
  mapping.field_varint(1, 1);
  mapping.field_varint(2, 0);
  mapping.field_varint(3, 0);
  mapping.field_varint(5, intern("alcy"));
  root.field_message(3, mapping.bytes);
  for (const auto& [frame, id] : locations) {
    Message location;
    location.field_varint(1, id);
    location.field_varint(2, 1);
    location.field_varint(3, 0);
    Message line;
    line.field_varint(1, function_ids[frame]);
    location.field_message(4, line.bytes);
    root.field_message(4, location.bytes);
  }
  for (const auto& [frame, id] : functions) {
    Message function;
    function.field_varint(1, id);
    function.field_varint(2, intern(frame));
    function.field_varint(3, intern(frame));
    function.field_varint(4, 0);
    root.field_message(5, function.bytes);
  }
  for (const std::string& text : strings) {
    root.field_bytes(6, text);
  }
  return root.bytes;
}

}  // namespace

std::vector<u8> write_pprof(const FoldedStacks& stacks) {
  std::vector<PprofSample> samples;
  samples.reserve(stacks.size());
  for (const FoldedStack& stack : stacks) {
    samples.push_back({stack.frames, {stack.count}});
  }
  return encode_pprof(samples, "samples", "count", {}, {});
}

FoldedStacks to_folded(const AllocationProfile& profile) {
  FoldedStacks folded;
  folded.reserve(profile.size());
  for (const AllocationSite& site : profile) {
    folded.push_back({site.frames, site.bytes});
  }
  return folded;
}

std::vector<u8> write_pprof(const AllocationProfile& profile) {
  std::vector<PprofSample> samples;
  samples.reserve(profile.size());
  for (const AllocationSite& site : profile) {
    samples.push_back({site.frames, {site.objects, site.bytes}});
  }
  return encode_pprof(samples, "alloc_objects", "count", "alloc_space",
                      "bytes");
}

std::string to_text(const AllocationProfile& profile) {
  return to_text(to_folded(profile));
}

std::string write_flamegraph(const AllocationProfile& profile,
                             std::string_view title) {
  return write_flamegraph(to_folded(profile), title);
}

std::string write_flamegraph(const FoldedStacks& stacks,
                             std::string_view title) {
  FlameNode root{"root", 0, {}};
  for (const FoldedStack& stack : stacks) {
    FlameNode* node = &root;
    node->count += stack.count;
    for (const std::string_view frame : split_frames(stack.frames)) {
      auto found = node->children.find(frame);
      if (found == node->children.end()) {
        auto made = std::make_unique<FlameNode>();
        made->name = std::string(frame);
        found =
            node->children.emplace(std::string(frame), std::move(made)).first;
      }
      node = found->second.get();
      node->count += stack.count;
    }
  }
  std::vector<Rect> rects;
  layout(root, 0, 0, static_cast<f64>(root.count), static_cast<f64>(root.count),
         rects);
  const u32 height = 40 + static_cast<u32>(rects.size() / 32 + 1) * 18;
  std::string svg;
  svg += "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1040\" height=\"";
  svg += std::to_string(height) + "\">\n";
  svg += "<title>" + xml_escape(title) + "</title>\n";
  for (const Rect& rect : rects) {
    const f64 y = 30.0 + static_cast<f64>(rect.depth) * 18.0;
    svg += "<rect x=\"" + std::to_string(static_cast<i32>(rect.left + 20)) +
           "\" y=\"" + std::to_string(static_cast<i32>(y)) + "\" width=\"" +
           std::to_string(static_cast<i32>(rect.right - rect.left)) +
           "\" height=\"16\"><title>" + xml_escape(rect.name) + " (" +
           std::to_string(rect.count) + ")</title></rect>\n";
    svg += "<text x=\"" + std::to_string(static_cast<i32>(rect.left + 22)) +
           "\" y=\"" + std::to_string(static_cast<i32>(y + 12)) + "\">" +
           xml_escape(rect.name) + "</text>\n";
  }
  svg += "</svg>\n";
  return svg;
}

}  // namespace profile
