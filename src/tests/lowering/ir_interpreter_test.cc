// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "comp/ir_interpreter.h"

#include <array>
#include <bit>
#include <initializer_list>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "analyzer/comp_eval.h"
#include "analyzer/types.h"
#include "ast/ast.h"
#include "comp/comp_value.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"
#include "fpag/str/string_pool_id.h"
#include "ir/common.h"
#include "ir/function.h"
#include "ir/opcode.h"
#include "ir/seq_builder.h"
#include "ir/storage.h"
#include "ir/storage_builder.h"
#include "ir/symbol_table.h"
#include "ir/type.h"
#include "ir/type_util.h"
#include "ir/verifier.h"
#include "lowering/lowering.h"
#include "tests/lowering/lowering_fixture.h"

namespace lowering {

namespace {

// The checker and the interpreter share one budget, but pin the numbers
// themselves: comparing the two aliases would never fail.
static_assert(comp::COMP_BRANCH_QUOTA == 1'000'000);
static_assert(comp::COMP_MAX_CALL_DEPTH == 64);
static_assert(analyzer::COMP_BRANCH_QUOTA == 1'000'000);
static_assert(analyzer::COMP_MAX_CALL_DEPTH == 64);

// The initializer of the const item `name`, or an invalid index.
ast::ExprIdx find_const_init(const ast::AstArena& ast, std::string_view name) {
  for (u32 i = 0; i < static_cast<u32>(ast.items.size()); ++i) {
    const ast::ItemNode& item = ast.items[ast::ItemIdx(i)];
    if (item.kind != ast::ItemKind::Const) {
      continue;
    }
    const ast::ItemConst& konst = item.payload.get<ast::ItemConst>();
    if (konst.name.name == name) {
      return konst.init;
    }
  }
  return ast::ExprIdx(base::INVALID_IDX);
}

// The checker-side value for the const item `name`. The checked type
// table is moved into the evaluator's builder and put back through
// build(), so lowering reads the package it checked.
std::optional<comp::CompVal> ast_value(Fixture& f,
                                       analyzer::CheckedPackage& checked,
                                       std::string_view name) {
  const ast::ExprIdx init = find_const_init(f.ast, name);
  ir::StorageBuilder builder(std::move(checked.types).unwrap().take_state());
  bool ok = init.is_valid();
  comp::CompVal value;
  if (ok) {
    analyzer::CompEval evaluator(
        analyzer::CompInputs{checked.tree, f.strings, checked.modules,
                             checked.generic_insts, checked.type_origins,
                             checked.fn_insts},
        f.ast, builder, ir::PointerWidth::W64);
    auto evaluated = evaluator.evaluate_item(0, init, analyzer::NO_INST);
    ok = evaluated.is_ok();
    if (ok) {
      value = std::move(evaluated).unwrap();
    }
  }
  base::Result<ir::VerifiedStorage, ir::VerificationError> rebuilt =
      std::move(builder).build();
  if (rebuilt.is_err()) {
    return std::nullopt;
  }
  checked.types = std::move(rebuilt).unwrap();
  if (!ok) {
    return std::nullopt;
  }
  return value;
}

// The lowered function whose meta name is `name`. A specialization of a
// comp-parameter function keeps the source name; the cases use one
// instantiation each.
ir::FunctionIdx find_function(const ir::Storage& storage,
                              const ir::SymbolTable& strings,
                              std::string_view name) {
  for (ir::FunctionIdx idx(0); idx.idx < storage.functions().size(); ++idx) {
    if (strings.get(storage.functions()[idx].meta.name) == name) {
      return idx;
    }
  }
  return ir::FunctionIdx(base::INVALID_IDX);
}

comp::CompVal int_arg(ir::TypeIdx type, u64 bits) {
  comp::CompVal value;
  value.type = type;
  value.value.tag = comp::CompValue::Tag::Int;
  value.value.int_value = bits;
  return value;
}

comp::CompVal bool_arg(ir::TypeIdx type, bool bit) {
  comp::CompVal value;
  value.type = type;
  value.value.tag = comp::CompValue::Tag::Bool;
  value.value.bool_value = bit;
  return value;
}

// `values` as arguments typed by the function's parameters, or empty
// when the counts disagree.
std::vector<comp::CompVal> int_args(const ir::Storage& storage,
                                    ir::FunctionIdx fn,
                                    std::initializer_list<u64> values) {
  const ir::Function& function = storage.functions()[fn];
  std::vector<comp::CompVal> args;
  auto value = values.begin();
  for (ir::TypeIdx param : function.meta.param_types) {
    if (value == values.end()) {
      return {};
    }
    args.push_back(int_arg(param, *value));
    ++value;
  }
  if (value != values.end()) {
    return {};
  }
  return args;
}

std::vector<comp::CompVal> bool_args(const ir::Storage& storage,
                                     ir::FunctionIdx fn,
                                     std::initializer_list<bool> values) {
  const ir::Function& function = storage.functions()[fn];
  std::vector<comp::CompVal> args;
  auto value = values.begin();
  for (ir::TypeIdx param : function.meta.param_types) {
    if (value == values.end()) {
      return {};
    }
    args.push_back(bool_arg(param, *value));
    ++value;
  }
  if (value != values.end()) {
    return {};
  }
  return args;
}

struct RunResult {
  bool ok = false;
  comp::CompVal value;
  comp::IrRunError error;
};

RunResult run_function(const Fixture& f,
                       const ir::Storage& storage,
                       ir::FunctionIdx fn,
                       std::span<const comp::CompVal> args,
                       u64 quota,
                       u32 depth) {
  RunResult out;
  base::Result<comp::CompVal, comp::IrRunError> result =
      comp::interpret_function(storage, f.strings, ir::PointerWidth::W64, fn,
                               args, quota, depth);
  if (result.is_err()) {
    out.error = std::move(result).unwrap_err();
    return out;
  }
  out.ok = true;
  out.value = std::move(result).unwrap();
  return out;
}

// Both sides carry one value; integers wrap like the opcodes that
// produced them, so the comparison reads through the type's width.
void check_same_value(const ir::Storage& storage,
                      const ir::SymbolTable& strings,
                      const comp::CompVal& expected,
                      const comp::CompVal& actual) {
  CHECK(expected.type.idx == actual.type.idx);
  CHECK(expected.value.tag == actual.value.tag);
  if (expected.value.tag != actual.value.tag) {
    return;
  }
  if (expected.value.tag == comp::CompValue::Tag::Bool) {
    CHECK(expected.value.bool_value == actual.value.bool_value);
    return;
  }
  if (expected.value.tag == comp::CompValue::Tag::Int) {
    const ir::TypeTag tag = storage.types()[expected.type].tag;
    CHECK((expected.value.int_value & comp::mask(tag)) ==
          (actual.value.int_value & comp::mask(tag)));
    return;
  }
  if (expected.value.tag == comp::CompValue::Tag::Str) {
    CHECK(expected.value.str_id == actual.value.str_id);
    CHECK(expected.value.str_offset == actual.value.str_offset);
    CHECK(expected.value.str_length == actual.value.str_length);
    CHECK(expected.value.owned_str == actual.value.owned_str);
    CHECK(comp::string_bytes(expected.value, strings) ==
          comp::string_bytes(actual.value, strings));
    return;
  }
  if (expected.value.tag == comp::CompValue::Tag::Float) {
    // The value carries its IEEE bits, so the read-back comparison is
    // exact whatever the digits rounded to.
    const ir::TypeTag tag = storage.types()[expected.type].tag;
    CHECK(ir::is_float_type(tag));
    if (!ir::is_float_type(tag)) {
      return;
    }
    CHECK(std::bit_cast<u64>(expected.value.float_value) ==
          std::bit_cast<u64>(actual.value.float_value));
    return;
  }
  if (expected.value.tag == comp::CompValue::Tag::Enum) {
    CHECK(expected.value.variant == actual.value.variant);
  }
  if (expected.value.tag == comp::CompValue::Tag::Tuple ||
      expected.value.tag == comp::CompValue::Tag::Array ||
      expected.value.tag == comp::CompValue::Tag::Struct ||
      expected.value.tag == comp::CompValue::Tag::Enum) {
    CHECK(expected.value.fields.size() == actual.value.fields.size());
    if (expected.value.fields.size() != actual.value.fields.size()) {
      return;
    }
    for (usize i = 0; i < expected.value.fields.size(); ++i) {
      check_same_value(storage, strings,
                       comp::CompVal{expected.value.fields[i], expected.type},
                       comp::CompVal{actual.value.fields[i], actual.type});
    }
  }
}

void check_int_value(const ir::Storage& storage,
                     const comp::CompVal& value,
                     u64 expected) {
  CHECK(value.value.tag == comp::CompValue::Tag::Int);
  if (value.value.tag != comp::CompValue::Tag::Int) {
    return;
  }
  const ir::TypeTag tag = storage.types()[value.type].tag;
  CHECK((value.value.int_value & comp::mask(tag)) ==
        (expected & comp::mask(tag)));
}

// One checked-and-lowered package plus the fixture that owns the arenas
// its tables point into, and the checker's values for the const
// items the case named.
struct Scenario {
  Fixture fixture;
  CheckCase checked;
  std::vector<comp::CompVal> asts;
  LowerCase lowered;
  // The lowered storage the package owns, valid once `build_scenario`
  // returned true.
  const ir::Storage* storage = nullptr;
};

// Checks `source`, evaluates each const item in `const_names`
// through the checker path, then lowers the same package.
bool build_scenario(VirtualDir& dir,
                    std::string_view source,
                    std::initializer_list<std::string_view> const_names,
                    Scenario& scenario) {
  write_all(dir, {{"main.al", source}});
  scenario.checked = check_case(dir, "main.al", {"main.al"}, scenario.fixture);
  if (!scenario.checked.ok || !scenario.checked.checked.has_value()) {
    return false;
  }
  for (std::string_view name : const_names) {
    std::optional<comp::CompVal> value =
        ast_value(scenario.fixture, *scenario.checked.checked, name);
    if (!value.has_value()) {
      return false;
    }
    scenario.asts.push_back(std::move(*value));
  }
  scenario.lowered = lower_checked_case(std::move(*scenario.checked.checked),
                                        scenario.fixture);
  if (!scenario.lowered.lowered.has_value()) {
    return false;
  }
  scenario.storage = &*scenario.lowered.lowered->storage;
  return true;
}

// The checker-side value and the lowered IR's value for the same call
// carry one value.
bool check_checker_and_lowered_value(const Scenario& scenario,
                                     std::string_view name,
                                     std::initializer_list<u64> args,
                                     u32 index) {
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, name);
  CHECK(fn.is_valid());
  if (!fn.is_valid() || index >= scenario.asts.size()) {
    return false;
  }
  const std::vector<comp::CompVal> call_args = int_args(storage, fn, args);
  CHECK(call_args.size() == args.size());
  if (call_args.size() != args.size()) {
    return false;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, call_args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (!run.ok) {
    return false;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[index],
                   run.value);
  return true;
}

// A comp call can name a function in another module of the same package.
// Arguments are checked in the caller; the callee body and its nested
// lookups must be checked in the definition's module.
TEST_CASE("Comp evaluation follows a callee into another module") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "use self::shapes::twice;\n"
                   "const R: i32 := twice(21)\n"
                   "fn main() {\n"
                   "}\n"},
                  {"shapes.al",
                   "pub comp fn twice(x: i32) -> i32 {\n"
                   "  ret x + x\n"
                   "}\n"}});

  Scenario scenario;
  scenario.checked =
      check_case(dir, "main.al", {"main.al", "shapes.al"}, scenario.fixture);
  CHECK(scenario.checked.ok);
  CHECK(scenario.checked.checked.has_value());
  if (!scenario.checked.checked.has_value()) {
    return;
  }
  const std::optional<comp::CompVal> value =
      ast_value(scenario.fixture, *scenario.checked.checked, "R");
  CHECK(value.has_value());
  if (!value.has_value()) {
    return;
  }
  scenario.lowered = lower_checked_case(std::move(*scenario.checked.checked),
                                        scenario.fixture);
  CHECK(scenario.lowered.lowered.has_value());
  if (!scenario.lowered.lowered.has_value()) {
    return;
  }
  scenario.storage = &*scenario.lowered.lowered->storage;
  check_int_value(*scenario.storage, *value, 42);
}

}  // namespace

TEST_CASE("Checker and lowering read one value from branches and arithmetic") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "comp fn price(kind: i32, count: i32) -> i32 {\n"
                     "  mut unit := 0\n"
                     "  if kind < 3 {\n"
                     "    unit = 5\n"
                     "  } else {\n"
                     "    unit = 7\n"
                     "  }\n"
                     "  ret unit * count + kind\n"
                     "}\n"
                     "const R: i32 := price(4, 3)\n"
                     "fn main() {\n"
                     "}\n",
                     {"R"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "price");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {4, 3});
  CHECK(args.size() == 2);
  if (args.size() != 2) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(scenario.asts.size() == 1);
  if (!run.ok || scenario.asts.size() != 1) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   run.value);
  check_int_value(storage, run.value, 25);
}

TEST_CASE("A float constant keeps the digits' value at its own type") {
  // The largest finite double rides the summary path: its initializer
  // is a float literal the const evaluator must carry whole, at the
  // type the checker fixed, so a use reads the value the digits name.
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "const WIDE: f64 := 1.7976931348623157e308f64\n"
                     "const HALF: f32 := 0.5f32\n"
                     "fn main() {\n"
                     "}\n",
                     {"WIDE", "HALF"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.asts.size() == 2);
  if (scenario.asts.size() != 2) {
    return;
  }
  const comp::CompVal& wide = scenario.asts[0];
  CHECK(wide.value.tag == comp::CompValue::Tag::Float);
  CHECK(std::bit_cast<u64>(wide.value.float_value) == 0x7fefffffffffffffull);
  const comp::CompVal& half = scenario.asts[1];
  CHECK(half.value.tag == comp::CompValue::Tag::Float);
  CHECK(half.value.float_value == 0.5);
}

TEST_CASE("Checker and lowering read one value from a while loop") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn sum(n: i32) -> i32 {\n"
                                    "  mut i := 0\n"
                                    "  mut total := 0\n"
                                    "  while i < n {\n"
                                    "    total = total + i\n"
                                    "    i = i + 1\n"
                                    "  }\n"
                                    "  ret total\n"
                                    "}\n"
                                    "const R: i32 := sum(10)\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"R"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "sum");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {10});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(scenario.asts.size() == 1);
  if (!run.ok || scenario.asts.size() != 1) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   run.value);
  check_int_value(storage, run.value, 45);
}

TEST_CASE("Checker and lowering read one value from a direct call") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "fn double(comp n: i32) -> i32 {\n"
                                    "  ret n * 2\n"
                                    "}\n"
                                    "fn quad(comp n: i32) -> i32 {\n"
                                    "  ret double(n) * 2\n"
                                    "}\n"
                                    "const R: i32 := quad(21)\n"
                                    "const S: i32 := double(21)\n"
                                    "fn main() {\n"
                                    "  _ := quad(21)\n"
                                    "}\n",
                                    {"R", "S"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const std::vector<comp::CompVal> no_args;
  const ir::FunctionIdx quad =
      find_function(storage, scenario.fixture.strings, "quad");
  const ir::FunctionIdx doubled =
      find_function(storage, scenario.fixture.strings, "double");
  CHECK(quad.is_valid());
  CHECK(doubled.is_valid());
  CHECK(scenario.asts.size() == 2);
  if (!quad.is_valid() || !doubled.is_valid() || scenario.asts.size() != 2) {
    return;
  }
  const RunResult quad_run = run_function(scenario.fixture, storage, quad,
                                          no_args, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(quad_run.ok);
  if (quad_run.ok) {
    check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                     quad_run.value);
    check_int_value(storage, quad_run.value, 84);
  }
  const RunResult double_run = run_function(
      scenario.fixture, storage, doubled, no_args, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(double_run.ok);
  if (double_run.ok) {
    check_same_value(storage, scenario.fixture.strings, scenario.asts[1],
                     double_run.value);
    check_int_value(storage, double_run.value, 42);
  }
}

TEST_CASE("Checker and lowering read one value from casts and signed shifts") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn mix(x: i32) -> i32 {\n"
                                    "  y := x as i64\n"
                                    "  ret ((y * 3 - 1) as i32) >> 1\n"
                                    "}\n"
                                    "const R: i32 := mix(0 - 7)\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"R"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "mix");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args =
      int_args(storage, fn, {static_cast<u64>(-7)});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(scenario.asts.size() == 1);
  if (!run.ok || scenario.asts.size() != 1) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   run.value);
}

TEST_CASE("Comp evaluation widens a negative value by its sign") {
  VirtualDir dir;
  Scenario scenario;
  // Both paths use the same interpreter, so agreeing on a value proves
  // nothing; these assert what the widened value is.
  const bool built = build_scenario(dir,
                                    "comp fn widen(x: i32) -> i64 {\n"
                                    "  ret x as i64\n"
                                    "}\n"
                                    "const R: i64 := widen(0 - 81)\n"
                                    "const N: i32 := ((0 - 84) as i8) as i32\n"
                                    "const M: u32 := ((0 - 1) as u16) as u32\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"R", "N", "M"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  CHECK(scenario.asts.size() == 3);
  if (scenario.asts.size() != 3) {
    return;
  }
  check_int_value(storage, scenario.asts[0], static_cast<u64>(-81));
  check_int_value(storage, scenario.asts[1], static_cast<u64>(-84));
  // `0 - 1` written as u16 is 65535, so widening it keeps 65535 while
  // the same bits written as i16 widen to the whole mask.
  check_int_value(storage, scenario.asts[2], 0xFFFFu);

  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "widen");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args =
      int_args(storage, fn, {static_cast<u64>(-81)});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (!run.ok) {
    return;
  }
  check_int_value(storage, run.value, static_cast<u64>(-81));
}

TEST_CASE(
    "Checker and lowering read one value from unsigned bitwise operations") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "comp fn weave(x: u32) -> u32 {\n"
                     "  ret ((x << 3) ^ (x >> 1)) | (x & 0xF0u32)\n"
                     "}\n"
                     "const R: u32 := weave(12u32)\n"
                     "fn main() {\n"
                     "}\n",
                     {"R"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "weave");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {12});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(scenario.asts.size() == 1);
  if (!run.ok || scenario.asts.size() != 1) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   run.value);
  check_int_value(storage, run.value, 102);
}

TEST_CASE("Checker and lowering read one value from booleans") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "comp fn agree(a: bool, b: bool) -> bool {\n"
                     "  ret a && !b\n"
                     "}\n"
                     "const R: bool := agree(true, false)\n"
                     "fn main() {\n"
                     "}\n",
                     {"R"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "agree");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = bool_args(storage, fn, {true, false});
  CHECK(args.size() == 2);
  if (args.size() != 2) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(scenario.asts.size() == 1);
  if (!run.ok || scenario.asts.size() != 1) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   run.value);
  CHECK(run.value.value.tag == comp::CompValue::Tag::Bool);
  CHECK(run.value.value.bool_value);
}

TEST_CASE("IR interpreter returns from an early Ret") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn clamp(x: i32) -> i32 {\n"
                                    "  if x < 0 {\n"
                                    "    ret 0\n"
                                    "  }\n"
                                    "  ret x\n"
                                    "}\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "clamp");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> negative =
      int_args(storage, fn, {static_cast<u64>(-5)});
  const std::vector<comp::CompVal> positive = int_args(storage, fn, {3});
  CHECK(negative.size() == 1);
  CHECK(positive.size() == 1);
  if (negative.size() != 1 || positive.size() != 1) {
    return;
  }
  const RunResult clamped = run_function(scenario.fixture, storage, fn,
                                         negative, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(clamped.ok);
  if (clamped.ok) {
    check_int_value(storage, clamped.value, 0);
  }
  const RunResult passed = run_function(scenario.fixture, storage, fn, positive,
                                        comp::COMP_BRANCH_QUOTA, 0);
  CHECK(passed.ok);
  if (passed.ok) {
    check_int_value(storage, passed.value, 3);
  }
}

TEST_CASE("Checker and lowering read one value from recursion inside the cap") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "fn fact(n: i32) -> i32 {\n"
                                    "  if n <= 1 {\n"
                                    "    ret 1\n"
                                    "  }\n"
                                    "  ret n * fact(n - 1)\n"
                                    "}\n"
                                    "fn main() {\n"
                                    "  _ := fact(5)\n"
                                    "}\n",
                                    {}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "fact");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {5});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (run.ok) {
    check_int_value(storage, run.value, 120);
  }
}

TEST_CASE("IR interpreter refuses past the call depth") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "fn fact(n: i32) -> i32 {\n"
                                    "  if n <= 1 {\n"
                                    "    ret 1\n"
                                    "  }\n"
                                    "  ret n * fact(n - 1)\n"
                                    "}\n"
                                    "fn main() {\n"
                                    "  _ := fact(5)\n"
                                    "}\n",
                                    {}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "fact");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {100});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(!run.ok);
  CHECK(run.error.kind == comp::IrRunError::Kind::Depth);
  CHECK(!run.error.what.empty());
}

TEST_CASE("IR interpreter refuses past the branch quota") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn sum(n: i32) -> i32 {\n"
                                    "  mut i := 0\n"
                                    "  mut total := 0\n"
                                    "  while i < n {\n"
                                    "    total = total + i\n"
                                    "    i = i + 1\n"
                                    "  }\n"
                                    "  ret total\n"
                                    "}\n"
                                    "const R: i32 := sum(100)\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"R"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "sum");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {100});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run =
      run_function(scenario.fixture, storage, fn, args, 10, 0);
  CHECK(!run.ok);
  CHECK(run.error.kind == comp::IrRunError::Kind::Quota);
  CHECK(run.error.instr.is_valid());
  CHECK(!run.error.what.empty());
}

TEST_CASE("IR interpreter refuses a float operation") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "fn scale(x: i32) -> f32 {\n"
                                    "  ret x as f32\n"
                                    "}\n"
                                    "fn main() {\n"
                                    "  _ := scale(1)\n"
                                    "}\n",
                                    {}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx fn =
      find_function(storage, scenario.fixture.strings, "scale");
  CHECK(fn.is_valid());
  if (!fn.is_valid()) {
    return;
  }
  const std::vector<comp::CompVal> args = int_args(storage, fn, {1});
  CHECK(args.size() == 1);
  if (args.size() != 1) {
    return;
  }
  const RunResult run = run_function(scenario.fixture, storage, fn, args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(!run.ok);
  CHECK(run.error.kind == comp::IrRunError::Kind::Unsupported);
  CHECK(run.error.instr.is_valid());
  CHECK(run.error.what.find("float") != std::string_view::npos);
}

namespace {

// `f() -> i32 { ret max + 1 }` with `op` as the add, built by hand so
// one instruction's behavior is read without a source program around
// it.
ir::VerifiedStorage overflow_add_ir(ir::SymbolTable& strings, ir::Opcode op) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i32 = ir::primitive_idx(ir::TypeTag::I32);
  const ir::ImmutableIdx maximum =
      builder.immutable({.type = i32, .data = {.i32_value = 2147483647}});
  const ir::ImmutableIdx one =
      builder.immutable({.type = i32, .data = {.i32_value = 1}});
  ir::OperandSeq args;
  args.push(builder.operand(ir::Operand::from_immutable(maximum, i32)));
  args.push(builder.operand(ir::Operand::from_immutable(one, i32)));
  const ir::InstructionIdx sum =
      builder.instr({.op = op,
                     .flags = {},
                     .dst = ir::RegisterIdx(0),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = args.finish()});
  builder.reg({.type = i32, .def_idx = sum});
  const ir::OperandIdx result =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(0), i32));
  const ir::InstructionIdx ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {result, 1}});
  ir::InstrSeq instrs;
  instrs.push(sum);
  instrs.push(ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({.meta = {.return_type = i32,
                             .param_types = {},
                             .name = strings.intern("f"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Foreign,
                             .generics = ir::TypeIdxRange{}},
                    .blocks = {block, 1}});
  return std::move(builder).build().unwrap();
}

// `IntRem` over two i64 parameters: the shape a source-level `%` never
// lowers to, because `lower_int_division` replaces a `-1` divisor
// before the instruction is emitted, so only raw IR - a deserialized
// package - reaches the interpreter's `MIN % -1` arm.
ir::VerifiedStorage min_rem_ir(ir::SymbolTable& strings) {
  ir::StorageBuilder builder;
  const ir::TypeIdx i64 = ir::primitive_idx(ir::TypeTag::I64);
  const ir::RegisterIdx left(0);
  const ir::RegisterIdx right(1);
  const ir::RegisterIdx remainder(2);
  builder.reg({.type = i64, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  builder.reg({.type = i64, .def_idx = ir::InstructionIdx(base::INVALID_IDX)});
  ir::OperandSeq operands;
  operands.push(builder.operand(ir::Operand::from_register(left, i64)));
  operands.push(builder.operand(ir::Operand::from_register(right, i64)));
  const ir::InstructionIdx rem =
      builder.instr({.op = ir::Opcode::IntRem,
                     .flags = {},
                     .dst = remainder,
                     .measure = ir::TypeIdx::invalid(),
                     .operands = operands.finish()});
  builder.reg({.type = i64, .def_idx = rem});
  const ir::OperandIdx result =
      builder.operand(ir::Operand::from_register(remainder, i64));
  const ir::InstructionIdx ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx(base::INVALID_IDX),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {result, 1}});
  ir::InstrSeq instrs;
  instrs.push(rem);
  instrs.push(ret);
  ir::BlockParamSeq params;
  params.push(builder.block_param({.type = i64, .reg = left}));
  params.push(builder.block_param({.type = i64, .reg = right}));
  const ir::BlockIdx block = builder.block(
      {.instrs = instrs.finish(), .block_params = params.finish()});
  builder.function({.meta = {.return_type = i64,
                             .param_types = {},
                             .name = strings.intern("rem"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Foreign,
                             .generics = ir::TypeIdxRange{}},
                    .blocks = {block, 1}});
  return std::move(builder).build().unwrap();
}

}  // namespace

TEST_CASE("IR interpreter refuses an overflowing source add") {
  Fixture f;
  ir::VerifiedStorage storage = overflow_add_ir(f.strings, ir::Opcode::IntAdd);
  const RunResult run = run_function(f, *storage, ir::FunctionIdx(0), {},
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(!run.ok);
  CHECK(run.error.kind == comp::IrRunError::Kind::Overflow);
}

TEST_CASE("IR interpreter wraps where the opcode says so") {
  Fixture f;
  ir::VerifiedStorage storage =
      overflow_add_ir(f.strings, ir::Opcode::IntAddWrap);
  const RunResult run = run_function(f, *storage, ir::FunctionIdx(0), {},
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(run.value.value.tag == comp::CompValue::Tag::Int);
  CHECK(run.value.value.int_value == 2147483648ull);
}

TEST_CASE("IR interpreter answers MIN % -1 as zero") {
  Fixture f;
  ir::VerifiedStorage storage = min_rem_ir(f.strings);
  constexpr u64 MIN = static_cast<u64>(1) << 63;
  const ir::TypeIdx i64 = ir::primitive_idx(ir::TypeTag::I64);
  const std::vector<comp::CompVal> args{int_arg(i64, MIN),
                                        int_arg(i64, ~static_cast<u64>(0))};
  const RunResult run = run_function(f, *storage, ir::FunctionIdx(0), args,
                                     comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  CHECK(run.value.value.tag == comp::CompValue::Tag::Int);
  CHECK(run.value.value.int_value == 0);
}

// The scrutinee is the constructed place itself, so no aggregate value
// is ever loaded: comp evaluation carries scalars only, and the enum
// opcodes are what the interpreter reads the variants through.
TEST_CASE(
    "Checker and lowering read one value from enum variants and payloads") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "enum Grade { Point(u32), Pass, Fail }\n"
                                    "const D: Grade := Grade::Point(7u32)\n"
                                    "comp fn score(mark: u32) -> u32 {\n"
                                    "  ret match Grade::Point(mark) {\n"
                                    "    Grade::Point(p) => p,\n"
                                    "    Grade::Pass => 100u32,\n"
                                    "    Grade::Fail => 0u32,\n"
                                    "  }\n"
                                    "}\n"
                                    "comp fn pass() -> u32 {\n"
                                    "  ret match Grade::Pass {\n"
                                    "    Grade::Point(p) => p,\n"
                                    "    Grade::Pass => 100u32,\n"
                                    "    Grade::Fail => 0u32,\n"
                                    "  }\n"
                                    "}\n"
                                    "comp fn fail() -> u32 {\n"
                                    "  ret match Grade::Fail {\n"
                                    "    Grade::Point(p) => p,\n"
                                    "    Grade::Pass => 100u32,\n"
                                    "    Grade::Fail => 0u32,\n"
                                    "  }\n"
                                    "}\n"
                                    "const A: u32 := score(42u32)\n"
                                    "const B: u32 := pass()\n"
                                    "const C: u32 := fail()\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"A", "B", "C"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx score =
      find_function(storage, scenario.fixture.strings, "score");
  const ir::FunctionIdx pass =
      find_function(storage, scenario.fixture.strings, "pass");
  const ir::FunctionIdx fail =
      find_function(storage, scenario.fixture.strings, "fail");
  CHECK(score.is_valid());
  CHECK(pass.is_valid());
  CHECK(fail.is_valid());
  if (!score.is_valid() || !pass.is_valid() || !fail.is_valid()) {
    return;
  }
  CHECK(scenario.asts.size() == 3);
  if (scenario.asts.size() != 3) {
    return;
  }
  const std::vector<comp::CompVal> mark = int_args(storage, score, {42});
  CHECK(mark.size() == 1);
  if (mark.size() != 1) {
    return;
  }
  const RunResult carried = run_function(scenario.fixture, storage, score, mark,
                                         comp::COMP_BRANCH_QUOTA, 0);
  const RunResult given = run_function(scenario.fixture, storage, pass, {},
                                       comp::COMP_BRANCH_QUOTA, 0);
  const RunResult denied = run_function(scenario.fixture, storage, fail, {},
                                        comp::COMP_BRANCH_QUOTA, 0);
  CHECK(carried.ok);
  CHECK(given.ok);
  CHECK(denied.ok);
  if (!carried.ok || !given.ok || !denied.ok) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   carried.value);
  check_int_value(storage, carried.value, 42);
  check_same_value(storage, scenario.fixture.strings, scenario.asts[1],
                   given.value);
  check_int_value(storage, given.value, 100);
  check_same_value(storage, scenario.fixture.strings, scenario.asts[2],
                   denied.value);
  check_int_value(storage, denied.value, 0);
}

TEST_CASE("Checker and lowering read one value from a niche-carrying enum") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "enum Maybe { Yes(bool), No }\n"
                     "comp fn say(flag: bool) -> i32 {\n"
                     "  ret match Maybe::Yes(flag) {\n"
                     "    Maybe::Yes(b) => if b { 1 } else { 2 },\n"
                     "    Maybe::No => 3,\n"
                     "  }\n"
                     "}\n"
                     "comp fn absent() -> i32 {\n"
                     "  ret match Maybe::No {\n"
                     "    Maybe::Yes(b) => if b { 1 } else { 2 },\n"
                     "    Maybe::No => 3,\n"
                     "  }\n"
                     "}\n"
                     "const A: i32 := say(true)\n"
                     "const B: i32 := say(false)\n"
                     "const C: i32 := absent()\n"
                     "fn main() {\n"
                     "}\n",
                     {"A", "B", "C"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  const ir::FunctionIdx say =
      find_function(storage, scenario.fixture.strings, "say");
  const ir::FunctionIdx absent =
      find_function(storage, scenario.fixture.strings, "absent");
  CHECK(say.is_valid());
  CHECK(absent.is_valid());
  if (!say.is_valid() || !absent.is_valid()) {
    return;
  }
  CHECK(scenario.asts.size() == 3);
  if (scenario.asts.size() != 3) {
    return;
  }
  const std::vector<comp::CompVal> up = bool_args(storage, say, {true});
  const std::vector<comp::CompVal> down = bool_args(storage, say, {false});
  CHECK(up.size() == 1);
  CHECK(down.size() == 1);
  if (up.size() != 1 || down.size() != 1) {
    return;
  }
  const RunResult set = run_function(scenario.fixture, storage, say, up,
                                     comp::COMP_BRANCH_QUOTA, 0);
  const RunResult unset = run_function(scenario.fixture, storage, say, down,
                                       comp::COMP_BRANCH_QUOTA, 0);
  const RunResult empty = run_function(scenario.fixture, storage, absent, {},
                                       comp::COMP_BRANCH_QUOTA, 0);
  CHECK(set.ok);
  CHECK(unset.ok);
  CHECK(empty.ok);
  if (!set.ok || !unset.ok || !empty.ok) {
    return;
  }
  check_same_value(storage, scenario.fixture.strings, scenario.asts[0],
                   set.value);
  check_int_value(storage, set.value, 1);
  check_same_value(storage, scenario.fixture.strings, scenario.asts[1],
                   unset.value);
  check_int_value(storage, unset.value, 2);
  check_same_value(storage, scenario.fixture.strings, scenario.asts[2],
                   empty.value);
  check_int_value(storage, empty.value, 3);
}

// A method row recorded at the definition site names no instantiation:
// its body was checked against declared parameters, so a reader that
// reaches one falls back to the receiver's key instead of trusting the
// row.
TEST_CASE("Checker falls back from a definition-site method row") {
  VirtualDir dir;
  Fixture fixture;
  write_all(dir, {{"main.al",
                   "struct Counter {\n"
                   "  n: i32,\n"
                   "}\n"
                   "impl Counter {\n"
                   "  fn bump(self: Counter) -> i32 {\n"
                   "    ret self.n + 1\n"
                   "  }\n"
                   "}\n"
                   "const V: bool := comp {\n"
                   "  c := Counter { n: 41 }\n"
                   "  c.bump() == 42\n"
                   "}\n"
                   "fn main() {\n"
                   "  _ := V\n"
                   "}\n"}});
  CheckCase checked = check_case(dir, "main.al", {"main.al"}, fixture);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }
  analyzer::CheckedPackage& package = *checked.checked;
  const std::optional<comp::CompVal> concrete =
      ast_value(fixture, package, "V");
  CHECK(concrete.has_value());
  if (!concrete.has_value()) {
    return;
  }
  CHECK(concrete->value.tag == comp::CompValue::Tag::Bool);
  CHECK(concrete->value.bool_value);
  bool poked = false;
  for (analyzer::CheckedModule& module : package.modules) {
    for (analyzer::CheckedModule::MethodInfo& method : module.methods) {
      if (method.name != "bump") {
        continue;
      }
      method.method_inst = analyzer::PARAM_INST;
      poked = true;
    }
  }
  CHECK(poked);
  const std::optional<comp::CompVal> fallback =
      ast_value(fixture, package, "V");
  CHECK(fallback.has_value());
  if (!fallback.has_value()) {
    return;
  }
  CHECK(fallback->value.tag == comp::CompValue::Tag::Bool);
  CHECK(fallback->value.bool_value);
}

// An early `ret` reached inside a branch hands the return to the body
// that owns it, so both paths end the call with the same value.
TEST_CASE("Checker and lowering read one value from an early return") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn clamp_high(n: i32) -> i32 {\n"
                                    "  if n > 10 {\n"
                                    "    ret 10\n"
                                    "  }\n"
                                    "  ret n\n"
                                    "}\n"
                                    "comp fn pick(kind: i32) -> i32 {\n"
                                    "  match kind {\n"
                                    "    0 => ret 7,\n"
                                    "    _ => {}\n"
                                    "  }\n"
                                    "  ret kind\n"
                                    "}\n"
                                    "comp fn inner(n: i32) -> i32 {\n"
                                    "  {\n"
                                    "    if n > 0 {\n"
                                    "      ret 5\n"
                                    "    }\n"
                                    "  }\n"
                                    "  ret n\n"
                                    "}\n"
                                    "const A: i32 := clamp_high(42)\n"
                                    "const B: i32 := pick(0)\n"
                                    "const C: i32 := inner(2)\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"A", "B", "C"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  CHECK(scenario.asts.size() == 3);
  if (scenario.asts.size() != 3) {
    return;
  }
  check_int_value(storage, scenario.asts[0], 10);
  check_int_value(storage, scenario.asts[1], 7);
  check_int_value(storage, scenario.asts[2], 5);
  CHECK(check_checker_and_lowered_value(scenario, "clamp_high", {42}, 0));
  CHECK(check_checker_and_lowered_value(scenario, "pick", {0}, 1));
  CHECK(check_checker_and_lowered_value(scenario, "inner", {2}, 2));
}

TEST_CASE("Checker and lowering read one value from a match-arm jump") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn stop_at() -> i32 {\n"
                                    "  mut i := 0\n"
                                    "  mut out := 0\n"
                                    "  while i < 4 {\n"
                                    "    match i {\n"
                                    "      2 => break,\n"
                                    "      _ => {}\n"
                                    "    }\n"
                                    "    out = out + i\n"
                                    "    i = i + 1\n"
                                    "  }\n"
                                    "  ret out\n"
                                    "}\n"
                                    "comp fn skip_three() -> i32 {\n"
                                    "  mut i := 0\n"
                                    "  mut out := 0\n"
                                    "  while i < 4 {\n"
                                    "    i = i + 1\n"
                                    "    match i {\n"
                                    "      3 => continue,\n"
                                    "      _ => {}\n"
                                    "    }\n"
                                    "    out = out + i\n"
                                    "  }\n"
                                    "  ret out\n"
                                    "}\n"
                                    "const A: i32 := stop_at()\n"
                                    "const B: i32 := skip_three()\n"
                                    "fn main() {\n"
                                    "}\n",
                                    {"A", "B"}, scenario);
  CHECK(built);
  if (!built) {
    return;
  }
  CHECK(scenario.storage != nullptr);
  if (scenario.storage == nullptr) {
    return;
  }
  const ir::Storage& storage = *scenario.storage;
  CHECK(scenario.asts.size() == 2);
  if (scenario.asts.size() != 2) {
    return;
  }
  check_int_value(storage, scenario.asts[0], 1);
  check_int_value(storage, scenario.asts[1], 7);
  CHECK(check_checker_and_lowered_value(scenario, "stop_at", {}, 0));
  CHECK(check_checker_and_lowered_value(scenario, "skip_three", {}, 1));
}

// One instruction row over `operands`, which the caller emitted
// back to back so the row can name them as a range.
ir::InstructionIdx emit(ir::StorageBuilder& builder,
                        ir::Opcode op,
                        ir::RegisterIdx dst,
                        std::initializer_list<ir::OperandIdx> operands) {
  return builder.instr(
      {.op = op,
       .flags = {},
       .dst = dst,
       .measure = ir::TypeIdx::invalid(),
       .operands = {*operands.begin(), static_cast<u32>(operands.size())}});
}

// Eight bytes filled in two halves, then a copy of six bytes reading
// from offset 0 into offset 2: the source and destination ranges touch,
// so a copy that moves bytes as it goes reads bytes it already wrote.
// The returned byte sits at offset 6, which the copy reaches only from
// the untouched first half.
ir::Storage touching_copy_storage(ir::SymbolTable& strings) {
  ir::StorageBuilder builder;
  const ir::TypeIdx u8 = builder.primitive(ir::TypeTag::U8);
  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::TypeIdx u8_ref = builder.reference_type(u8, false);

  const auto count = [&](::i32 value) {
    return builder.operand(ir::Operand::from_immutable(
        builder.immutable({.type = i32, .data = {.i32_value = value}}), i32));
  };
  const auto byte = [&](::u8 value) {
    return builder.operand(ir::Operand::from_immutable(
        builder.immutable({.type = u8, .data = {.u8_value = value}}), u8));
  };
  const auto place = [&](ir::RegisterIdx reg) {
    return builder.operand(ir::Operand::from_register(reg, u8));
  };
  const auto ref = [&](ir::RegisterIdx reg) {
    return builder.operand(ir::Operand::from_register(reg, u8_ref));
  };

  const ir::RegisterIdx buffer(0);
  const ir::RegisterIdx high_half(1);
  const ir::RegisterIdx low_start(2);
  const ir::RegisterIdx tail(3);
  const ir::RegisterIdx loaded(4);

  const ir::InstructionIdx alloc =
      emit(builder, ir::Opcode::Alloca, buffer, {count(8)});
  emit(builder, ir::Opcode::Memset, ir::RegisterIdx::invalid(),
       {place(buffer), byte(0x41), count(4)});
  const ir::InstructionIdx at_high = emit(builder, ir::Opcode::GetElementPtr,
                                          high_half, {ref(buffer), count(4)});
  emit(builder, ir::Opcode::Memset, ir::RegisterIdx::invalid(),
       {place(high_half), byte(0x42), count(4)});
  const ir::InstructionIdx at_low = emit(builder, ir::Opcode::GetElementPtr,
                                         low_start, {ref(buffer), count(2)});
  emit(builder, ir::Opcode::Memcopy, ir::RegisterIdx::invalid(),
       {ref(low_start), ref(buffer), count(6)});
  const ir::InstructionIdx at_tail =
      emit(builder, ir::Opcode::GetElementPtr, tail, {ref(buffer), count(6)});
  const ir::InstructionIdx load =
      emit(builder, ir::Opcode::Load, loaded, {ref(tail)});
  emit(builder, ir::Opcode::Ret, ir::RegisterIdx::invalid(), {place(loaded)});

  builder.reg({.type = u8, .def_idx = alloc});
  builder.reg({.type = u8, .def_idx = at_high});
  builder.reg({.type = u8, .def_idx = at_low});
  builder.reg({.type = u8, .def_idx = at_tail});
  builder.reg({.type = u8, .def_idx = load});

  const ir::BlockIdx entry =
      builder.block({.instrs = {alloc, 9}, .block_params = {}});
  const ir::FunctionMeta meta{
      .return_type = u8,
      .param_types = {},
      .name = strings.intern("copy_bytes"),
      .path = str::EMPTY_STRING_ID,
      .kind = ir::SymbolKind::Free,
      .generics = ir::TypeIdxRange{},
  };
  builder.function({.meta = meta, .blocks = {entry, 1}});
  return std::move(builder).build().unwrap().unwrap();
}

// A single-variant enum whose only payload is zero-sized has no bytes in
// memory. The interpreter must rebuild the field from the type, the way
// the checker built it from the AST.
ir::Storage zst_enum_storage(ir::SymbolTable& strings, bool unit_payload) {
  ir::StorageBuilder builder;
  const ir::TypeIdx empty = builder.reserve_struct(str::INVALID_STRING_POOL_ID);
  builder.fill_struct(empty, ir::TypeIdxRange{}, ir::TypeIdxRange{});
  ir::TypeSeq payload;
  payload.push(unit_payload ? builder.primitive(ir::TypeTag::Void) : empty);
  const ir::EnumVariantTypeIdx variant =
      builder.enum_variant(str::INVALID_STRING_POOL_ID, payload.finish());
  const ir::TypeIdx enum_ty = builder.enum_type(
      str::INVALID_STRING_POOL_ID, ir::EnumVariantTypeIdxRange{variant, 1},
      ir::TypeIdxRange{});
  const ir::TypeIdx i32 = builder.primitive(ir::TypeTag::I32);
  const ir::OperandIdx one = builder.operand(ir::Operand::from_immutable(
      builder.immutable({.type = i32, .data = {.i32_value = 1}}), i32));

  const ir::RegisterIdx addr(0);
  const ir::InstructionIdx alloc =
      emit(builder, ir::Opcode::Alloca, addr, {one});
  emit(builder, ir::Opcode::Ret, ir::RegisterIdx::invalid(),
       {builder.operand(ir::Operand::from_register(addr, enum_ty))});
  builder.reg({.type = enum_ty, .def_idx = alloc});
  const ir::BlockIdx entry =
      builder.block({.instrs = {alloc, 2}, .block_params = {}});
  builder.function({.meta = {.return_type = enum_ty,
                             .param_types = {},
                             .name = strings.intern("zst_enum"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Free,
                             .generics = ir::TypeIdxRange{}},
                    .blocks = {entry, 1}});
  return std::move(builder).build().unwrap().unwrap();
}

TEST_CASE("IR interpreter rebuilds a zero-sized enum payload") {
  ir::SymbolTable strings;
  const ir::Storage storage = zst_enum_storage(strings, false);
  u64 quota = comp::COMP_BRANCH_QUOTA;
  u32 depth = 0;
  base::Result<comp::CompVal, comp::IrRunError> result =
      comp::interpret_function(storage, strings, ir::PointerWidth::W64,
                               ir::FunctionIdx(0),
                               std::span<const comp::CompVal>{}, quota, depth);
  CHECK(result.is_ok());
  if (result.is_err()) {
    INFO("interpreter refused the enum: ", std::move(result).unwrap_err().what);
    return;
  }
  const comp::CompValue& value = result.value().value;
  CHECK(value.tag == comp::CompValue::Tag::Enum);
  CHECK(value.variant == 0);
  if (value.fields.size() != 1) {
    return;
  }
  CHECK(value.fields[0].tag == comp::CompValue::Tag::Struct);
  CHECK(value.fields[0].fields.empty());
}

TEST_CASE("IR interpreter spells a unit payload as an empty tuple") {
  ir::SymbolTable strings;
  const ir::Storage storage = zst_enum_storage(strings, true);
  u64 quota = comp::COMP_BRANCH_QUOTA;
  u32 depth = 0;
  base::Result<comp::CompVal, comp::IrRunError> result =
      comp::interpret_function(storage, strings, ir::PointerWidth::W64,
                               ir::FunctionIdx(0),
                               std::span<const comp::CompVal>{}, quota, depth);
  CHECK(result.is_ok());
  if (result.is_err()) {
    return;
  }
  const comp::CompValue& value = result.value().value;
  CHECK(value.tag == comp::CompValue::Tag::Enum);
  if (value.fields.size() != 1) {
    return;
  }
  CHECK(value.fields[0].tag == comp::CompValue::Tag::Tuple);
  CHECK(value.fields[0].fields.empty());
}

TEST_CASE("IR interpreter slices a pooled string at runtime indexes") {
  ir::SymbolTable strings;
  const str::StringPoolId text = strings.intern("abcd");
  CHECK(text != str::INVALID_STRING_POOL_ID);
  if (text == str::INVALID_STRING_POOL_ID) {
    return;
  }
  ir::StorageBuilder builder;
  const ir::TypeIdx str_ty = builder.primitive(ir::TypeTag::Str);
  const ir::TypeIdx usize = builder.primitive(ir::TypeTag::Usize);
  const auto imm = [&](u64 value) {
    return builder.operand(ir::Operand::from_immutable(
        builder.immutable({.type = usize, .data = {.u64_value = value}}),
        usize));
  };
  const ir::OperandIdx zero = imm(0);

  const ir::RegisterIdx source(0);
  const ir::InstructionIdx make =
      emit(builder, ir::Opcode::CompValue, source, {zero});
  builder.reg({.type = str_ty, .def_idx = make});
  ir::OperandSeq slice_ops;
  slice_ops.push(builder.operand(ir::Operand::from_register(source, str_ty)));
  slice_ops.push(builder.operand(ir::Operand::from_immutable(
      builder.immutable({.type = usize, .data = {.u64_value = 1}}), usize)));
  slice_ops.push(builder.operand(ir::Operand::from_immutable(
      builder.immutable({.type = usize, .data = {.u64_value = 3}}), usize)));
  const ir::RegisterIdx result(1);
  const ir::InstructionIdx slice =
      builder.instr({.op = ir::Opcode::CompStrSlice,
                     .flags = {},
                     .dst = result,
                     .measure = ir::TypeIdx::invalid(),
                     .operands = slice_ops.finish()});
  builder.reg({.type = str_ty, .def_idx = slice});
  emit(builder, ir::Opcode::Ret, ir::RegisterIdx::invalid(),
       {builder.operand(ir::Operand::from_register(result, str_ty))});
  const ir::BlockIdx entry =
      builder.block({.instrs = {make, 3}, .block_params = {}});
  builder.function({.meta = {.return_type = str_ty,
                             .param_types = {},
                             .name = strings.intern("slice_pooled"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Free,
                             .generics = ir::TypeIdxRange{}},
                    .blocks = {entry, 1}});
  // Semantic markers never reach a published body, so this hand-built
  // storage skips verification the way the synthetic function does.
  const ir::Storage storage(std::move(builder).take_state());

  comp::CompVal value;
  value.type = str_ty;
  value.value.tag = comp::CompValue::Tag::Str;
  value.value.str_id = text;
  std::array<comp::CompVal, 1> values{value};
  u64 quota = comp::COMP_BRANCH_QUOTA;
  u32 depth = 0;
  base::Result<comp::CompVal, comp::IrRunError> outcome =
      comp::interpret_function(storage, strings, ir::PointerWidth::W64,
                               ir::FunctionIdx(0), {}, quota, depth, values);
  if (outcome.is_err()) {
    INFO("slice refused: ", std::move(outcome).unwrap_err().what);
    CHECK(false);
    return;
  }
  CHECK(comp::string_bytes(outcome.value().value, strings) == "bc");
}

TEST_CASE("IR interpreter copies bytes a touching range already wrote") {
  ir::SymbolTable strings;
  const ir::Storage storage = touching_copy_storage(strings);
  u64 quota = comp::COMP_BRANCH_QUOTA;
  u32 depth = 0;
  base::Result<comp::CompVal, comp::IrRunError> result =
      comp::interpret_function(storage, strings, ir::PointerWidth::W64,
                               ir::FunctionIdx(0),
                               std::span<const comp::CompVal>{}, quota, depth);
  CHECK(result.is_ok());
  if (result.is_err()) {
    INFO("interpreter refused the copy: ", std::move(result).unwrap_err().what);
    return;
  }
  check_int_value(storage, result.value(), 0x42);
}

// The comp evaluator's new paths are value-observable here: a mutable
// receiver written back across calls, ordinary callees bound from a comp
// context, and a field read whose type comes from the value.
TEST_CASE("Comp evaluator writes a mutable receiver back across calls") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "enum Maybe<T> {\n"
                     "  Some(T),\n"
                     "  None,\n"
                     "}\n"
                     "spec Cur<T> {\n"
                     "  fn next(mut self: &mut Self) -> Maybe<T>;\n"
                     "}\n"
                     "struct Counter {\n"
                     "  pos: i32,\n"
                     "  end: i32,\n"
                     "}\n"
                     "impl Cur<i32> for Counter {\n"
                     "  fn next(mut self: &mut Self) -> Maybe<i32> {\n"
                     "    if self.pos >= self.end {\n"
                     "      ret Maybe::None\n"
                     "    }\n"
                     "    v := self.pos\n"
                     "    self.pos += 1\n"
                     "    ret Maybe::Some(v)\n"
                     "  }\n"
                     "}\n"
                     "const V: i32 := comp {\n"
                     "  mut c := Counter { pos: 0, end: 5 }\n"
                     "  mut s := 0\n"
                     "  loop {\n"
                     "    match c.next() {\n"
                     "      Maybe::Some(v) => { s += v },\n"
                     "      Maybe::None => break,\n"
                     "    }\n"
                     "  }\n"
                     "  s\n"
                     "}\n"
                     "fn main() {\n"
                     "  _ := V\n"
                     "}\n",
                     {"V"}, scenario);
  CHECK(built);
  if (!built || scenario.storage == nullptr || scenario.asts.size() != 1) {
    return;
  }
  check_int_value(*scenario.storage, scenario.asts[0], 10);
}

TEST_CASE("Comp evaluator binds an ordinary callee's comp-known argument") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "fn double(x: i32) -> i32 {\n"
                                    "  ret x + x\n"
                                    "}\n"
                                    "const V: i32 := double(21)\n"
                                    "fn main() {\n"
                                    "  _ := V\n"
                                    "}\n",
                                    {"V"}, scenario);
  CHECK(built);
  if (!built || scenario.storage == nullptr || scenario.asts.size() != 1) {
    return;
  }
  check_int_value(*scenario.storage, scenario.asts[0], 42);
}

TEST_CASE("Comp evaluator reads a field with the value's type") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "struct Boxed {\n"
                                    "  n: i32,\n"
                                    "}\n"
                                    "fn get(b: Boxed) -> i32 {\n"
                                    "  ret b.n\n"
                                    "}\n"
                                    "const V: i32 := get(Boxed { n: 7 })\n"
                                    "fn main() {\n"
                                    "  _ := V\n"
                                    "}\n",
                                    {"V"}, scenario);
  CHECK(built);
  if (!built || scenario.storage == nullptr || scenario.asts.size() != 1) {
    return;
  }
  check_int_value(*scenario.storage, scenario.asts[0], 7);
}

TEST_CASE("Const IR path carries aggregates, strings and comp params") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "struct Point { x: i32, y: i32 }\n"
                     "comp fn twice(x: i32) -> i32 { ret x + x }\n"
                     "const P: Point := Point { x: 3, y: 4 }\n"
                     "const A: [i32; 2] := [twice(5), 7]\n"
                     "const S: str := \"abc\"\n"
                     "fn main() { _ := P; _ := A; _ := S }\n",
                     {"P", "A", "S"}, scenario);
  CHECK(built);
  if (!built || scenario.storage == nullptr || scenario.asts.size() != 3) {
    return;
  }
  CHECK(scenario.asts[0].value.tag == comp::CompValue::Tag::Struct);
  CHECK(scenario.asts[1].value.tag == comp::CompValue::Tag::Array);
  CHECK(scenario.asts[2].value.tag == comp::CompValue::Tag::Str);
  if (scenario.asts[0].value.tag == comp::CompValue::Tag::Struct &&
      scenario.asts[0].value.fields.size() == 2) {
    CHECK(scenario.asts[0].value.fields[0].tag == comp::CompValue::Tag::Int);
    CHECK(scenario.asts[0].value.fields[0].int_value == 3);
  }
  if (scenario.asts[1].value.tag == comp::CompValue::Tag::Array &&
      scenario.asts[1].value.fields.size() == 2) {
    CHECK(scenario.asts[1].value.fields[0].tag == comp::CompValue::Tag::Int);
    CHECK(scenario.asts[1].value.fields[0].int_value == 10);
  }
  CHECK(comp::string_bytes(scenario.asts[2].value, scenario.fixture.strings) ==
        "abc");
}

struct ItemOutcome {
  bool ok = false;
  analyzer::CompEval::EvalFailure failure;
  comp::CompVal value;
};

// One evaluator for several const items: each call must clear the
// previous failure and reset its budget instead of reusing it.
std::vector<ItemOutcome> evaluate_items_with_one_evaluator(
    Fixture& f,
    analyzer::CheckedPackage& checked,
    std::initializer_list<std::string_view> names) {
  std::vector<ItemOutcome> out;
  ir::StorageBuilder builder(std::move(checked.types).unwrap().take_state());
  analyzer::CompEval evaluator(
      analyzer::CompInputs{checked.tree, f.strings, checked.modules,
                           checked.generic_insts, checked.type_origins,
                           checked.fn_insts},
      f.ast, builder, ir::PointerWidth::W64);
  for (std::string_view name : names) {
    const ast::ExprIdx init = find_const_init(f.ast, name);
    analyzer::CompEval::EvalResult result =
        evaluator.evaluate_item(0, init, analyzer::NO_INST);
    ItemOutcome outcome;
    outcome.ok = result.is_ok();
    if (outcome.ok) {
      outcome.value = std::move(result).unwrap();
    } else {
      outcome.failure = std::move(result).unwrap_err();
    }
    out.push_back(std::move(outcome));
  }
  return out;
}

TEST_CASE("Comp evaluation reads isize as a signed width") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "comp fn neg_lt(a: isize) -> bool {\n"
                                    "  ret a < 0isize\n"
                                    "}\n"
                                    "comp fn add_one(a: isize) -> isize {\n"
                                    "  ret a + 1isize\n"
                                    "}\n"
                                    "const LT: bool := neg_lt(-1isize)\n"
                                    "const SUM: isize := add_one(-1isize)\n"
                                    "const DIRECT: isize := -1isize + 1isize\n"
                                    "fn main() {}\n",
                                    {"LT", "SUM", "DIRECT"}, scenario);
  CHECK(built);
  if (!built || scenario.asts.size() != 3) {
    return;
  }
  CHECK(scenario.asts[0].value.tag == comp::CompValue::Tag::Bool);
  CHECK(scenario.asts[0].value.bool_value);
  check_int_value(*scenario.storage, scenario.asts[1], 0);
  check_int_value(*scenario.storage, scenario.asts[2], 0);
}

TEST_CASE("Const IR reads narrow immutables at their own width") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(
      dir,
      "const T: (bool, i8) := comp { (1 < 2, -84i8) }\n"
      "const A: [i8; 2] := comp { [-84i8, 1i8] }\n"
      "const M: i8 := comp { match -84i8 { -84 => 7i8, _ => 0i8 } }\n"
      "const P: i8 := comp { 2i8 ** 3i8 }\n"
      "fn main() {}\n",
      {"T", "A", "M", "P"}, scenario);
  CHECK(built);
  if (!built || scenario.asts.size() != 4) {
    return;
  }
  CHECK(scenario.asts[0].value.tag == comp::CompValue::Tag::Tuple);
  CHECK(scenario.asts[0].value.fields.size() == 2);
  if (scenario.asts[0].value.fields.size() == 2) {
    CHECK(scenario.asts[0].value.fields[0].tag == comp::CompValue::Tag::Bool);
    CHECK(scenario.asts[0].value.fields[0].bool_value);
    CHECK(scenario.asts[0].value.fields[1].int_value == 0xAC);
  }
  CHECK(scenario.asts[1].value.tag == comp::CompValue::Tag::Array);
  CHECK(scenario.asts[1].value.fields.size() == 2);
  if (scenario.asts[1].value.fields.size() == 2) {
    CHECK(scenario.asts[1].value.fields[0].int_value == 0xAC);
    CHECK(scenario.asts[1].value.fields[1].int_value == 1);
  }
  check_int_value(*scenario.storage, scenario.asts[2], 7);
  check_int_value(*scenario.storage, scenario.asts[3], 8);
}

TEST_CASE("One evaluator clears its failure between const items") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "const BAD1: i32 := comp { 1 / 0 }\n"
                   "const BAD2: i32 := comp { [10, 20, 30][9] }\n"
                   "const OK: i32 := comp { 1 + 2 }\n"
                   "fn main() {}\n"}});
  Fixture fixture;
  CheckCase checked = check_case(dir, "main.al", {"main.al"}, fixture);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }

  const std::vector<ItemOutcome> items = evaluate_items_with_one_evaluator(
      fixture, *checked.checked, {"BAD1", "BAD2", "OK"});
  CHECK(items.size() == 3);
  if (items.size() != 3) {
    return;
  }
  CHECK(!items[0].ok);
  CHECK(items[0].failure.kind == analyzer::CompEval::Failure::DivZero);
  CHECK(items[0].failure.what.find("zero") != std::string::npos);
  CHECK(!items[1].ok);
  CHECK(items[1].failure.kind == analyzer::CompEval::Failure::OutOfBounds);
  CHECK(items[1].failure.what.find("bounds") != std::string::npos);
  CHECK(items[2].ok);
  CHECK(items[2].value.value.tag == comp::CompValue::Tag::Int);
  CHECK(items[2].value.value.int_value == 3);
}

TEST_CASE("Lowering reads a const from the callee's module") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "use self::shapes::scale;\n"
                   "fn main() -> i32 { ret comp { scale(21) } }\n"},
                  {"shapes.al",
                   "pub const K: i32 := 4\n"
                   "pub comp fn scale(x: i32) -> i32 { ret x * K }\n"}});
  Fixture fixture;
  CheckCase checked =
      check_case(dir, "main.al", {"main.al", "shapes.al"}, fixture);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }
  LowerCase lowered = lower_checked_case(std::move(*checked.checked), fixture);
  CHECK(lowered.lowered.has_value());
  if (!lowered.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *lowered.lowered->storage;
  const ir::FunctionIdx main = find_function(storage, fixture.strings, "main");
  CHECK(main.is_valid());
  if (!main.is_valid()) {
    return;
  }
  const RunResult run =
      run_function(fixture, storage, main, {}, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (!run.ok) {
    return;
  }
  check_int_value(storage, run.value, 84);
}

TEST_CASE("Comp evaluation follows a two-hop cross-module call") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "use self::shapes::outer;\n"
                   "fn main() -> i32 { ret comp { outer(5) } }\n"},
                  {"shapes.al",
                   "use package::geometry::inner;\n"
                   "pub comp fn outer(x: i32) -> i32 { ret inner(x) + 1 }\n"},
                  {"geometry.al",
                   "pub comp fn inner(x: i32) -> i32 { ret x * 2 }\n"}});
  Fixture fixture;
  CheckCase checked = check_case(
      dir, "main.al", {"main.al", "shapes.al", "geometry.al"}, fixture);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }
  LowerCase lowered = lower_checked_case(std::move(*checked.checked), fixture);
  CHECK(lowered.lowered.has_value());
  if (!lowered.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *lowered.lowered->storage;
  const ir::FunctionIdx main = find_function(storage, fixture.strings, "main");
  CHECK(main.is_valid());
  if (!main.is_valid()) {
    return;
  }
  const RunResult run =
      run_function(fixture, storage, main, {}, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (!run.ok) {
    return;
  }
  check_int_value(storage, run.value, 11);
}

TEST_CASE("Comp evaluation compounds a reassign into a semantic field") {
  VirtualDir dir;
  Scenario scenario;
  const bool built = build_scenario(dir,
                                    "struct S { a: i32, b: i32 }\n"
                                    "const V: i32 := comp {\n"
                                    "  mut s := S { a: 10, b: 3 }\n"
                                    "  s.a -= 2\n"
                                    "  s.b |= 4\n"
                                    "  s.a * s.b\n"
                                    "}\n"
                                    "fn main() {}\n",
                                    {"V"}, scenario);
  CHECK(built);
  if (!built || scenario.asts.size() != 1) {
    return;
  }
  check_int_value(*scenario.storage, scenario.asts[0], 56);
}

namespace {

// One binary opcode over two compile-time constants of an explicit
// width, so the interpreter's width rules can be read without a source
// program that would fold the operation before it reaches IR.
ir::Storage binary_const_ir(ir::SymbolTable& strings,
                            ir::Opcode op,
                            ir::TypeTag tag,
                            u64 left,
                            u64 right) {
  ir::StorageBuilder builder;
  const ir::TypeIdx type = ir::primitive_idx(tag);
  const ir::ImmutableIdx lhs = builder.immutable(
      {.type = type, .data = {.u64_value = left & comp::mask(tag)}});
  const ir::ImmutableIdx rhs = builder.immutable(
      {.type = type, .data = {.u64_value = right & comp::mask(tag)}});
  ir::OperandSeq operands;
  operands.push(builder.operand(ir::Operand::from_immutable(lhs, type)));
  operands.push(builder.operand(ir::Operand::from_immutable(rhs, type)));
  const ir::InstructionIdx binary =
      builder.instr({.op = op,
                     .flags = {},
                     .dst = ir::RegisterIdx(0),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = operands.finish()});
  builder.reg({.type = type, .def_idx = binary});
  const ir::OperandIdx result =
      builder.operand(ir::Operand::from_register(ir::RegisterIdx(0), type));
  const ir::InstructionIdx ret =
      builder.instr({.op = ir::Opcode::Ret,
                     .flags = {},
                     .dst = ir::RegisterIdx::invalid(),
                     .measure = ir::TypeIdx::invalid(),
                     .operands = {result, 1}});
  ir::InstrSeq instrs;
  instrs.push(binary);
  instrs.push(ret);
  const ir::BlockIdx block =
      builder.block({.instrs = instrs.finish(), .block_params = {}});
  builder.function({.meta = {.return_type = type,
                             .param_types = {},
                             .name = strings.intern("binary"),
                             .path = str::EMPTY_STRING_ID,
                             .kind = ir::SymbolKind::Foreign,
                             .generics = ir::TypeIdxRange{}},
                    .blocks = {block, 1}});
  return ir::Storage(std::move(builder).take_state());
}

RunResult run_binary(Fixture& f,
                     ir::Opcode op,
                     ir::TypeTag tag,
                     u64 left,
                     u64 right) {
  const ir::Storage storage = binary_const_ir(f.strings, op, tag, left, right);
  return run_function(f, storage, ir::FunctionIdx(0), {},
                      comp::COMP_BRANCH_QUOTA, 0);
}

}  // namespace

TEST_CASE("IR interpreter checks overflow at each operand width") {
  Fixture f;
  const RunResult add_i8 =
      run_binary(f, ir::Opcode::IntAdd, ir::TypeTag::I8, 127, 1);
  CHECK(!add_i8.ok);
  CHECK(add_i8.error.kind == comp::IrRunError::Kind::Overflow);

  const RunResult sub_i8 =
      run_binary(f, ir::Opcode::IntSub, ir::TypeTag::I8, 0x80, 1);
  CHECK(!sub_i8.ok);
  CHECK(sub_i8.error.kind == comp::IrRunError::Kind::Overflow);

  const RunResult mul_u8 =
      run_binary(f, ir::Opcode::IntMul, ir::TypeTag::U8, 16, 16);
  CHECK(!mul_u8.ok);
  CHECK(mul_u8.error.kind == comp::IrRunError::Kind::Overflow);

  const RunResult div_min =
      run_binary(f, ir::Opcode::IntDiv, ir::TypeTag::I64,
                 static_cast<u64>(1) << 63, static_cast<u64>(-1));
  CHECK(div_min.ok);
  if (div_min.ok) {
    CHECK(div_min.value.value.int_value == (static_cast<u64>(1) << 63));
  }
}

TEST_CASE("IR interpreter masks shift amounts and reverses the width") {
  Fixture f;
  const RunResult shl =
      run_binary(f, ir::Opcode::ShiftLeft, ir::TypeTag::U8, 0x81, 8);
  CHECK(shl.ok);
  if (shl.ok) {
    CHECK(shl.value.value.int_value == 0x81);
  }

  const RunResult shr =
      run_binary(f, ir::Opcode::LogicalShiftRight, ir::TypeTag::U8, 0x81, 9);
  CHECK(shr.ok);
  if (shr.ok) {
    CHECK(shr.value.value.int_value == 0x40);
  }

  const RunResult ashr =
      run_binary(f, ir::Opcode::ArithmeticShiftRight, ir::TypeTag::I8, 0x80, 1);
  CHECK(ashr.ok);
  if (ashr.ok) {
    CHECK(ashr.value.value.int_value == 0xC0);
  }
}

TEST_CASE("IR interpreter refuses unsupported opcodes with declared wording") {
  Fixture f;
  const RunResult drop =
      run_binary(f, ir::Opcode::ParametricDrop, ir::TypeTag::I32, 0, 0);
  CHECK(!drop.ok);
  CHECK(drop.error.kind == comp::IrRunError::Kind::Unsupported);
  CHECK(comp::declared_refusal(drop.error.what));

  const std::span<const std::string_view> refusals =
      comp::unsupported_refusals();
  CHECK(!refusals.empty());
  for (std::string_view what : refusals) {
    CHECK(comp::declared_refusal(what));
  }
  CHECK(!comp::declared_refusal("not a comp refusal"));
}

TEST_CASE("Comp evaluation matches an or-pattern on a semantic enum") {
  VirtualDir dir;
  Scenario scenario;
  const bool built =
      build_scenario(dir,
                     "enum E { A(i32), B(i32) }\n"
                     "const O: i32 := comp {\n"
                     "  match E::A(3) { E::A(v) | E::B(v) => v }\n"
                     "}\n"
                     "fn main() {}\n",
                     {"O"}, scenario);
  CHECK(built);
  if (!built || scenario.asts.size() != 1) {
    return;
  }
  check_int_value(*scenario.storage, scenario.asts[0], 3);
}

namespace {

usize count_functions_named(const ir::Storage& storage,
                            const ir::SymbolTable& strings,
                            std::string_view name) {
  usize count = 0;
  for (ir::FunctionIdx idx(0); idx.idx < storage.functions().size(); ++idx) {
    if (strings.get(storage.functions()[idx].meta.name) == name) {
      ++count;
    }
  }
  return count;
}

}  // namespace

TEST_CASE("Lowering materializes compile-time aggregates into runtime IR") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "struct P { x: i32, y: i32 }\n"
                   "enum E { A(i32), B }\n"
                   "fn main() -> i32 {\n"
                   "  p := comp { P { x: 3, y: 4 } }\n"
                   "  a := comp { [10i32, 20i32] }\n"
                   "  e := comp { E::A(7) }\n"
                   "  chosen := match e { E::A(v) => v, E::B => 0 }\n"
                   "  ret p.x + a[1] + chosen\n"
                   "}\n"}});
  Fixture f;
  CheckCase checked = check_case(dir, "main.al", {"main.al"}, f);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }
  LowerCase lowered = lower_checked_case(std::move(*checked.checked), f);
  CHECK(lowered.lowered.has_value());
  if (!lowered.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *lowered.lowered->storage;
  const ir::FunctionIdx main = find_function(storage, f.strings, "main");
  CHECK(main.is_valid());
  if (!main.is_valid()) {
    return;
  }
  const RunResult run =
      run_function(f, storage, main, {}, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (run.ok) {
    check_int_value(storage, run.value, 30);
  }
}

TEST_CASE("Lowering specializes a function for each comp argument value") {
  VirtualDir dir;
  write_all(dir, {{"main.al",
                   "struct P { x: i32 }\n"
                   "fn pick(comp p: P) -> i32 { ret p.x }\n"
                   "fn same(comp s: str) -> i32 { ret 0 }\n"
                   "fn main() -> i32 {\n"
                   "  a := pick(P { x: 1 })\n"
                   "  b := pick(P { x: 2 })\n"
                   "  c := same(\"abc\")\n"
                   "  d := same(\"xyz\")\n"
                   "  ret a + b + c - d\n"
                   "}\n"}});
  Fixture f;
  CheckCase checked = check_case(dir, "main.al", {"main.al"}, f);
  CHECK(checked.ok);
  CHECK(checked.checked.has_value());
  if (!checked.ok || !checked.checked.has_value()) {
    return;
  }
  LowerCase lowered = lower_checked_case(std::move(*checked.checked), f);
  CHECK(lowered.lowered.has_value());
  if (!lowered.lowered.has_value()) {
    return;
  }
  const ir::Storage& storage = *lowered.lowered->storage;
  CHECK(count_functions_named(storage, f.strings, "pick") == 2);
  CHECK(count_functions_named(storage, f.strings, "same") == 2);
  const ir::FunctionIdx main = find_function(storage, f.strings, "main");
  CHECK(main.is_valid());
  if (!main.is_valid()) {
    return;
  }
  const RunResult run =
      run_function(f, storage, main, {}, comp::COMP_BRANCH_QUOTA, 0);
  CHECK(run.ok);
  if (run.ok) {
    check_int_value(storage, run.value, 3);
  }
}

}  // namespace lowering
