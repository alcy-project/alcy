// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "pipeline/test.h"

#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"
#include "testgen/tests.h"

namespace pipeline {

namespace {

testgen::TestCase test_in(std::string_view module, std::string_view name) {
  testgen::TestCase test;
  test.module = module;
  test.name = name;
  test.label = std::string(module) + "::" + std::string(name);
  return test;
}

}  // namespace

TEST_CASE("The test filter narrows by name and by module") {
  std::vector<testgen::TestCase> tests;
  tests.push_back(test_in("main", "fast"));
  tests.push_back(test_in("text", "encode"));
  tests.push_back(test_in("text/nested", "decode"));

  const std::vector<std::string> none;
  CHECK(filtered_tests(tests, "", none).size() == 3);
  CHECK(filtered_tests(tests, "encode", none).size() == 1);
  // A module scope keeps the named module's tests and a nested module
  // whose path the name opens.
  const std::vector<std::string> text{std::string("text")};
  CHECK(filtered_tests(tests, "", text).size() == 2);
  const std::vector<std::string> nested{std::string("text/nested")};
  CHECK(filtered_tests(tests, "", nested).size() == 1);
  // The scope and the name filter compose.
  CHECK(filtered_tests(tests, "encode", text).size() == 1);
  CHECK(filtered_tests(tests, "fast", text).empty());
}

}  // namespace pipeline
