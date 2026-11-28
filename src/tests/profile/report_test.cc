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
  const std::string text(reinterpret_cast<const char*>(bytes.data()),
                         bytes.size());
  CHECK(text.find("samples") != std::string::npos);
  CHECK(text.find("count") != std::string::npos);
  CHECK(text.find("main") != std::string::npos);
  CHECK(text.find("work") != std::string::npos);
}

TEST_CASE("flamegraph writer emits one rectangle per frame") {
  FoldedStacks stacks{{"main;work", 3}};
  const std::string svg = write_flamegraph(stacks, "profile");
  CHECK(svg.starts_with("<svg xmlns="));
  CHECK(svg.find("main") != std::string::npos);
  CHECK(svg.find("work") != std::string::npos);
  CHECK(svg.find("(3)") != std::string::npos);
}

}  // namespace profile
