// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "profile/folded.h"

#include <string>
#include <string_view>
#include <utility>

#include "doctest/doctest.h"

namespace profile {

TEST_CASE("perf script frames become root-first folded stacks") {
  constexpr std::string_view script =
      "app 1 [000] 1.0: cycles:\n"
      "        ffffffff81000000 leaf (/tmp/app)\n"
      "        ffffffff81001000 main (/tmp/app)\n"
      "\n"
      "app 1 [000] 1.1: cycles:\n"
      "        ffffffff81000000 leaf (/tmp/app)\n"
      "        ffffffff81001000 main (/tmp/app)\n";
  auto parsed = from_perf_script(script);
  CHECK(parsed.is_ok());
  if (parsed.is_err()) {
    return;
  }
  CHECK(to_text(std::move(parsed).unwrap()) == "main;leaf 2\n");
}

TEST_CASE("a cpuprofile's samples are counted by their leaf stacks") {
  constexpr std::string_view json =
      R"JSON({"nodes":[
        {"id":0,"callFrame":{"functionName":"(root)"},"children":[1]},
        {"id":1,"callFrame":{"functionName":"main"},"children":[2]},
        {"id":2,"callFrame":{"functionName":"work"},"children":[]}
      ],"samples":[1,2,2],"timeDeltas":[1,1,1]})JSON";
  auto parsed = from_cpuprofile(json);
  CHECK(parsed.is_ok());
  if (parsed.is_err()) {
    return;
  }
  CHECK(to_text(std::move(parsed).unwrap()) ==
        "(root);main 1\n(root);main;work 2\n");
}

TEST_CASE("xctrace frames may carry their name as text") {
  constexpr std::string_view xml =
      "<trace><sample><frame>main</frame><frame>work</frame></sample>"
      "</trace>";
  auto parsed = from_xctrace_xml(xml);
  CHECK(parsed.is_ok());
  if (parsed.is_err()) {
    return;
  }
  CHECK(to_text(std::move(parsed).unwrap()) == "main;work 1\n");
}

TEST_CASE("xctrace frames become folded stacks") {
  constexpr std::string_view xml =
      "<trace><stack><frame name=\"main\"/><frame name=\"work\"/>"
      "</stack><stack><frame name=\"main\"/><frame name=\"work\"/>"
      "</stack></trace>";
  auto parsed = from_xctrace_xml(xml);
  CHECK(parsed.is_ok());
  if (parsed.is_err()) {
    return;
  }
  CHECK(to_text(std::move(parsed).unwrap()) == "main;work 2\n");
}

}  // namespace profile
