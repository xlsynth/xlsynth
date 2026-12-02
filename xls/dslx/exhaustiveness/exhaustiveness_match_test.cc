// Copyright 2025 The XLS Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/common/status/matchers.h"
#include "xls/dslx/create_import_data.h"
#include "xls/dslx/exhaustiveness/match_exhaustiveness_checker.h"
#include "xls/dslx/frontend/ast.h"
#include "xls/dslx/frontend/module.h"
#include "xls/dslx/import_data.h"
#include "xls/dslx/interp_value.h"
#include "xls/dslx/interp_value_utils.h"
#include "xls/dslx/parse_and_typecheck.h"
#include "xls/dslx/type_system/type.h"
#include "xls/dslx/type_system/type_info.h"
#include "xls/dslx/virtualizable_file_system.h"
#include "xls/dslx/warning_collector.h"
#include "xls/dslx/warning_kind.h"

namespace xls::dslx {
namespace {

using ::absl_testing::StatusIs;
using ::testing::HasSubstr;

std::vector<PatternTree> GetPatterns(const Match& match) {
  std::vector<PatternTree> patterns;
  for (const MatchArm* arm : match.arms()) {
    for (const PatternTree& pattern : arm->patterns()) {
      patterns.push_back(pattern);
    }
  }
  return patterns;
}

void CheckExhaustiveStartingAtPattern(
    std::string_view program,
    std::optional<int64_t> first_exhaustive_pattern = std::nullopt) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(program, "test.x", "test", &import_data));
  std::optional<Function*> func = tm.module->GetFunction("main");
  ASSERT_TRUE(func.has_value());
  StatementBlock* body = func.value()->body();
  const Statement& statement = *body->statements().back();
  Match* match = dynamic_cast<Match*>(std::get<Expr*>(statement.wrapped()));
  ASSERT_TRUE(match != nullptr);

  std::optional<Type*> matched_type = tm.type_info->GetItem(match->matched());
  ASSERT_TRUE(matched_type.has_value());
  ASSERT_NE(matched_type.value(), nullptr);

  MatchExhaustivenessChecker checker(match->matched()->span(), *tm.type_info,
                                     *matched_type.value());

  std::vector<PatternTree> patterns = GetPatterns(*match);
  const int64_t first_exhaustive_index =
      first_exhaustive_pattern.value_or(patterns.size() - 1);
  for (int64_t i = 0; i < patterns.size(); ++i) {
    checker.AddPattern(patterns[i]);
    bool now_exhaustive = checker.IsExhaustive();
    bool expect_now_exhaustive = i >= first_exhaustive_index;
    EXPECT_EQ(now_exhaustive, expect_now_exhaustive)
        << "Expected match to be "
        << (expect_now_exhaustive ? "exhaustive" : "non-exhaustive")
        << " after adding pattern `" << PatternToString(patterns[i]) << "`";
  }
}

void CheckExhaustiveOnlyAfterLastPattern(std::string_view program) {
  CheckExhaustiveStartingAtPattern(program);
}

void CheckExhaustiveBeforeAnyPattern(std::string_view program) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(program, "test.x", "test", &import_data));
  std::optional<Function*> func = tm.module->GetFunction("main");
  ASSERT_TRUE(func.has_value());
  StatementBlock* body = func.value()->body();
  const Statement& statement = *body->statements().back();
  Match* match = dynamic_cast<Match*>(std::get<Expr*>(statement.wrapped()));
  ASSERT_TRUE(match != nullptr);

  std::optional<Type*> matched_type = tm.type_info->GetItem(match->matched());
  ASSERT_TRUE(matched_type.has_value());
  ASSERT_NE(matched_type.value(), nullptr);

  MatchExhaustivenessChecker checker(match->matched()->span(), *tm.type_info,
                                     *matched_type.value());
  EXPECT_TRUE(checker.IsExhaustive());

  for (const PatternTree& pattern : GetPatterns(*match)) {
    checker.AddPattern(pattern);
    EXPECT_TRUE(checker.IsExhaustive())
        << "Expected match to stay exhaustive after adding pattern `"
        << PatternToString(pattern) << "`";
  }
}

void CheckNonExhaustive(std::string_view program) {
  ImportData import_data = CreateImportDataForTest();
  absl::StatusOr<TypecheckedModule> tm =
      ParseAndTypecheck(program, "test.x", "test", &import_data);
  EXPECT_THAT(tm.status(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Match patterns are not exhaustive")));
}

void CheckExhaustiveWithRedundantPattern(std::string_view program) {
  WarningKindSet warnings =
      DisableWarning(kAllWarningsSet, WarningKind::kUnusedDefinition);
  ImportData import_data = CreateImportDataForTest(nullptr, warnings);
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(program, "test.x", "test", &import_data));
  absl::Span<const WarningCollector::Entry> collected_warnings =
      tm.warnings.warnings();
  ASSERT_FALSE(collected_warnings.empty());
  for (const WarningCollector::Entry& warning : collected_warnings) {
    EXPECT_THAT(warning.message,
                HasSubstr("Match is already exhaustive before this pattern"));
  }
}

TEST(ExhaustivenessMatchTest, MatchBoolTrueFalse) {
  constexpr std::string_view kMatch = R"(fn main(x: bool) -> u32 {
    match x {
        false => u32:42,
        true => u32:64,
    }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchBoolJustTrue) {
  constexpr std::string_view kMatch = R"(fn main(x: bool) -> u32 {
    match x {
        true => u32:42,
        _ => u32:64,
    }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchOneHotsInTuple) {
  constexpr std::string_view kMatch = R"(fn main(t: (bool, bool, bool)) -> u32 {
    match t {
        (true, _, _) => u32:42,
        (_, true, _) => u32:64,
        (_, _, true) => u32:86,
        _ => u32:0,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, SammpleFromStdlib) {
  constexpr std::string_view kMatch = R"(fn main(x: u32, y: u32) -> u32 {
    match (x[-1:], y[-1:]) {
        (u1:1, u1:1) => u32:42,
        (u1:1, u1:0) => u32:64,
        _ => u32:0,
    }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchRestOfTuple) {
  constexpr std::string_view kMatch = R"(fn main(t: (bool, bool, bool)) -> u32 {
    match t {
        (true, ..) => u32:42,
        (_, true, ..) => u32:64,
        (.., true) => u32:128,
        (false, false, false) => u32:0,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchNestedTuple) {
  // Test a nested tuple match pattern.
  constexpr std::string_view kMatch =
      R"(fn main(x: (bool, (bool, bool))) -> u32 {
    match x {
      (true, (true, _)) => u32:1,
      (false, (_, true)) => u32:2,
      (_, (_, _)) => u32:0,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, RuntimeNamesDoNotProveCoverage) {
  CheckExhaustiveOnlyAfterLastPattern(R"(fn main(x: u2, y: u2, z: u2) -> u32 {
    match x {
      y => u32:1,
      z => u32:2,
      _ => u32:0,
    }
  })");
  CheckNonExhaustive(R"(fn main(x: u2, y: u2) -> u32 {
    match x { y => u32:1 }
  })");
}

TEST(ExhaustivenessMatchTest, NestedRuntimeNamesDoNotProveCoverage) {
  CheckExhaustiveOnlyAfterLastPattern(R"(
  fn main(x: (u2, (u2, u2)), y: u2, z: u2) -> u32 {
    match x {
      (u2:0, (y, _)) => u32:1,
      (u2:0, (z, _)) => u32:2,
      _ => u32:0,
    }
  })");
}

TEST(ExhaustivenessMatchTest, SumPayloadRuntimeNamesDoNotProveCoverage) {
  CheckExhaustiveOnlyAfterLastPattern(R"(#![feature(type_inference_v2)]
  enum Message { Empty, Data(u2, u2) }
  fn main(x: Message, y: u2, z: u2) -> u32 {
    match x {
      Message::Data(y, _) => u32:1,
      Message::Data(z, _) => u32:2,
      _ => u32:0,
    }
  })");
}

TEST(ExhaustivenessMatchTest, SumStructPayloadRuntimeNamesDoNotProveCoverage) {
  CheckExhaustiveOnlyAfterLastPattern(R"(#![feature(type_inference_v2)]
  enum Message { Empty, Data { value: u2, flag: u2 } }
  fn main(x: Message, y: u2, z: u2) -> u32 {
    match x {
      Message::Data { value: y, flag: _ } => u32:1,
      Message::Data { value: z, flag: _ } => u32:2,
      _ => u32:0,
    }
  })");
}

TEST(ExhaustivenessMatchTest, RepeatedNamedFieldDoesNotCoverUnequalPairs) {
  CheckNonExhaustive(R"(
enum Pair { Fields { left: bool, right: bool } }
fn main(x: Pair) -> bool {
  match x { Pair::Fields { right, left: right } => true }
}
)");
}

TEST(ExhaustivenessMatchTest, MatchRedundantPatternIsRejected) {
  // A pattern fully covered before the match is exhaustive is unreachable.
  constexpr std::string_view kMatch = R"(fn main(t: (bool, bool)) -> u32 {
    match t {
      (true, _) => u32:1,
      (true, false) => u32:2,
      _ => u32:0,
    }
  })";
  ImportData import_data = CreateImportDataForTest();
  EXPECT_THAT(
      ParseAndTypecheck(kMatch, "test.x", "test", &import_data).status(),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("fully covered by previous patterns")));
}

TEST(ExhaustivenessMatchTest, CheckerOwnsCopiedPatternWrappers) {
  constexpr std::string_view kMatch = R"(fn main(value: bool) -> u32 {
    match value {
      false => u32:0,
      true => u32:1,
    }
  })";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(
      TypecheckedModule tm,
      ParseAndTypecheck(kMatch, "test.x", "test", &import_data));
  std::optional<Function*> function = tm.module->GetFunction("main");
  ASSERT_TRUE(function.has_value());
  const Statement& statement = *(*function)->body()->statements().back();
  auto* match = dynamic_cast<Match*>(std::get<Expr*>(statement.wrapped()));
  ASSERT_NE(match, nullptr);
  std::optional<Type*> matched_type = tm.type_info->GetItem(match->matched());
  ASSERT_TRUE(matched_type.has_value());

  MatchExhaustivenessChecker checker(match->matched()->span(), *tm.type_info,
                                     **matched_type);
  PatternTree caller_owned_pattern = match->arms()[0]->patterns()[0];
  checker.AddPattern(caller_owned_pattern);
  caller_owned_pattern = match->arms()[1]->patterns()[0];

  MatchExhaustivenessChecker::PatternAddResult duplicate =
      checker.AddPattern(match->arms()[0]->patterns()[0]);
  ASSERT_NE(duplicate.overlap(), nullptr);
  EXPECT_EQ(duplicate.overlap()->kind,
            MatchPatternOverlapKind::kExactDuplicate);
}

TEST(ExhaustivenessMatchTest, RuntimeNameRefsDoNotProveStaticCoverage) {
  constexpr std::string_view kMatch = R"(
fn main(value: u8, first: u8, second: u8) -> u8 {
  match value {
    first => u8:1,
    second => u8:2,
    _ => u8:0,
  }
}
)";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, RuntimeNameRefsInTuplesDoNotProveStaticCoverage) {
  constexpr std::string_view kMatch = R"(
fn main(value: (u8, bool), first: u8, second: u8) -> u8 {
  match value {
    (first, true) => u8:1,
    (second, true) => u8:2,
    _ => u8:0,
  }
}
)";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     RuntimeNameRefsInSumPayloadsDoNotProveStaticCoverage) {
  constexpr std::string_view kMatch = R"(
enum Option {
  None,
  Some(u8),
}

fn main(value: Option, first: u8, second: u8) -> u8 {
  match value {
    Option::Some(first) => u8:1,
    Option::Some(second) => u8:2,
    Option::None => u8:0,
    Option::Some(_) => u8:3,
  }
}
)";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     RuntimeAggregateSumPayloadDoesNotProveStaticCoverage) {
  constexpr std::string_view kMatch = R"(
enum E { P(u8[2]), Q }
fn main(value: E, expected: u8[2]) -> u8 {
  match value {
    E::P(expected) => u8:1,
    E::Q => u8:0,
  }
}
)";
  CheckNonExhaustive(kMatch);
}

// Dense enum values but missing the top value in the underlying type.
TEST(ExhaustivenessMatchTest, MatchOnDenseZeroAlignedEnum) {
  constexpr std::string_view kMatch = R"(enum E : u2 {
    A = 0,
    B = 1,
    C = 2,
  }
  fn main(e: E) -> u32 {
    match e {
      E::A => u32:42,
      E::B => u32:64,
      E::C => u32:86,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

// Note that the value 1 is a gap in the enum name space.
TEST(ExhaustivenessMatchTest, MatchOnSparseEnum) {
  constexpr std::string_view kMatch = R"(enum E : u2 {
    A = 0,
    B = 2,
    C = 3,
  }
  fn main(e: E) -> u32 {
    match e {
      E::A => u32:42,
      E::B => u32:64,
      E::C => u32:86,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchOnSemanticSumConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum MaybeU32 {
  None,
  Some(u32),
}

fn main(x: MaybeU32) -> u32 {
  match x {
    MaybeU32::Some(v) => v,
    MaybeU32::None => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

// Give the checker real named-constant and wildcard patterns, then substitute
// aggregate types and constexpr values at its input boundary. This keeps the
// checks independent of frontend restrictions on aggregate patterns.
constexpr std::string_view kAggregateSumPatternContext = R"(
#![feature(type_inference_v2)]
enum Maybe { None, Some(u1) }
struct Box { value: u1 }
const FIRST = u2:0;
const SECOND = u2:1;
const THIRD = u2:2;
fn use_maybe(x: Maybe) -> Maybe { x }
fn main(x: u2) -> u2 {
  match x {
    FIRST => u2:0,
    SECOND => u2:1,
    THIRD => u2:2,
    _ => u2:3,
  }
}
)";

TEST(ExhaustivenessMatchTest, CheckerTraversesSumInsideStruct) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kAggregateSumPatternContext,
                                             "test.x", "test", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(Function * main,
                           tm.module->GetMemberOrError<Function>("main"));
  const Statement& statement = *main->body()->statements().back();
  auto* match = dynamic_cast<Match*>(std::get<Expr*>(statement.wrapped()));
  ASSERT_NE(match, nullptr);
  std::vector<PatternTree> patterns = GetPatterns(*match);
  ASSERT_EQ(patterns.size(), 4);
  XLS_ASSERT_OK_AND_ASSIGN(SumDef * maybe_def,
                           tm.module->GetMemberOrError<SumDef>("Maybe"));
  std::optional<Type*> maybe_meta = tm.type_info->GetItem(maybe_def);
  ASSERT_TRUE(maybe_meta.has_value());
  const SumType& maybe_type = (*maybe_meta)->AsMeta().wrapped()->AsSum();
  XLS_ASSERT_OK_AND_ASSIGN(StructDef * box_def,
                           tm.module->GetMemberOrError<StructDef>("Box"));
  std::vector<std::unique_ptr<Type>> members;
  members.push_back(maybe_type.CloneToUnique());
  StructType box_type(std::move(members), *box_def);

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue none,
                           CreateSumValue(maybe_type, "None", {}));
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue some_zero,
      CreateSumValue(maybe_type, "Some", {InterpValue::MakeBool(false)}));
  tm.type_info->NoteConstExpr(std::get<NameRef*>(patterns[0]),
                              InterpValue::MakeTuple({none}));
  tm.type_info->NoteConstExpr(std::get<NameRef*>(patterns[1]),
                              InterpValue::MakeTuple({some_zero}));

  MatchExhaustivenessChecker checker(match->matched()->span(), *tm.type_info,
                                     box_type);
  EXPECT_FALSE(checker.IsExhaustive());
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(),
            "Box { value: Maybe::None }");
  EXPECT_TRUE(checker.AddPattern(patterns[0]).adds_coverage());
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(),
            "Box { value: Maybe::Some(u1:0) }");
  EXPECT_TRUE(checker.AddPattern(patterns[1]).adds_coverage());
  auto duplicate = checker.AddPattern(patterns[1]);
  ASSERT_NE(duplicate.overlap(), nullptr);
  EXPECT_EQ(duplicate.overlap()->kind,
            MatchPatternOverlapKind::kExactDuplicate);
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(),
            "Box { value: Maybe::Some(u1:1) }");
  EXPECT_TRUE(checker.AddPattern(patterns[3]).adds_coverage());
  EXPECT_TRUE(checker.IsExhaustive());
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(), std::nullopt);
}

TEST(ExhaustivenessMatchTest, CheckerTraversesEachSumInsideArray) {
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm,
                           ParseAndTypecheck(kAggregateSumPatternContext,
                                             "test.x", "test", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(Function * main,
                           tm.module->GetMemberOrError<Function>("main"));
  const Statement& statement = *main->body()->statements().back();
  auto* match = dynamic_cast<Match*>(std::get<Expr*>(statement.wrapped()));
  ASSERT_NE(match, nullptr);
  std::vector<PatternTree> patterns = GetPatterns(*match);
  ASSERT_EQ(patterns.size(), 4);
  XLS_ASSERT_OK_AND_ASSIGN(SumDef * maybe_def,
                           tm.module->GetMemberOrError<SumDef>("Maybe"));
  std::optional<Type*> maybe_meta = tm.type_info->GetItem(maybe_def);
  ASSERT_TRUE(maybe_meta.has_value());
  const SumType& maybe_type = (*maybe_meta)->AsMeta().wrapped()->AsSum();
  ArrayType array_type(maybe_type.CloneToUnique(), TypeDim::CreateU32(2));

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue none,
                           CreateSumValue(maybe_type, "None", {}));
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue some_zero,
      CreateSumValue(maybe_type, "Some", {InterpValue::MakeBool(false)}));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue both_none,
                           InterpValue::MakeArray({none, none}));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue some_first,
                           InterpValue::MakeArray({some_zero, none}));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue some_second,
                           InterpValue::MakeArray({none, some_zero}));
  tm.type_info->NoteConstExpr(std::get<NameRef*>(patterns[0]), both_none);
  tm.type_info->NoteConstExpr(std::get<NameRef*>(patterns[1]), some_first);
  tm.type_info->NoteConstExpr(std::get<NameRef*>(patterns[2]), some_second);

  MatchExhaustivenessChecker checker(match->matched()->span(), *tm.type_info,
                                     array_type);
  EXPECT_FALSE(checker.IsExhaustive());
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(),
            "[Maybe::None, Maybe::None]");
  EXPECT_TRUE(checker.AddPattern(patterns[0]).adds_coverage());
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(),
            "[Maybe::Some(u1:0), Maybe::None]");
  EXPECT_TRUE(checker.AddPattern(patterns[1]).adds_coverage());
  EXPECT_TRUE(checker.AddPattern(patterns[2]).adds_coverage());
  auto duplicate = checker.AddPattern(patterns[1]);
  ASSERT_NE(duplicate.overlap(), nullptr);
  EXPECT_EQ(duplicate.overlap()->kind,
            MatchPatternOverlapKind::kExactDuplicate);
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(),
            "[Maybe::Some(u1:1), Maybe::None]");
  EXPECT_TRUE(checker.AddPattern(patterns[3]).adds_coverage());
  EXPECT_TRUE(checker.IsExhaustive());
  EXPECT_EQ(checker.FormatSimplestUncoveredValue(), std::nullopt);
}

TEST(ExhaustivenessMatchTest, MatchOnNestedSemanticSumConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Inner {
  A(),
  B(),
}

enum Outer {
  Wrap(Inner),
}

fn main(x: Outer) -> u32 {
  match x {
    Outer::Wrap(Inner::A()) => u32:0,
    Outer::Wrap(Inner::B()) => u32:1,
    invalid! => u32:2,
  }
})";
  CheckExhaustiveStartingAtPattern(kMatch, /*first_exhaustive_pattern=*/1);
}

TEST(ExhaustivenessMatchTest, MatchOnSemanticSumAggregatePayloads) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

struct Pair {
  left: u1,
  right: u1,
}

enum Message {
  Pair(Pair),
  Bytes(u2[2]),
  None,
}

fn main(x: Message) -> u1 {
  match x {
    Message::Pair(_) => u1:0,
    Message::Bytes(_) => u1:1,
    Message::None => u1:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     MatchOnSemanticSumConstructorsIgnoresMalformedTagSpace) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum SparseMaybe : u3 {
  None = 0,
  Some(u32) = 7,
}

fn main(x: SparseMaybe) -> u32 {
  match x {
    SparseMaybe::Some(v) => v,
    SparseMaybe::None => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     InvalidPatternDoesNotCompleteSemanticSumConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum MaybeU32 {
  None,
  Some(u32),
}

fn main(x: MaybeU32) -> u32 {
  match x {
    MaybeU32::Some(v) => v,
    invalid! => u32:0,
  }
})";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest,
     MatchOnTupleContainingEmptySemanticSumIsVacuouslyExhaustive) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Never {}

fn main(x: (Never, bool)) -> u32 {
  match x {
    (_, true) => u32:1,
  }
})";
  CheckExhaustiveBeforeAnyPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     MatchOnSumVariantWithEmptyEnumPayloadIsExhaustive) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Empty : u2 {
}

enum MaybeImpossible {
  Unit,
  Impossible(Empty),
}

fn main(x: MaybeImpossible) -> u32 {
  match x {
    MaybeImpossible::Unit => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     MissingTupleCaseNamesInhabitedConstructorAfterLeadingHole) {
  constexpr std::string_view kProgram = R"(#![feature(type_inference_v2)]
enum Never {}
enum MaybeImpossible { Impossible(Never), Unit }
fn main(x: (MaybeImpossible, bool)) -> u32 {
  match x { (MaybeImpossible::Unit, true) => u32:1 }
}
)";
  ImportData import_data = CreateImportDataForTest();
  EXPECT_THAT(
      ParseAndTypecheck(kProgram, "test.x", "test", &import_data).status(),
      StatusIs(absl::StatusCode::kInvalidArgument,
               ::testing::AllOf(
                   HasSubstr("Match patterns are not exhaustive"),
                   HasSubstr("MaybeImpossible::Unit"),
                   ::testing::Not(HasSubstr("MaybeImpossible::Impossible")))));
}

TEST(ExhaustivenessMatchTest,
     MatchTupleContainingSumWithUninhabitedVariantNeedsInhabitedCases) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Never {}

enum MaybeImpossible {
  Impossible(Never),
  Unit,
}

fn main(x: (MaybeImpossible, bool)) -> u32 {
  match x {
    (MaybeImpossible::Unit, true) => u32:1,
    (MaybeImpossible::Unit, false) => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

// Negative test: checks error handling for incomplete inhabited coverage.
TEST(ExhaustivenessMatchTest,
     NestedUninhabitedPayloadDoesNotEraseUncoveredConstructor) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Never {}
enum Dead { Only(Never) }
enum Inner { Good, Bad(Dead) }
enum Outer { Wrap(Inner), End }

fn main(x: Outer) -> u8 {
  match x {
    Outer::End => u8:0,
  }
})";
  ImportData import_data = CreateImportDataForTest();
  EXPECT_THAT(
      ParseAndTypecheck(kMatch, "test.x", "test", &import_data).status(),
      StatusIs(absl::StatusCode::kInvalidArgument,
               ::testing::AllOf(HasSubstr("Match patterns are not exhaustive"),
                                HasSubstr("Outer::Wrap(Inner::Good)"))));
}

// Verifies: inhabited constructors suffice despite inactive empty payloads.
// Catches: treating impossible nested constructors as required match cases.
TEST(ExhaustivenessMatchTest,
     NestedUninhabitedPayloadNeedsOnlyInhabitedConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Never {}
enum Dead { Only(Never) }
enum Inner { Good, Bad(Dead) }
enum Outer { Wrap(Inner), End }

fn main(x: Outer) -> u8 {
  match x {
    Outer::Wrap(Inner::Good) => u8:1,
    Outer::End => u8:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

// Verifies: tuple coverage retains each inhabited nested-sum case.
// Catches: inactive empty payloads erasing another tuple member's domain.
TEST(ExhaustivenessMatchTest,
     TupleWithDeepUninhabitedPayloadNeedsInhabitedCases) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Never {}
enum Dead { Only(Never) }
enum DeadWrapper { Only(Dead) }
enum Inner : u3 {
  Bad(DeadWrapper) = 5,
  Good = 7,
}

fn main(x: (bool, Inner)) -> u8 {
  match x {
    (true, Inner::Good) => u8:1,
    (false, Inner::Good) => u8:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

// Verifies: a wildcard covers a large array of partially inhabited sums.
// Catches: exponential region expansion before a wildcard arm is processed.
TEST(ExhaustivenessMatchTest,
     WildcardCoversArrayOfNestedPartiallyInhabitedSums) {
  constexpr std::string_view kProgram = R"(#![feature(type_inference_v2)]
enum Never {}
enum Inner { Bad(Never), Good }
enum Outer { Wrap(Inner), End }
fn main(x: Outer[64]) -> u8 {
  match x { _ => u8:0 }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK(
      ParseAndTypecheck(kProgram, "test.x", "test", &import_data).status());
}

// Verifies: coverage ignores impossible nested constructor payloads.
// Catches: inactive constructor holes multiplying array coverage regions.
TEST(ExhaustivenessMatchTest, WildcardCoversArrayWithImpossiblePayloadSubtree) {
  constexpr std::string_view kProgram = R"(#![feature(type_inference_v2)]
enum Never {}
enum Inner { First, Bad(Never), Last }
enum Dead { Only(Never, Inner) }
enum Outer { Good, Bad(Dead) }
fn main(x: Outer[64]) -> u8 {
  match x { _ => u8:0 }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK(
      ParseAndTypecheck(kProgram, "test.x", "test", &import_data).status());
}

// Verifies: a wildcard covers an array with an impossible middle constructor.
// Catches: an active constructor hole multiplying coverage regions.
TEST(ExhaustivenessMatchTest,
     WildcardCoversArrayWithImpossibleMiddleConstructor) {
  constexpr std::string_view kProgram = R"(#![feature(type_inference_v2)]
enum Never {}
enum Dead { Only(Never) }
enum Inner { First, Bad(Dead), Last }
fn main(x: Inner[64]) -> u8 {
  match x { _ => u8:0 }
}
)";
  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK(
      ParseAndTypecheck(kProgram, "test.x", "test", &import_data).status());
}

// Negative test: the witness must decode a nested sum's private coordinate to
// its inhabited declaration, skipping the impossible middle constructor.
TEST(ExhaustivenessMatchTest,
     MissingTupleCaseNamesInhabitedConstructorAfterHole) {
  constexpr std::string_view kProgram = R"(#![feature(type_inference_v2)]
enum Never {}
enum Dead { Only(Never) }
enum Inner { First, Bad(Dead), Last }
fn main(x: (Inner, bool)) -> u8 {
  match x { (Inner::First, _) => u8:0 }
}
)";
  ImportData import_data = CreateImportDataForTest();
  EXPECT_THAT(
      ParseAndTypecheck(kProgram, "test.x", "test", &import_data).status(),
      StatusIs(absl::StatusCode::kInvalidArgument,
               ::testing::AllOf(HasSubstr("Match patterns are not exhaustive"),
                                HasSubstr("Inner::Last"),
                                ::testing::Not(HasSubstr("Inner::Bad")))));
}

TEST(ExhaustivenessMatchTest, NonExhaustiveMatchOnSemanticSumConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum MaybeU32 {
  None,
  Some(u32),
}

fn main(x: MaybeU32) -> u32 {
  match x {
    MaybeU32::Some(v) => v,
  }
})";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchOnSemanticStructVariantConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum MaybePoint {
  None,
  Point { x: u32, y: u32 },
}

fn main(x: MaybePoint) -> u32 {
  match x {
    MaybePoint::Point { x: px, y: py } => px + py,
    MaybePoint::None => u32:0,
  }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchOnSemanticSumConstructorsNonExhaustive) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Option {
  None,
  Some(u32),
  Pair { lhs: u32, rhs: u32 },
}

fn main(x: Option) -> u32 {
  match x {
    Option::Some(v) => v,
    Option::None => u32:0,
  }
})";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchOnSemanticSumConstructorsWildcardCompletes) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Option {
  None,
  Some(u32),
  Pair { lhs: u32, rhs: u32 },
}

fn main(x: Option) -> u32 {
  match x {
    Option::Some(v) => v,
    _ => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchTupleContainingSemanticSumConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum MaybeU32 {
  None,
  Some(u32),
}

fn main(x: (MaybeU32, bool)) -> u32 {
  match x {
    (MaybeU32::Some(v), _) => v,
    (MaybeU32::None, true) => u32:1,
    (MaybeU32::None, false) => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest,
     NonExhaustiveMatchTupleContainingSemanticSumConstructors) {
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum MaybeU32 {
  None,
  Some(u32),
}

fn main(x: (MaybeU32, bool)) -> u32 {
  match x {
    (MaybeU32::Some(v), _) => v,
    (MaybeU32::None, true) => u32:1,
  }
})";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest,
     MatchOnSemanticSumConstructorsRedundantAfterBinding) {
  // The special ordering rule applies to `_`, not every irrefutable pattern.
  constexpr std::string_view kMatch = R"(#![feature(type_inference_v2)]

enum Option {
  None,
  Some(u32),
  Pair { lhs: u32, rhs: u32 },
}

fn main(x: Option) -> u32 {
  match x {
    Option::Some(v) => v,
    _value => u32:0,
    Option::None => u32:1,
  }
})";
  CheckExhaustiveWithRedundantPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchWithNestedTuplesAndRestOfTupleSprinkled) {
  constexpr std::string_view kMatch =
      R"(fn main(t: (u32, (u32, u32, u32), u32, u32)) -> u32 {
    match t {
      (.., u32:1, a) => a,
      (u32:2, (u32:0, _, b), ..) => b,
      (u32:3, (.., c), ..) => c,
      (u32:4, d, ..) => d.0,
      _ => u32:0xdeadbeef,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, EmptyRestOfTupleInCenter) {
  constexpr std::string_view kMatch = R"(fn main(x: (u32, u33)) -> u32 {
  match x {
    (y, .., z) => y,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, RestOfTupleAsWildcard) {
  constexpr std::string_view kMatch = R"(fn main(t: (u32, u32)) -> u32 {
  match t {
    (u32:1, .., a) => a,
    (..) => u32:1
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, SignedNegativeAndPositiveValueRanges) {
  constexpr std::string_view kMatch = R"(fn main(x: s8) -> u32 {
  match x {
    s8:0..s8:127 => u32:42,
    s8:-128..s8:0 => u32:64,
    s8:127 => u32:128,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchWithRangeHavingStartGtLimit) {
  constexpr std::string_view kMatch = R"(fn main(x: u32) -> u32 {
  match x {
    u32:7..u32:0 => u32:42,
    _ => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

// Range with a "zero-volume interval" / empty range.
TEST(ExhaustivenessMatchTest, MatchWithRangeHavingStartEqLimit) {
  constexpr std::string_view kMatch = R"(fn main(x: u32) -> u32 {
  match x {
    u32:7..u32:7 => u32:42,
    _ => u32:0,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, ExhaustiveU2) {
  constexpr std::string_view kMatch = R"(fn main(x: u2) -> u32 {
  match x {
    u2:0 => u32:42,
    u2:1 => u32:64,
    u2:2 => u32:128,
    u2:3 => u32:256,
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, NonExhaustiveU2) {
  constexpr std::string_view kMatch = R"(fn main(x: u2) -> u32 {
  match x {
    u2:0 => u32:42,
    u2:1 => u32:64,
    u2:2 => u32:128,
  }
})";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest, NonExhaustiveTuple) {
  constexpr std::string_view kMatch = R"(fn main(x: (u2, u2)) -> u32 {
  match x {
    (u2:0, _) => u32:42,
    (u2:1, u2:0) => u32:64,
  }
})";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest, RedundantPattern) {
  constexpr std::string_view kMatch = R"(fn main(x: u4) -> u32 {
  match x {
    _value => u32:0,
    u4:5 => u32:1,
  }
})";
  CheckExhaustiveWithRedundantPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, ComplexOverlapAndFragmentation) {
  constexpr std::string_view kMatch = R"(fn main(x: u4) -> u32 {
  match x {
    u4:0..u4:2 => u32:0,
    u4:2..u4:4 => u32:1,
    u4:4..u4:6 => u32:2,
    // Intentionally leaving a gap for values 6 and 7.
    u4:8..u4:10 => u32:3,
    _ => fail!("nonexhaustive_match", u32:0),
  }
})";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, NonExhaustiveTupleMixedElementTypes) {
  constexpr std::string_view kMatch = R"(
fn main(x: (u2, bool)) -> u32 {
  match x {
    (u2:0, true) => u32:10,
    (u2:1, false) => u32:20,
  }
}
)";
  CheckNonExhaustive(kMatch);
}

TEST(ExhaustivenessMatchTest, MultiDimensionalTuplePattern) {
  constexpr std::string_view kMatch = R"(
enum E : u2 {
  A = 0,
  B = 1,
  C = 2,
}
fn main(x: (E, bool)) -> u32 {
  match x {
    (E::A, false) => u32:10,
    (E::A, true) => u32:20,
    (E::B, _) => u32:30,
    (E::C, _) => u32:40,
  }
}
)";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MixLiteralAndRangePatterns) {
  constexpr std::string_view kMatch = R"(
fn main(x: u4) -> u32 {
  match x {
    u4:0..u4:2 => u32:0,   // Matches 0 and 1.
    u4:2 => u32:10,        // Matches 2.
    _ => u32:20,           // Covers the rest.
  }
}
)";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MultipleRedundantPatterns) {
  constexpr std::string_view kMatch = R"(
fn main(x: u4) -> u32 {
  match x {
    _value => u32:0,
    u4:1 => u32:10,
    u4:2 => u32:20,
  }
}
)";
  CheckExhaustiveWithRedundantPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, NestedMatchExpression) {
  constexpr std::string_view kProgram = R"(
fn main(x: bool, y: bool) -> u32 {
  // Outer match only has two arms; one of which returns a nested match.
  match x {
    true => match y {
      true => u32:1,
      false => u32:2,
    },
    false => u32:3,
  }
}
)";
  // Because the top-level statement is a match, we can check its
  // exhaustiveness.
  CheckExhaustiveOnlyAfterLastPattern(kProgram);
}

TEST(ExhaustivenessMatchTest, DeeplyNestedTuplePatterns) {
  // This test ensures that the exhaustiveness checker recurses into nested
  // tuples.
  constexpr std::string_view kMatch =
      R"(fn main(x: ((bool, bool), bool)) -> u32 {
    match x {
      ((true, true), true)    => u32:1,
      ((true, true), false)   => u32:2,
      ((true, false), true)   => u32:3,
      ((true, false), false)  => u32:4,
      ((false, true), true)   => u32:5,
      ((false, true), false)  => u32:6,
      ((false, false), true)  => u32:7,
      ((false, false), false) => u32:8,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, RedundantNamedWildcardPattern) {
  // Instead of a "_" wildcard, we bind a variable which covers all cases,
  // then add a redundant arm.
  constexpr std::string_view kMatch = R"(fn main(x: bool) -> u32 {
    match x {
      val => u32:42,  // 'val' binds both true and false
      false => u32:64,  // redundant arm
    }
  })";
  CheckExhaustiveWithRedundantPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, EmptyTupleMatch) {
  // Matching on the unit type is a good edge case.
  constexpr std::string_view kMatch = R"(fn main(x: ()) -> u32 {
    match x {
      () => u32:99,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, OverlappingRangesForSignedIntegers) {
  // Here we deliberately use overlapping ranges for a signed type.
  // Although the ranges overlap, the catch-all arm ensures exhaustiveness.
  constexpr std::string_view kMatch = R"(fn main(x: s4) -> u32 {
    match x {
      s4:-8..s4:-2 => u32:10,
      s4:-4..s4:1  => u32:20,
      _           => u32:40,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MatchOnLetBoundExpression) {
  // Instead of matching directly on a parameter, match on its transformed
  // value.
  constexpr std::string_view kMatch = R"(fn main(x: bool) -> u32 {
    let y = !x;
    match y {
      true  => u32:5,
      false => u32:10,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, MiddleCatchAllRedundantSuffix) {
  constexpr std::string_view kMatch = R"(fn main(x: u4) -> u32 {
    match x {
      u4:0 => u32:10,
      _value => u32:20,  // The binding covers all remaining values.
      u4:1 => u32:30,  // redundant
      u4:2 => u32:40,  // redundant
      u4:3 => u32:50,  // redundant
    }
  })";
  CheckExhaustiveWithRedundantPattern(kMatch);
}

// Note: the second range has a partial overlap with the first range, but we
// don't flag this as a redundant pattern because we only flag redundant
// patterns once we've reached exhaustiveness.
TEST(ExhaustivenessMatchTest, RedundantRangeOverlap) {
  // The second range overlaps with the first one.
  constexpr std::string_view kMatch = R"(fn main(x: u4) -> u32 {
    match x {
      u4:0..u4:3 => u32:10,  // covers 0, 1, 2
      u4:2..u4:4 => u32:20,  // overlaps: covers 2, 3
      _ => u32:30,  // covers the rest (values 4-15)
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, RestOfTupleAtStart) {
  constexpr std::string_view kMatch = R"(fn main(t: (u32, u32, u32)) -> u32 {
    match t {
      (.., u32:3) => u32:100,
      _ => u32:200,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, RestOfTupleWithPrefixAndSuffix) {
  constexpr std::string_view kMatch =
      R"(fn main(t: (u32, u32, u32, u32)) -> u32 {
    match t {
      (u32:10, .., u32:20) => u32:111,
      (u32:30, .., u32:40) => u32:222,
      _ => u32:333,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, NestedTupleWithRestOfTuple) {
  constexpr std::string_view kMatch =
      R"(fn main(t: ((u32, u32, u32), u32)) -> u32 {
    match t {
      ((u32:5, ..), u32:7) => u32:111,
      ((u32:8, ..), u32:9) => u32:222,
      _ => u32:333,
    }
  })";
  CheckExhaustiveOnlyAfterLastPattern(kMatch);
}

TEST(ExhaustivenessMatchTest, NonExhaustiveMatchOnEnumFromImportedModule) {
  constexpr std::string_view kImported =
      "pub enum MyEnum : u1 { A = 0, B = 1 }";
  constexpr std::string_view kProgram = R"(
import imported;

fn main(e: imported::MyEnum) -> u32 {
    match e {
        imported::MyEnum::A => u32:42,
    }
}
)";
  auto vfs = std::make_unique<FakeFilesystem>(
      absl::flat_hash_map<std::filesystem::path, std::string>{
          {std::filesystem::path("/imported.x"), std::string(kImported)},
          {std::filesystem::path("/main.x"), std::string(kProgram)},
      },
      std::filesystem::path("/"));
  ImportData import_data = CreateImportDataForTest(std::move(vfs));
  absl::StatusOr<TypecheckedModule> tm =
      ParseAndTypecheck(kProgram, "main.x", "main", &import_data);
  EXPECT_THAT(tm.status(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Match patterns are not exhaustive"),
                             HasSubstr("`MyEnum::B` is not covered"))));
}

}  // namespace
}  // namespace xls::dslx
