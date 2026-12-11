// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "text/json.h"

#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "doctest/doctest.h"
#include "fpag/base/result.h"

namespace text {

namespace {

JsonValue parse_ok(std::string_view input) {
  base::Result<JsonValue, JsonError> result = parse_json(input);
  CHECK(result.is_ok());
  if (result.is_err()) {
    return JsonValue{};
  }
  return std::move(result).unwrap();
}

}  // namespace

TEST_CASE("A JSON object reads its members by key") {
  const JsonValue value = parse_ok(R"({"name":"alcy","count":3,"ok":true})");
  CHECK(value.is_object());
  const JsonValue* name = value.find("name");
  CHECK(name != nullptr);
  if (name != nullptr) {
    CHECK(name->as_string() == "alcy");
  }
  const JsonValue* count = value.find("count");
  CHECK(count != nullptr);
  if (count != nullptr) {
    CHECK(count->as_number() == 3.0);
  }
  const JsonValue* ok = value.find("ok");
  CHECK(ok != nullptr);
  if (ok != nullptr) {
    CHECK(ok->as_bool());
  }
  CHECK(value.find("missing") == nullptr);
}

TEST_CASE("A JSON value round-trips through the writer") {
  const JsonValue value =
      parse_ok(R"({"a":1,"b":[true,null,"x"],"c":{"d":-2.5}})");
  CHECK(to_json(value) == R"({"a":1,"b":[true,null,"x"],"c":{"d":-2.5}})");
}

TEST_CASE("A JSON string decodes its escapes") {
  const JsonValue value = parse_ok(R"("a\nb\t\"c\"\\d")");
  CHECK(value.as_string() == "a\nb\t\"c\"\\d");
}

TEST_CASE("A JSON unicode escape becomes UTF-8") {
  CHECK(parse_ok(R"("\u0041")").as_string() == "A");
  // A surrogate pair is one code point, not two replacement characters.
  CHECK(parse_ok(R"("\uD83D\uDE00")").as_string() ==
        std::string("\xF0\x9F\x98\x80"));
}

TEST_CASE("A lone surrogate escape becomes the replacement character") {
  CHECK(parse_ok(R"("\uD800")").as_string() == std::string("\xEF\xBF\xBD"));
}

TEST_CASE("A JSON number keeps its integer form") {
  const JsonValue value = parse_ok("[0,-17,1e3,2.5]");
  CHECK(value.is_array());
  if (!value.is_array()) {
    return;
  }
  CHECK(value.as_array()[0].as_number() == 0.0);
  CHECK(value.as_array()[1].as_number() == -17.0);
  CHECK(value.as_array()[2].as_number() == 1000.0);
  CHECK(value.as_array()[3].as_number() == 2.5);
}

TEST_CASE("A JSON parse reports where it stopped") {
  base::Result<JsonValue, JsonError> trailing = parse_json("1 2");
  CHECK(trailing.is_err());
  if (trailing.is_err()) {
    const JsonError error = std::move(trailing).unwrap_err();
    CHECK(error.offset == 2);
    CHECK(error.message == "unexpected content after the JSON value");
  }

  base::Result<JsonValue, JsonError> unterminated = parse_json(R"("abc)");
  CHECK(unterminated.is_err());
  if (unterminated.is_err()) {
    const JsonError error = std::move(unterminated).unwrap_err();
    CHECK(error.offset == 4);
    CHECK(error.message == "unterminated string");
  }

  CHECK(parse_json("{").is_err());
  CHECK(parse_json("[1,]").is_err());
  CHECK(parse_json(R"("\q")").is_err());
}

TEST_CASE("Nesting deeper than the shared budget is rejected, not recursed") {
  std::string deep;
  for (u32 i = 0; i < 300; ++i) {
    deep.push_back('[');
  }
  deep.push_back('1');
  for (u32 i = 0; i < 300; ++i) {
    deep.push_back(']');
  }
  CHECK(parse_json(deep).is_err());
}

TEST_CASE("every simple escape decodes") {
  const JsonValue value = parse_ok(R"("a\bb\fc\rd\/e")");
  CHECK(value.as_string() == "a\bb\fc\rd/e");
}

TEST_CASE("unicode escapes encode at every width") {
  // Two bytes for U+00E9, three for U+20AC; hex letters may be either case.
  CHECK(parse_ok(R"("\u00E9")").as_string() == std::string("\xC3\xA9"));
  CHECK(parse_ok(R"("\u00e9")").as_string() == std::string("\xC3\xA9"));
  CHECK(parse_ok(R"("\u20AC")").as_string() == std::string("\xE2\x82\xAC"));
  CHECK(parse_ok(R"("A")").as_string() == "A");
}

TEST_CASE("a surrogate that completes no pair becomes the replacement") {
  const std::string replacement("\xEF\xBF\xBD");
  // A lone low surrogate.
  CHECK(parse_ok(R"("\uDC00")").as_string() == replacement);
  // A high surrogate followed by a non-surrogate escape: the pair is
  // unwound, so both code points survive.
  CHECK(parse_ok(R"("\uD800\u0041")").as_string() == replacement + "A");
  // A high surrogate whose following escape is not even hex is an
  // error rather than a replacement.
  CHECK(parse_json(R"("\uD800\uZZZZ")").is_err());
}

TEST_CASE("a short or non-hex unicode escape is rejected") {
  CHECK(parse_json(R"("\u041")").is_err());
  CHECK(parse_json(R"("\u00G1")").is_err());
  CHECK(parse_json(R"("\u")").is_err());
}

TEST_CASE("a control byte inside a string is rejected") {
  std::string input = "\"a";
  input.push_back(static_cast<char>(1));
  input += "b\"";
  auto result = parse_json(input);
  CHECK(result.is_err());
  if (result.is_err()) {
    CHECK(std::move(result).unwrap_err().message ==
          "a control byte is not allowed in a string");
  }
}

TEST_CASE("an escape at the end of input is unterminated") {
  auto result = parse_json(R"("abc\)");
  CHECK(result.is_err());
  if (result.is_err()) {
    CHECK(std::move(result).unwrap_err().message == "unterminated escape");
  }
}

TEST_CASE("literals must be spelled whole") {
  CHECK(parse_ok("true").as_bool());
  CHECK(!parse_ok("false").as_bool());
  CHECK(parse_ok("null").is_null());
  CHECK(parse_json("tru").is_err());
  CHECK(parse_json("nulL").is_err());
  CHECK(parse_json("fals").is_err());
}

TEST_CASE("a number is rejected where its digits are missing") {
  CHECK(parse_json("-").is_err());
  CHECK(parse_json("x").is_err());
  CHECK(parse_json("1.").is_err());
  CHECK(parse_json("1e").is_err());
  CHECK(parse_json("1e+").is_err());
  // A leading zero parses as one number; the second digit is trailing
  // content rather than part of it.
  CHECK(parse_json("01").is_err());
  CHECK(parse_ok("-0.5e-2").as_number() == -0.005);
  CHECK(parse_ok("0").as_number() == 0.0);
}

TEST_CASE("an integer past i64 falls back to the float reading") {
  const JsonValue value = parse_ok("99999999999999999999999");
  CHECK(value.is_number());
  CHECK(value.as_number() == 1e23);
}

TEST_CASE("a number past the float range is out of range") {
  auto result = parse_json("1e999");
  CHECK(result.is_err());
  if (result.is_err()) {
    CHECK(std::move(result).unwrap_err().message == "number is out of range");
  }
}

TEST_CASE("structure errors name the missing punctuation") {
  CHECK(parse_json("").is_err());
  CHECK(parse_json("  ").is_err());
  CHECK(parse_json("x").is_err());
  CHECK(parse_json("{1:2}").is_err());
  CHECK(parse_json(R"({"a" 1})").is_err());
  CHECK(parse_json(R"({"a":1 "b":2})").is_err());
  CHECK(parse_json("[1 2]").is_err());
  CHECK(parse_json("[1,]").is_err());
}

TEST_CASE("empty containers are values of their kind") {
  const JsonValue object = parse_ok("{}");
  CHECK(object.is_object());
  CHECK(object.as_array().empty());
  const JsonValue array = parse_ok("[]");
  CHECK(array.is_array());
  CHECK(array.as_array().empty());
}

TEST_CASE("a non-finite number writes as null") {
  CHECK(to_json(JsonValue::make_number(std::numeric_limits<f64>::infinity())) ==
        "null");
  CHECK(to_json(JsonValue::make_number(
            std::numeric_limits<f64>::quiet_NaN())) == "null");
}

TEST_CASE("a large integral number round-trips through the writer") {
  const JsonValue value = JsonValue::make_number(9007199254740992.0);  // 2^53
  const JsonValue reparsed = parse_ok(to_json(value));
  CHECK(reparsed.as_number() == value.as_number());
}

TEST_CASE("the writer escapes control bytes as unicode") {
  std::string value = "a";
  value.push_back(static_cast<char>(1));
  value += "b\nc\td\"e\\f";
  CHECK(to_json(JsonValue::make_string(value)) ==
        "\"a\\u0001b\\nc\\td\\\"e\\\\f\"");
}

TEST_CASE("fallbacks apply only across a kind mismatch") {
  const JsonValue number = JsonValue::make_number(2.5);
  CHECK(number.number_or(9.0) == 2.5);
  CHECK(number.bool_or(true));
  CHECK(number.string_or("none") == "none");

  const JsonValue text = JsonValue::make_string("here");
  CHECK(text.string_or("none") == "here");
  CHECK(text.number_or(9.0) == 9.0);
  CHECK(!text.bool_or(false));

  const JsonValue flag = JsonValue::make_bool(true);
  CHECK(flag.bool_or(false));
  CHECK(flag.number_or(9.0) == 9.0);
}

TEST_CASE("container mutators are no-ops on the wrong kind") {
  JsonValue number = JsonValue::make_number(1.0);
  number.push(JsonValue::make_number(2.0));
  number.set("key", JsonValue::make_number(3.0));
  CHECK(number.is_number());
  CHECK(to_json(number) == "1");

  JsonValue array = JsonValue::make_array();
  array.set("key", JsonValue::make_number(3.0));
  CHECK(array.as_array().empty());
  array.push(JsonValue::make_number(4.0));
  CHECK(array.as_array().size() == 1);
}

TEST_CASE("setting a member twice replaces it in place") {
  const JsonValue value = parse_ok(R"({"a":1,"a":2,"b":3})");
  CHECK(to_json(value) == R"({"a":2,"b":3})");
  const JsonValue* replaced = value.find("a");
  CHECK(replaced != nullptr);
  if (replaced != nullptr) {
    CHECK(replaced->as_number() == 2.0);
  }
}

TEST_CASE("reads on the wrong kind are empty rather than loud") {
  const JsonValue array = parse_ok("[10,20]");
  CHECK(array.find("a") == nullptr);
  CHECK(array.key_at(0).empty());
  const JsonValue object = parse_ok(R"({"a":1})");
  CHECK(object.key_at(0) == "a");
  CHECK(object.key_at(1).empty());
  CHECK(object.key_at(999).empty());
}

}  // namespace text
