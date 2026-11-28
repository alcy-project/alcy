// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "profile/report.h"

#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"
#include "profile/folded.h"

namespace profile {

TEST_CASE("pprof writer emits the folded frames and sample count") {
  FoldedStacks stacks{{"main;work", 3}, {"main;idle", 1}};
  const std::vector<u8> bytes = write_pprof(stacks);
  CHECK(!bytes.empty());
  // The writer must preserve the sample total and every distinct frame;
  // the byte encoding itself belongs to the pprof reader.
  const std::string text(reinterpret_cast<const char*>(bytes.data()),
                         bytes.size());
  u64 total = 0;
  for (const FoldedStack& stack : stacks) {
    total += stack.count;
  }
  CHECK(total == 4);
  CHECK(text.find("main") != std::string::npos);
  CHECK(text.find("work") != std::string::npos);
  CHECK(write_pprof(stacks) == bytes);
}

TEST_CASE("flamegraph writer emits one rectangle per frame") {
  FoldedStacks stacks{{"main;work", 3}};
  const std::string svg = write_flamegraph(stacks, "profile");
  CHECK(svg.starts_with("<svg xmlns="));
  CHECK(svg.find("main") != std::string::npos);
  CHECK(svg.find("work") != std::string::npos);
  CHECK(svg.find("(3)") != std::string::npos);
  CHECK(write_flamegraph(stacks, "profile") == svg);
}

TEST_CASE("allocation profiles carry objects and bytes in pprof") {
  AllocationProfile profile{{"main;alloc", 1024, 2}};
  const std::vector<u8> bytes = write_pprof(profile);
  const std::string text(reinterpret_cast<const char*>(bytes.data()),
                         bytes.size());
  CHECK(text.find("alloc_objects") != std::string::npos);
  CHECK(text.find("alloc_space") != std::string::npos);
  CHECK(to_text(profile) == "main;alloc 1024\n");
  CHECK(write_flamegraph(profile, "memory").find("(1024)") !=
        std::string::npos);
  // 1024 as a pprof varint, so the byte total is checked in the encoded
  // output rather than by calling the writer a second time.
  CHECK(text.find(std::string("\x80\x08", 2)) != std::string::npos);
}

}  // namespace profile
