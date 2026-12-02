// Copyright 2021 The XLS Authors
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
#include "xls/dslx/bytecode/bytecode_interpreter.h"

#include <cstdint>
#include <ios>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/types/optional_ref.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/common/status/matchers.h"
#include "xls/common/status/ret_check.h"
#include "xls/common/status/status_macros.h"
#include "xls/dslx/bytecode/builtins.h"
#include "xls/dslx/bytecode/bytecode.h"
#include "xls/dslx/bytecode/bytecode_emitter.h"
#include "xls/dslx/bytecode/bytecode_interpreter_options.h"
#include "xls/dslx/bytecode/interpreter_stack.h"
#include "xls/dslx/command_line_utils.h"
#include "xls/dslx/create_import_data.h"
#include "xls/dslx/frontend/ast.h"
#include "xls/dslx/frontend/module.h"
#include "xls/dslx/frontend/pos.h"
#include "xls/dslx/import_data.h"
#include "xls/dslx/interp_value.h"
#include "xls/dslx/parse_and_typecheck.h"
#include "xls/dslx/type_system/parametric_env.h"
#include "xls/dslx/type_system/type.h"
#include "xls/dslx/virtualizable_file_system.h"
#include "xls/ir/bits.h"
#include "xls/ir/format_preference.h"
#include "xls/ir/format_strings.h"

namespace xls::dslx {
namespace {

using ::testing::ElementsAre;

absl::StatusOr<TypecheckedModule> ParseAndTypecheckOrPrintError(
    std::string_view program, ImportData* import_data) {
  // Parse/typecheck and print a helpful error.
  absl::StatusOr<TypecheckedModule> tm =
      ParseAndTypecheck(program, "test.x", "test", import_data);
  if (!tm.ok()) {
    UniformContentFilesystem vfs(program);
    TryPrintError(tm.status(), import_data->file_table(), vfs);
  }
  return tm;
}

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::testing::Not;

class BytecodeInterpreterTest : public ::testing::Test {
 public:
  void SetUp() override { import_data_.emplace(CreateImportDataForTest()); }

 protected:
  std::optional<ImportData> import_data_;
};

TEST_F(BytecodeInterpreterTest, TraceDataToString) {
  FileTable file_table;
  auto stack = InterpreterStack::CreateForTest(
      file_table, std::vector<InterpValue>{
                      InterpValue::MakeUBits(8, /*value=*/0x42),
                      InterpValue::MakeUBits(3, /*value=*/4),
                  });
  XLS_ASSERT_OK_AND_ASSIGN(std::vector<FormatStep> steps,
                           ParseFormatString("x: {:x} y: {}"));
  XLS_ASSERT_OK_AND_ASSIGN(std::string result,
                           BytecodeInterpreter::TraceDataToString(
                               Bytecode::TraceData(steps, {}), stack));
  EXPECT_TRUE(stack.empty());
  EXPECT_EQ("x: 42 y: 4", result);
}

// Helper that runs the bytecode interpreter after emitting an entry function as
// bytecode.
static absl::StatusOr<InterpValue> Interpret(
    std::string_view program, std::string_view entry,
    const std::vector<InterpValue>& args = {},
    const BytecodeInterpreterOptions& options = BytecodeInterpreterOptions(),
    ImportData* import_data = nullptr,
    absl::optional_ref<DslxInterpreterEvents> events = std::nullopt) {
  std::optional<ImportData> local_import_data;
  if (import_data == nullptr) {
    local_import_data.emplace(CreateImportDataForTest());
    import_data = &local_import_data.value();
  }

  XLS_ASSIGN_OR_RETURN(TypecheckedModule tm,
                       ParseAndTypecheckOrPrintError(program, import_data));

  XLS_ASSIGN_OR_RETURN(Function * f,
                       tm.module->GetMemberOrError<Function>(entry));
  XLS_RET_CHECK(f != nullptr);
  XLS_ASSIGN_OR_RETURN(
      std::unique_ptr<BytecodeFunction> bf,
      BytecodeEmitter::Emit(
          import_data, tm.type_info, *f, ParametricEnv(),
          BytecodeEmitterOptions{.format_preference =
                                     options.format_preference()}));
  XLS_RET_CHECK_EQ(bf->owner(), f->owner());

  return BytecodeInterpreter::Interpret(import_data, bf.get(), args,
                                        /*channel_manager=*/std::nullopt,
                                        options, events);
}

static const Pos kFakePos(Fileno(0), 0, 0);
static const Span kFakeSpan = Span(kFakePos, kFakePos);

SumType MakeSparseBytecodeSumType(Module& module) {
  auto* sum_name = module.Make<NameDef>(kFakeSpan, "Choice", nullptr);
  auto* tag = module.Make<BuiltinTypeAnnotation>(
      kFakeSpan, BuiltinType::kU4,
      module.GetOrCreateBuiltinNameDef(BuiltinType::kU4));
  auto make_variant = [&](std::string name, std::vector<BuiltinType> kinds,
                          std::string discriminant) {
    std::vector<TypeAnnotation*> members;
    for (BuiltinType kind : kinds) {
      members.push_back(module.Make<BuiltinTypeAnnotation>(
          kFakeSpan, kind, module.GetOrCreateBuiltinNameDef(kind)));
    }
    return module.Make<SumVariant>(
        kFakeSpan, module.Make<NameDef>(kFakeSpan, std::move(name), nullptr),
        module.Make<TupleTypeAnnotation>(kFakeSpan, std::move(members)),
        module.Make<Number>(kFakeSpan, std::move(discriminant),
                            NumberKind::kOther, tag));
  };
  SumVariant* a = make_variant("A", {BuiltinType::kU8}, "2");
  SumVariant* b = make_variant("B", {BuiltinType::kU16}, "9");
  SumVariant* pair =
      make_variant("Pair", {BuiltinType::kU8, BuiltinType::kU8}, "11");
  SumVariant* empty = make_variant("Empty", {}, "14");
  auto* sum_def = module.Make<SumDef>(
      kFakeSpan, sum_name, std::vector<ParametricBinding*>{},
      std::vector<SumVariant*>{a, b, pair, empty}, /*is_public=*/false, tag);
  sum_name->set_definer(sum_def);

  std::vector<SumTypeVariant> variants;
  std::vector<std::unique_ptr<Type>> a_members;
  a_members.push_back(BitsType::MakeU8());
  variants.push_back(SumTypeVariant::MakeTuple(*a, std::move(a_members)));
  std::vector<std::unique_ptr<Type>> b_members;
  b_members.push_back(std::make_unique<BitsType>(/*is_signed=*/false, 16));
  variants.push_back(SumTypeVariant::MakeTuple(*b, std::move(b_members)));
  std::vector<std::unique_ptr<Type>> pair_members;
  pair_members.push_back(BitsType::MakeU8());
  pair_members.push_back(BitsType::MakeU8());
  variants.push_back(SumTypeVariant::MakeTuple(*pair, std::move(pair_members)));
  variants.push_back(SumTypeVariant::MakeTuple(*empty, {}));
  return SumType(
      *sum_def, std::move(variants), TypeDim::CreateU32(4),
      {InterpValue::MakeUBits(4, 2), InterpValue::MakeUBits(4, 9),
       InterpValue::MakeUBits(4, 11), InterpValue::MakeUBits(4, 14)});
}

InterpValue MakePackedBytecodeSum(uint64_t tag, uint64_t payload) {
  return internal::CreateEncodedSumTuple(InterpValue::MakeUBits(4, tag),
                                         InterpValue::MakeUBits(16, payload));
}

absl::StatusOr<InterpValue> InterpretHandwrittenBytecode(
    ImportData& import_data, std::vector<Bytecode> bytecodes) {
  XLS_ASSIGN_OR_RETURN(
      auto bytecode_function,
      BytecodeFunction::Create(/*owner=*/nullptr, /*source_fn=*/nullptr,
                               /*type_info=*/nullptr, std::move(bytecodes)));
  return BytecodeInterpreter::Interpret(&import_data, bytecode_function.get(),
                                        {});
}

TEST_F(BytecodeInterpreterTest, DupLiteral) {
  std::vector<Bytecode> bytecodes;
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kLiteral,
                         InterpValue::MakeU32(42));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kDup);
  XLS_ASSERT_OK_AND_ASSIGN(
      auto bfunc,
      BytecodeFunction::Create(/*owner=*/nullptr, /*source_fn=*/nullptr,
                               /*type_info=*/nullptr, std::move(bytecodes)));
  BytecodeInterpreterOptions options;
  options.set_validate_final_stack_depth(false);
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result,
                           BytecodeInterpreter::Interpret(
                               &import_data_.value(), bfunc.get(), {},
                               /*channel_manager=*/std::nullopt, options));
  EXPECT_EQ(result.ToString(), "u32:42");
}

// Note: this test case spews a stack trace as the `!stack_.empty()` error comes
// from a `XLS_RET_CHECK`, this is really an internals-flags-an-error test not a
// behavioral test.
TEST_F(BytecodeInterpreterTest, DupEmptyStack) {
  std::vector<Bytecode> bytecodes;
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kDup);
  XLS_ASSERT_OK_AND_ASSIGN(
      auto bfunc,
      BytecodeFunction::Create(/*owner=*/nullptr, /*source_fn=*/nullptr,
                               /*type_info=*/nullptr, std::move(bytecodes)));
  ASSERT_THAT(
      BytecodeInterpreter::Interpret(&import_data_.value(), bfunc.get(), {}),
      StatusIs(absl::StatusCode::kInternal,
               ::testing::HasSubstr("!stack_.empty()")));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenCreateSumUsesSparseTagAndOnePackedPayloadSlot) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  std::vector<Bytecode> bytecodes;
  bytecodes.push_back(
      Bytecode::MakeLiteral(kFakeSpan, InterpValue::MakeUBits(8, 0xa5)));
  bytecodes.push_back(Bytecode::MakeCreateSum(
      kFakeSpan, Bytecode::SumConstructionData(sum_type.CloneToUnique(),
                                               /*variant_index=*/0)));
  bytecodes.push_back(
      Bytecode::MakeLiteral(kFakeSpan, InterpValue::MakeUBits(16, 0xcafe)));
  bytecodes.push_back(Bytecode::MakeCreateSum(
      kFakeSpan, Bytecode::SumConstructionData(sum_type.CloneToUnique(),
                                               /*variant_index=*/1)));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kCreateTuple,
                         Bytecode::NumElements(2));

  EXPECT_THAT(
      InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes)),
      IsOkAndHolds(InterpValue::MakeTuple({MakePackedBytecodeSum(2, 0x00a5),
                                           MakePackedBytecodeSum(9, 0xcafe)})));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenCreateSumPreservesMemberOrderAndUnrelatedStackValues) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  std::vector<Bytecode> bytecodes;
  for (int value : {0x7e, 0x12, 0x34}) {
    bytecodes.push_back(
        Bytecode::MakeLiteral(kFakeSpan, InterpValue::MakeUBits(8, value)));
  }
  bytecodes.push_back(Bytecode::MakeCreateSum(
      kFakeSpan, Bytecode::SumConstructionData(sum_type.CloneToUnique(),
                                               /*variant_index=*/2)));
  bytecodes.push_back(Bytecode::MakeCreateSum(
      kFakeSpan, Bytecode::SumConstructionData(sum_type.CloneToUnique(),
                                               /*variant_index=*/3)));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kCreateTuple,
                         Bytecode::NumElements(3));

  EXPECT_THAT(
      InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes)),
      IsOkAndHolds(InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0x7e),
                                           MakePackedBytecodeSum(11, 0x1234),
                                           MakePackedBytecodeSum(14, 0)})));
}

TEST_F(BytecodeInterpreterTest, CloneBytecodesOwnsSumConstructionData) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  const Fileno file = import_data_->file_table().GetOrCreate("clone.x");
  const Span constructor_span(Pos(file, 2, 3), Pos(file, 2, 8));
  std::vector<Bytecode> bytecodes;
  bytecodes.push_back(
      Bytecode::MakeLiteral(kFakeSpan, InterpValue::MakeUBits(16, 0xcafe)));
  bytecodes.push_back(Bytecode::MakeCreateSum(
      constructor_span, Bytecode::SumConstructionData(sum_type.CloneToUnique(),
                                                      /*variant_index=*/1)));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
  bytecodes.push_back(
      Bytecode::MakeAssertWellFormed(kFakeSpan, sum_type.CloneToUnique()));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);
  XLS_ASSERT_OK_AND_ASSIGN(
      auto original,
      BytecodeFunction::Create(/*owner=*/nullptr, /*source_fn=*/nullptr,
                               /*type_info=*/nullptr, std::move(bytecodes)));

  std::vector<Bytecode> cloned = original->CloneBytecodes();
  ASSERT_EQ(cloned.size(), 5);
  EXPECT_EQ(cloned[1].op(), Bytecode::Op::kCreateSum);
  EXPECT_EQ(cloned[1].source_span(), constructor_span);
  XLS_ASSERT_OK_AND_ASSIGN(const Bytecode::SumConstructionData* original_data,
                           original->bytecodes()[1].sum_construction_data());
  XLS_ASSERT_OK_AND_ASSIGN(const Bytecode::SumConstructionData* cloned_data,
                           cloned[1].sum_construction_data());
  EXPECT_EQ(cloned_data->variant_index(), 1);
  EXPECT_EQ(cloned_data->sum_type(), original_data->sum_type());
  EXPECT_NE(&cloned_data->sum_type(), &original_data->sum_type());
  original.reset();

  EXPECT_THAT(InterpretHandwrittenBytecode(*import_data_, std::move(cloned)),
              IsOkAndHolds(MakePackedBytecodeSum(9, 0xcafe)));
}

TEST_F(BytecodeInterpreterTest, HandwrittenSumObservationRejectsEmptyStack) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  std::vector<Bytecode> bytecodes;
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
  bytecodes.push_back(
      Bytecode::MakeAssertWellFormed(kFakeSpan, sum_type.CloneToUnique()));

  EXPECT_THAT(
      InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes)),
      StatusIs(absl::StatusCode::kInternal, HasSubstr("!stack_.empty()")));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenSumObservationPreservesDirtyPaddingAndTheStack) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  const InterpValue value = MakePackedBytecodeSum(2, 0xffa5);
  std::vector<Bytecode> bytecodes;
  bytecodes.push_back(Bytecode::MakeLiteral(kFakeSpan, value));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
  bytecodes.push_back(
      Bytecode::MakeAssertWellFormed(kFakeSpan, sum_type.CloneToUnique()));
  bytecodes.push_back(
      Bytecode::MakeAssertWellFormed(kFakeSpan, sum_type.CloneToUnique()));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);

  EXPECT_THAT(InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes)),
              IsOkAndHolds(value));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenSumObservationRejectsAnUndeclaredTagInANewScope) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  const Fileno file = import_data_->file_table().GetOrCreate("observation.x");
  const Span previous_assert_span(Pos(file, 2, 3), Pos(file, 2, 8));
  const Span begin_match_span(Pos(file, 6, 0), Pos(file, 6, 3));
  const Span failing_assert_span(Pos(file, 9, 2), Pos(file, 9, 7));
  std::vector<Bytecode> bytecodes;
  bytecodes.push_back(
      Bytecode::MakeLiteral(kFakeSpan, MakePackedBytecodeSum(2, 0xa5)));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
  bytecodes.push_back(Bytecode::MakeAssertWellFormed(previous_assert_span,
                                                     sum_type.CloneToUnique()));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);
  bytecodes.push_back(Bytecode::MakePop(kFakeSpan));
  bytecodes.push_back(
      Bytecode::MakeLiteral(kFakeSpan, MakePackedBytecodeSum(3, 0)));
  bytecodes.emplace_back(begin_match_span, Bytecode::Op::kBeginMatch);
  bytecodes.push_back(Bytecode::MakeAssertWellFormed(failing_assert_span,
                                                     sum_type.CloneToUnique()));
  bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);

  EXPECT_THAT(
      InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes)),
      StatusIs(absl::StatusCode::kInternal,
               ::testing::AllOf(
                   HasSubstr("No variant with tag bits"),
                   HasSubstr("FailureError: observation.x:10:3-10:8"))));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenSumPatternMatchesSparseTagAndSemanticPayload) {
  using Item = Bytecode::MatchArmItem;
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  auto matches = [&](const InterpValue& value, Item item) {
    std::vector<Bytecode> bytecodes;
    bytecodes.push_back(Bytecode::MakeLiteral(kFakeSpan, value));
    bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
    bytecodes.push_back(Bytecode::MakeMatchArm(kFakeSpan, std::move(item)));
    bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);
    return InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes));
  };
  auto a = [&](uint64_t payload) {
    return Item::MakeSum(
        &sum_type, /*variant_index=*/0,
        {Item::MakeInterpValue(InterpValue::MakeUBits(8, payload))});
  };
  auto b = Item::MakeSum(
      &sum_type, /*variant_index=*/1,
      {Item::MakeInterpValue(InterpValue::MakeUBits(16, 0xcafe))});

  EXPECT_THAT(matches(MakePackedBytecodeSum(2, 0xffa5), a(0xa5)),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(matches(MakePackedBytecodeSum(2, 0xffa5), a(0xa4)),
              IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(matches(MakePackedBytecodeSum(9, 0x00a5), a(0xa5)),
              IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(matches(MakePackedBytecodeSum(9, 0xcafe), std::move(b)),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(matches(MakePackedBytecodeSum(2, 0xa5), Item::MakeInvalidSum()),
              IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(matches(MakePackedBytecodeSum(2, 0xffa5),
                      Item::MakeInterpValue(MakePackedBytecodeSum(2, 0xa5))),
              IsOkAndHolds(InterpValue::MakeBool(false)));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenNestedSumPatternComparesReachedTags) {
  using Item = Bytecode::MatchArmItem;
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  const InterpValue valid = MakePackedBytecodeSum(2, 0xa5);
  const InterpValue invalid = MakePackedBytecodeSum(3, 0);
  auto a = [&] {
    return Item::MakeSum(&sum_type, /*variant_index=*/0,
                         {Item::MakeWildcard()});
  };
  auto matches = [&](std::vector<Item> items) {
    std::vector<Bytecode> bytecodes;
    bytecodes.push_back(Bytecode::MakeLiteral(
        kFakeSpan, InterpValue::MakeTuple({valid, invalid})));
    bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
    bytecodes.push_back(
        Bytecode::MakeMatchArm(kFakeSpan, Item::MakeTuple(std::move(items))));
    bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);
    return InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes));
  };

  EXPECT_THAT(matches({a(), Item::MakeWildcard()}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(
      matches({Item::MakeInterpValue(MakePackedBytecodeSum(9, 0)), a()}),
      IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(matches({a(), a()}),
              IsOkAndHolds(InterpValue::MakeBool(false)));
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenTypedEqualityAndInequalityIgnoreOnlyInactivePadding) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  const InterpValue clean = MakePackedBytecodeSum(2, 0xa5);
  const InterpValue dirty = MakePackedBytecodeSum(2, 0xffa5);
  auto compare = [&](Bytecode::Op op, const InterpValue& rhs, bool typed) {
    std::vector<Bytecode> bytecodes;
    bytecodes.push_back(Bytecode::MakeLiteral(kFakeSpan, clean));
    bytecodes.push_back(Bytecode::MakeLiteral(kFakeSpan, rhs));
    if (typed) {
      bytecodes.emplace_back(kFakeSpan, op, sum_type.CloneToUnique());
    } else {
      bytecodes.emplace_back(kFakeSpan, op);
    }
    return InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes));
  };
  for (Bytecode::Op op : {Bytecode::Op::kEq, Bytecode::Op::kNe}) {
    SCOPED_TRACE(static_cast<int>(op));
    const bool equality = op == Bytecode::Op::kEq;
    EXPECT_THAT(compare(op, dirty, /*typed=*/true),
                IsOkAndHolds(InterpValue::MakeBool(equality)));
    EXPECT_THAT(compare(op, dirty, /*typed=*/false),
                IsOkAndHolds(InterpValue::MakeBool(!equality)));
    EXPECT_THAT(compare(op, MakePackedBytecodeSum(2, 0xffa4), /*typed=*/true),
                IsOkAndHolds(InterpValue::MakeBool(!equality)));
    EXPECT_THAT(compare(op, MakePackedBytecodeSum(9, 0xa5), /*typed=*/true),
                IsOkAndHolds(InterpValue::MakeBool(!equality)));
  }
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenTypedEqualityComparesNestedTagsInEitherOrder) {
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  auto tuple_type =
      TupleType::Create2(BitsType::MakeU1(), sum_type.CloneToUnique());
  const InterpValue valid = InterpValue::MakeTuple(
      {InterpValue::MakeBool(false), MakePackedBytecodeSum(2, 0xa5)});
  const InterpValue invalid = InterpValue::MakeTuple(
      {InterpValue::MakeBool(false), MakePackedBytecodeSum(3, 0xa5)});
  for (Bytecode::Op op : {Bytecode::Op::kEq, Bytecode::Op::kNe}) {
    SCOPED_TRACE(static_cast<int>(op));
    for (bool invalid_on_left : {false, true}) {
      SCOPED_TRACE(invalid_on_left);
      std::vector<Bytecode> bytecodes;
      bytecodes.push_back(
          Bytecode::MakeLiteral(kFakeSpan, invalid_on_left ? invalid : valid));
      bytecodes.push_back(
          Bytecode::MakeLiteral(kFakeSpan, invalid_on_left ? valid : invalid));
      bytecodes.emplace_back(kFakeSpan, op, tuple_type->CloneToUnique());
      EXPECT_THAT(
          InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes)),
          IsOkAndHolds(InterpValue::MakeBool(op == Bytecode::Op::kNe)));
    }
  }
}

TEST_F(BytecodeInterpreterTest,
       HandwrittenTypedLiteralAndLoadPatternsObserveReachedNestedValues) {
  using Item = Bytecode::MatchArmItem;
  Module module("test", /*fs_path=*/std::nullopt, import_data_->file_table());
  SumType sum_type = MakeSparseBytecodeSumType(module);
  const InterpValue clean = MakePackedBytecodeSum(2, 0xa5);
  const InterpValue dirty = MakePackedBytecodeSum(2, 0xffa5);
  const InterpValue invalid = MakePackedBytecodeSum(3, 0);
  auto matches = [&](bool load, const InterpValue& constant,
                     const InterpValue& value, const Type* type,
                     bool reach_constant) {
    std::vector<Bytecode> bytecodes;
    if (load) {
      bytecodes.push_back(Bytecode::MakeLiteral(kFakeSpan, constant));
      bytecodes.push_back(
          Bytecode::MakeStore(kFakeSpan, Bytecode::SlotIndex(0)));
    }
    bytecodes.push_back(Bytecode::MakeLiteral(
        kFakeSpan,
        InterpValue::MakeTuple({InterpValue::MakeBool(true), value})));
    bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kBeginMatch);
    Item item = load ? Item::MakeLoad(Bytecode::SlotIndex(0), type)
                     : Item::MakeInterpValue(constant, type);
    bytecodes.push_back(Bytecode::MakeMatchArm(
        kFakeSpan, Item::MakeTuple({Item::MakeInterpValue(
                                        InterpValue::MakeBool(reach_constant)),
                                    std::move(item)})));
    bytecodes.emplace_back(kFakeSpan, Bytecode::Op::kEndMatch);
    return InterpretHandwrittenBytecode(*import_data_, std::move(bytecodes));
  };
  for (bool load : {false, true}) {
    SCOPED_TRACE(load);
    EXPECT_THAT(matches(load, clean, dirty, &sum_type, /*reach_constant=*/true),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    EXPECT_THAT(matches(load, clean, dirty, nullptr, /*reach_constant=*/true),
                IsOkAndHolds(InterpValue::MakeBool(false)));
    EXPECT_THAT(
        matches(load, MakePackedBytecodeSum(2, 0xffa4), dirty, &sum_type,
                /*reach_constant=*/true),
        IsOkAndHolds(InterpValue::MakeBool(false)));
    EXPECT_THAT(matches(load, clean, invalid, &sum_type,
                        /*reach_constant=*/false),
                IsOkAndHolds(InterpValue::MakeBool(false)));
    EXPECT_THAT(matches(load, MakePackedBytecodeSum(3, 1), invalid, &sum_type,
                        /*reach_constant=*/true),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    for (bool invalid_constant : {false, true}) {
      SCOPED_TRACE(invalid_constant);
      EXPECT_THAT(matches(load, invalid_constant ? invalid : clean,
                          invalid_constant ? clean : invalid, &sum_type,
                          /*reach_constant=*/true),
                  IsOkAndHolds(InterpValue::MakeBool(false)));
    }
  }
}

TEST_F(BytecodeInterpreterTest, TraceBitsValueDefaultFormat) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace!(u32:42);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              testing::ElementsAre("trace of u32:42: 42"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceBitsValueHexFormat) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace!(u32:42);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{},
                BytecodeInterpreterOptions().format_preference(
                    FormatPreference::kHex),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              testing::ElementsAre("trace of u32:42: 0x2a"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TracePreservesBracesInExpressionText) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace!("{{}}");
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              ElementsAre("trace of \"{{}}\": [123, 123, 125, 125]"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceActsAsIdentity) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  trace!(u32:42) >> trace!(u32:1)
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(42 >> 1));
}

TEST_F(BytecodeInterpreterTest, TraceSemanticSumUsesSemanticFormatting) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn main() {
  trace!(Option::Some(u32:42));
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(
      events.GetTraceMessageStrings(),
      testing::ElementsAre("trace of Option::Some(u32:42): Option::Some(42)"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceSemanticSumPreservesSignedPayload) {
  constexpr std::string_view kProgram = R"(
enum SignedValue { Value(s8) }
fn main() { trace_fmt!("{}", SignedValue::Value(s8:-1)); }
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              testing::ElementsAre("SignedValue::Value(-1)"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, NegativeSumDiscriminantMatchesAndFormats) {
  constexpr std::string_view kProgram = R"(
enum SignedOption: s3 {
  Empty = 0,
  Negative(u8) = -1,
}

fn main() -> u8 {
  let option = SignedOption::Negative(u8:42);
  trace!(option);
  match option {
    SignedOption::Negative(value) => value,
    SignedOption::Empty => u8:0,
    invalid! => u8:255,
  }
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_EQ(value, InterpValue::MakeU8(42));
  EXPECT_THAT(
      events.GetTraceMessageStrings(),
      testing::ElementsAre("trace of option: SignedOption::Negative(42)"));
}

TEST_F(BytecodeInterpreterTest, TraceCallsUseSemanticSumFormatting) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn id(x: Option) -> Option {
  x
}

fn main() -> Option {
  id(Option::Some(u32:42))
}
)";
  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, options, nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              testing::ElementsAre("main()", "  id(Option::Some(42))",
                                   "  id(...) => Option::Some(42)",
                                   "main(...) => Option::Some(42)"));
  const auto& trace_messages = events.AsProto().trace_msgs();
  ASSERT_EQ(trace_messages.size(), 4);
  ASSERT_TRUE(trace_messages[0].has_call());
  EXPECT_EQ(trace_messages[0].call().args_size(), 0);
  ASSERT_TRUE(trace_messages[1].has_call());
  EXPECT_EQ(trace_messages[1].call().args_size(), 0);
  ASSERT_TRUE(trace_messages[2].has_call_return());
  EXPECT_FALSE(trace_messages[2].call_return().has_return_value());
  ASSERT_TRUE(trace_messages[3].has_call_return());
  EXPECT_FALSE(trace_messages[3].call_return().has_return_value());
  EXPECT_THAT(value.ToString(), HasSubstr("u32:42"));
}

TEST_F(BytecodeInterpreterTest, TraceCallsPreserveTokenArgumentsAndReturns) {
  constexpr std::string_view kProgram = R"(
fn main(x: token) -> token {
  x
}
)";
  const InterpValue token = InterpValue::MakeToken();
  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", {token}, options, nullptr, &events));
  EXPECT_EQ(value, token);

  const auto& trace_messages = events.AsProto().trace_msgs();
  ASSERT_EQ(trace_messages.size(), 2);
  ASSERT_TRUE(trace_messages[0].has_call());
  ASSERT_EQ(trace_messages[0].call().args_size(), 1);
  EXPECT_TRUE(trace_messages[0].call().args(0).has_token());
  ASSERT_TRUE(trace_messages[1].has_call_return());
  ASSERT_TRUE(trace_messages[1].call_return().has_return_value());
  EXPECT_TRUE(trace_messages[1].call_return().return_value().has_token());
}

TEST_F(BytecodeInterpreterTest, TraceCallsFormatAggregatesWithTokensAndSums) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn id(x: (token, Option)) -> (token, Option) {
  x
}

fn main(x: token) -> (token, Option) {
  id((x, Option::Some(u32:42)))
}
)";
  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value, Interpret(kProgram, "main", {InterpValue::MakeToken()},
                                   options, nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              testing::Contains(HasSubstr("Option::Some(42)")));
  EXPECT_THAT(value.ToString(), HasSubstr("u32:42"));
}

TEST_F(BytecodeInterpreterTest, TraceCallsPreserveAggregateChannelReferences) {
  constexpr std::string_view kProgram = R"(
enum Message { Empty(), Full }
fn main(c: (chan<Message> out,)) -> () { () }
)";
  const std::vector<InterpValue> args = {InterpValue::MakeTuple(
      {InterpValue::MakeChannelReference(ChannelDirection::kOut, 0)})};
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue untraced,
                           Interpret(kProgram, "main", args));
  EXPECT_EQ(untraced, InterpValue::MakeUnit());

  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  EXPECT_THAT(Interpret(kProgram, "main", args, options, nullptr, &events),
              IsOkAndHolds(untraced));
  EXPECT_THAT(
      events.GetTraceMessageStrings(),
      ElementsAre(HasSubstr("channel_reference(out, channel_instance_id=0)"),
                  "main(...) => ()"));
  const auto& trace_messages = events.AsProto().trace_msgs();
  ASSERT_EQ(trace_messages.size(), 2);
  EXPECT_EQ(trace_messages[0].call().args_size(), 0);
  EXPECT_TRUE(trace_messages[1].call_return().has_return_value());
}

TEST_F(BytecodeInterpreterTest, TraceCallsFormatChannelAndSumAggregates) {
  constexpr std::string_view kProgram = R"(
enum Message { Empty, Data(u8) }
struct Record { channels: chan<Message>[1] out, payloads: Message[1] }
fn id(x: (Record,)) -> (Record,) { x }
fn main(c: (chan<Message>[1] out,)) -> (Record,) {
  id((Record { channels: c.0, payloads: [Message::Data(u8:42)] },))
}
)";
  const InterpValue channels = InterpValue::MakeChannelArray(
      ChannelDirection::kOut, /*channel_array_id=*/1, /*definer=*/nullptr,
      {InterpValue::MakeChannelReference(ChannelDirection::kOut, 0)});
  const std::vector<InterpValue> args = {InterpValue::MakeTuple({channels})};
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue untraced,
                           Interpret(kProgram, "main", args));

  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  EXPECT_THAT(Interpret(kProgram, "main", args, options, nullptr, &events),
              IsOkAndHolds(untraced));
  EXPECT_THAT(
      events.GetTraceMessageStrings(),
      ElementsAre(
          HasSubstr("channel_reference(out, channel_instance_id=0)"),
          testing::AllOf(
              HasSubstr("  id("), HasSubstr("Record {"),
              HasSubstr("channel_array(out, channel_array_id=1"),
              HasSubstr("channel_reference(out, channel_instance_id=0)"),
              HasSubstr("Message::Data(42)")),
          testing::AllOf(HasSubstr("  id(...) =>"),
                         HasSubstr("channel_array(out, channel_array_id=1"),
                         HasSubstr("Message::Data(42)")),
          testing::AllOf(HasSubstr("main(...) =>"),
                         HasSubstr("channel_array(out, channel_array_id=1"),
                         HasSubstr("Message::Data(42)"))));
  const auto& trace_messages = events.AsProto().trace_msgs();
  ASSERT_EQ(trace_messages.size(), 4);
  EXPECT_EQ(trace_messages[0].call().args_size(), 0);
  EXPECT_EQ(trace_messages[1].call().args_size(), 0);
  EXPECT_FALSE(trace_messages[2].call_return().has_return_value());
  EXPECT_FALSE(trace_messages[3].call_return().has_return_value());
}

TEST_F(BytecodeInterpreterTest,
       TraceCallsRejectMalformedSumBesideChannelReference) {
  constexpr std::string_view kProgram = R"(
enum Message: u2 { Empty = 0, Data(u8) = 1 }
fn main(x: ((chan<Message> out,), Message)) -> () { () }
)";
  const InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple({InterpValue::MakeU8(7)})});
  const std::vector<InterpValue> args = {InterpValue::MakeTuple(
      {InterpValue::MakeTuple(
           {InterpValue::MakeChannelReference(ChannelDirection::kOut, 0)}),
       malformed})};
  EXPECT_THAT(Interpret(kProgram, "main", args),
              IsOkAndHolds(InterpValue::MakeUnit()));

  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  EXPECT_THAT(
      Interpret(kProgram, "main", args, options, nullptr, &events),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Sum tag u2:3 is not declared for `Message`.")));
}

TEST_F(BytecodeInterpreterTest,
       TraceCallsRedactAggregatesContainingSemanticSums) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

struct Record {
  value: Option,
}

fn id(x: (Record, Option[1])) -> (Record, Option[1]) {
  x
}

fn main() -> (Record, Option[1]) {
  id((Record { value: Option::Some(u32:42) }, [Option::None]))
}
)";
  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, options, nullptr, &events));

  const auto& trace_messages = events.AsProto().trace_msgs();
  ASSERT_EQ(trace_messages.size(), 4);
  ASSERT_TRUE(trace_messages[1].has_call());
  EXPECT_EQ(trace_messages[1].call().args_size(), 0);
  EXPECT_THAT(trace_messages[1].message(), HasSubstr("Option::Some(42)"));
  EXPECT_THAT(trace_messages[1].message(), HasSubstr("Option::None"));
  ASSERT_TRUE(trace_messages[2].has_call_return());
  EXPECT_FALSE(trace_messages[2].call_return().has_return_value());
  ASSERT_TRUE(trace_messages[3].has_call_return());
  EXPECT_FALSE(trace_messages[3].call_return().has_return_value());
}

TEST_F(BytecodeInterpreterTest, TraceSemanticSumRejectsMalformedInput) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 {
  None = 0,
  Some(u32) = 1,
}

fn main(x: Option) {
  trace!(x);
}
)";
  InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple(
           {InterpValue::MakeUBits(/*bit_count=*/32, /*value=*/7)})});
  EXPECT_THAT(
      Interpret(kProgram, "main", {malformed}),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Sum tag u2:3 is not declared for `Option`.")));
}

TEST_F(BytecodeInterpreterTest, TraceCallsRejectMalformedSemanticSumInput) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 {
  None = 0,
  Some(u32) = 1,
}

fn main(x: Option) -> Option {
  x
}
)";
  InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple(
           {InterpValue::MakeUBits(/*bit_count=*/32, /*value=*/7)})});
  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  EXPECT_THAT(
      Interpret(kProgram, "main", {malformed}, options, nullptr, &events),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Sum tag u2:3 is not declared for `Option`.")));
}

TEST_F(BytecodeInterpreterTest, TraceSemanticSumRejectsNonUnsignedTags) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 { None = 0, Some(u8) = 1 }
fn forward(x: Option) -> Option { x }
fn observe(x: Option) { trace_fmt!("{}", x); }
)";
  ImportData tag_import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tag_module,
                           ParseAndTypecheck("enum Tag: u2 { One = 1 }",
                                             "tag.x", "tag", &tag_import_data));
  XLS_ASSERT_OK_AND_ASSIGN(EnumDef * tag_def,
                           tag_module.module->GetMemberOrError<EnumDef>("Tag"));
  const std::vector<InterpValue> malformed_tags = {
      InterpValue::MakeSBits(/*bit_count=*/2, /*value=*/1),
      InterpValue::MakeEnum(UBits(1, 2), /*is_signed=*/false, tag_def)};
  for (const InterpValue& tag : malformed_tags) {
    SCOPED_TRACE(tag.ToString());
    // The raw bits name Some, but the encoded tag must itself be unsigned
    // bits, not a signed DSLX value or a numeric enum value.
    const InterpValue malformed = InterpValue::MakeTuple(
        {tag, InterpValue::MakeTuple({InterpValue::MakeU8(7)})});
    EXPECT_THAT(Interpret(kProgram, "forward", {malformed}),
                IsOkAndHolds(malformed));
    for (bool trace_calls : {false, true}) {
      SCOPED_TRACE(trace_calls);
      DslxInterpreterEvents events;
      BytecodeInterpreterOptions options;
      options.trace_calls(trace_calls);
      EXPECT_THAT(Interpret(kProgram, trace_calls ? "forward" : "observe",
                            {malformed}, options, nullptr, &events),
                  StatusIs(absl::StatusCode::kInvalidArgument,
                           HasSubstr("Expected sum tag to be unsigned bits.")));
    }
  }
}

TEST_F(BytecodeInterpreterTest, TraceSignedSumAcceptsUnsignedEncodedTag) {
  constexpr std::string_view kProgram = R"(
enum Signed: s2 { Data(u8) = -1 }
fn main(x: Signed) -> Signed {
    trace_fmt!("{}", x);
    x
}
)";
  // Source discriminant -1 is stored as unsigned tag bits 0b11. Both observer
  // paths must accept it even though signed InterpValue tags are malformed.
  const InterpValue value = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple({InterpValue::MakeU8(7)})});
  DslxInterpreterEvents events;
  BytecodeInterpreterOptions options;
  options.trace_calls(true);
  EXPECT_THAT(Interpret(kProgram, "main", {value}, options, nullptr, &events),
              IsOkAndHolds(value));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              ElementsAre(HasSubstr("main(Signed::Data(7))"), "Signed::Data(7)",
                          HasSubstr("main(...) => Signed::Data(7)")));
}

TEST_F(BytecodeInterpreterTest, TraceFmtBitsValueDefaultFormat) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace_fmt!("{}", u32:42);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre("42"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceFmtEscapedBraces) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace_fmt!("{{}}");
  trace_fmt!("{{{{}}}}");
  trace_fmt!("{{{}}}", u32:7);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              ElementsAre("{}", "{{}}", "{7}"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, VTraceFmtEscapedBraces) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  vtrace_fmt!(u32:0, "{{}}");
  vtrace_fmt!(u32:0, "{{{{}}}}");
  vtrace_fmt!(u32:0, "{{{}}}", u32:7);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              ElementsAre("{}", "{{}}", "{7}"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceFmtBitsValueHexFormat) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace_fmt!("{}", u32:42);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{},
                BytecodeInterpreterOptions().format_preference(
                    FormatPreference::kHex),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre("0x2a"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceFmtBitsValueBinaryFormat) {
  constexpr std::string_view kProgram = R"(
fn main() -> () {
  trace_fmt!("{}", u32:42);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{},
                BytecodeInterpreterOptions().format_preference(
                    FormatPreference::kBinary),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              testing::ElementsAre("0b10_1010"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceFmtStructValueDefaultFormat) {
  constexpr std::string_view kProgram = R"(
struct Point {
  x: u32,
  y: u32,
}
fn main() -> () {
  let p = Point{x: u32:42, y: u32:64};
  trace_fmt!("{}", p);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre(R"(Point {
    x: 42,
    y: 64
})"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceFmtStructValueHexFormat) {
  constexpr std::string_view kProgram = R"(
struct Point {
  x: u32,
  y: u32,
}
fn main() -> () {
  let p = Point{x: u32:42, y: u32:64};
  trace_fmt!("{}", p);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{},
                BytecodeInterpreterOptions().format_preference(
                    FormatPreference::kHex),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre(R"(Point {
    x: 0x2a,
    y: 0x40
})"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, TraceFmtStructValueBinaryFormat) {
  constexpr std::string_view kProgram = R"(
struct Point {
  x: u32,
  y: u32,
}
fn main() -> () {
  let p = Point{x: u32:42, y: u32:64};
  trace_fmt!("{}", p);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{},
                BytecodeInterpreterOptions().format_preference(
                    FormatPreference::kBinary),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre(R"(Point {
    x: 0b10_1010,
    y: 0b100_0000
})"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, NestedTraceFmtStructValueDefaultFormat) {
  constexpr std::string_view kProgram = R"(
struct Point {
  x: u32,
  y: u32,
}

struct Foo {
  p: Point,
  z: u32,
}

fn main() -> () {
  let p = Foo { p: Point{x: u32:42, y: u32:64}, z: u32: 123 };
  trace_fmt!("{}", p);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{}, BytecodeInterpreterOptions(),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre(R"(Foo {
    p: Point {
        x: 42,
        y: 64
    },
    z: 123
})"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

TEST_F(BytecodeInterpreterTest, NestedTraceFmtStructValueHexFormat) {
  constexpr std::string_view kProgram = R"(
struct Point {
  x: u32,
  y: u32,
}

struct Foo {
  p: Point,
  z: u32,
}

fn main() -> () {
  let p = Foo { p: Point{x: u32:42, y: u32:64}, z: u32: 123 };
  trace_fmt!("{}", p);
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", /*args=*/{},
                BytecodeInterpreterOptions().format_preference(
                    FormatPreference::kHex),
                nullptr, &events));
  EXPECT_THAT(events.GetTraceMessageStrings(), testing::ElementsAre(R"(Foo {
    p: Point {
        x: 0x2a,
        y: 0x40
    },
    z: 0x7b
})"));
  EXPECT_EQ(value, InterpValue::MakeUnit());
}

// Interprets a nearly-minimal bytecode program; the same from
// BytecodeEmitterTest.SimpleTranslation.
TEST_F(BytecodeInterpreterTest, PositiveSmokeTest) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  let a = u32:1;
  a + u32:2
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(3));
}

// Tests that a failing assert_eq is interpreted correctly. Again, a
// continuation of a test from BytecodeEmitterTest. Get used to it.
TEST_F(BytecodeInterpreterTest, AssertEqFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_eq(a, u32:2);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       testing::AllOf(HasSubstr("were not equal"),
                                      HasSubstr("lhs: u32:3"),
                                      HasSubstr("rhs: u32:2"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqFailHexFormat) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:10;
  assert_eq(a, u32:20);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(
      kProgram, "main", {},
      BytecodeInterpreterOptions().format_preference(FormatPreference::kHex));
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       testing::AllOf(HasSubstr("were not equal"),
                                      HasSubstr("lhs: u32:0xa"),
                                      HasSubstr("rhs: u32:0x14"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqFailAutoFormatHex) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:10;
  assert_eq(a, u32:0x12);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       testing::AllOf(HasSubstr("were not equal"),
                                      HasSubstr("lhs: u32:0xa"),
                                      HasSubstr("rhs: u32:0x12"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqFailAutoFormatBinary) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:10;
  assert_eq(a, u32:0b1010_1100);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       testing::AllOf(HasSubstr("were not equal"),
                                      HasSubstr("lhs: u32:0b1010"),
                                      HasSubstr("rhs: u32:0b1010_1100"))));
}

TEST_F(BytecodeInterpreterTest, AssertLtFailAutoFormatBinary) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:100;
  assert_lt(a, u32:0b1010);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       testing::AllOf(HasSubstr("was not less than"),
                                      HasSubstr("lhs: u32:0b110_0100"),
                                      HasSubstr("rhs: u32:0b1010"))));
}

TEST_F(BytecodeInterpreterTest, AssertFmtPass) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  assert_fmt!(true, "pass");
  u32:5
})";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(5));
}

TEST_F(BytecodeInterpreterTest, AssertFmtFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  assert_fmt!(false, "fail: {}", u32:42);
  u32:5
})";
  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(
      value.status(),
      StatusIs(
          absl::StatusCode::kInternal,
          HasSubstr("Assertion failure via assert_fmt! @ test.x:3:14-3:41: "
                    "fail: 42")));
}

// TODO(meheff): 2024/06/25 Enable auto-formatting of assert_eq messages in
// structs.
TEST(DISABLED_BytecodeInterpreterTest, AssertEqFailStructAutoFormatMixed) {
  constexpr std::string_view kProgram = R"(
struct MyStruct {
  x: u32,
  y: u32,
}

fn main() -> () {
  let a = MyStruct{x: u32:10, y: u32:20};
  assert_eq(a, MyStruct{x: u32:0b1011, y: u32:0x1234});
  ()
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(
      value.status(),
      StatusIs(absl::StatusCode::kInternal,
               testing::AllOf(
                   HasSubstr("were not equal"), HasSubstr("< x: u32:0b1011"),
                   HasSubstr("> x: u32:0b1010"), HasSubstr("< y: u32:0x14"),
                   HasSubstr("> y: u32:0x1234"))));
}

TEST_F(BytecodeInterpreterTest, AssertLtFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_lt(a, u32:2);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       HasSubstr("not less than")));
}

TEST_F(BytecodeInterpreterTest, AssertNeIgnoresInactiveSumPayloadBits) {
  constexpr std::string_view kProgram = R"(
enum Choice: u4 { Narrow(u8) = 2, Wide(u16) = 9 }
fn f(x: Choice, y: Choice) { assert_ne(x, y) }
)";
  const InterpValue lhs = MakePackedBytecodeSum(2, 0x00a5);
  EXPECT_THAT(Interpret(kProgram, "f", {lhs, MakePackedBytecodeSum(2, 0xffa5)})
                  .status(),
              StatusIs(absl::StatusCode::kInternal,
                       AllOf(HasSubstr("were equal"),
                             HasSubstr("lhs: Choice::Narrow(u8:165)"),
                             HasSubstr("rhs: Choice::Narrow(u8:165)"))));
  EXPECT_THAT(Interpret(kProgram, "f", {lhs, MakePackedBytecodeSum(2, 0xffa4)}),
              IsOkAndHolds(InterpValue::MakeUnit()));
}

TEST_F(BytecodeInterpreterTest, AssertNeFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_ne(a, u32:3);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(
      value.status(),
      StatusIs(absl::StatusCode::kInternal,
               testing::AllOf(HasSubstr("were equal"), HasSubstr("lhs: u32:3"),
                              HasSubstr("rhs: u32:3"))));
}

TEST_F(BytecodeInterpreterTest, AssertNePass) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_ne(a, u32:2);
  a
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(3));
}

TEST_F(BytecodeInterpreterTest, AssertLeFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_le(a, u32:2);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       HasSubstr("not less than or equal")));
}

TEST_F(BytecodeInterpreterTest, AssertLePass) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:2;
  assert_le(a, u32:2);
  a
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(2));
}

TEST_F(BytecodeInterpreterTest, AssertGtFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:2;
  assert_gt(a, u32:3);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       HasSubstr("not greater than")));
}

TEST_F(BytecodeInterpreterTest, AssertGtPass) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_gt(a, u32:2);
  a
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(3));
}

TEST_F(BytecodeInterpreterTest, AssertGeFail) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:2;
  assert_ge(a, u32:3);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       HasSubstr("not greater than or equal")));
}

TEST_F(BytecodeInterpreterTest, AssertGePass) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32{
  let a = u32:3;
  assert_ge(a, u32:3);
  a
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(3));
}

TEST_F(BytecodeInterpreterTest, AssertNeOnAggregatesPass) {
  constexpr std::string_view kProgram = R"(
struct MyStruct { x: u32, y: u32 }

enum MyEnum : u2 { FOO = 0, BAR = 1 }

fn main() -> u32 {
  assert_ne((u32:1, u8:2), (u32:1, u8:3));
  assert_ne(u32[2]:[1, 2], u32[2]:[1, 3]);
  assert_ne(MyStruct{x: u32:1, y: u32:2}, MyStruct{x: u32:1, y: u32:3});
  assert_ne(MyEnum::FOO, MyEnum::BAR);
  u32:1
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(1));
}

TEST_F(BytecodeInterpreterTest, AssertRelationalSignedPass) {
  constexpr std::string_view kProgram = R"(
fn main() -> s32{
  let a = s32:-1;
  assert_lt(a, s32:1);
  assert_le(a, s32:1);
  assert_gt(s32:1, a);
  assert_ge(s32:1, a);
  a
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeS32(-1));
}

TEST_F(BytecodeInterpreterTest, AssertGtFailSigned) {
  constexpr std::string_view kProgram = R"(
fn main() -> s32{
  let a = s32:-1;
  assert_gt(a, s32:1);
  a
}
)";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "main");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       HasSubstr("not greater than")));
}

TEST_F(BytecodeInterpreterTest, DestructuringNonConstantTupleWithRestOfTuple) {
  constexpr std::string_view kProgram = R"(
fn tuple_not_constant() -> u32 {
  let t = (u32:2, u8:3, u4:1);

  let (a, ..) = t;
  assert_eq(u32:2, a);
  a
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "tuple_not_constant"));
  EXPECT_EQ(value, InterpValue::MakeU32(2));
}

TEST_F(BytecodeInterpreterTest, TupleAssignsValues) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, y): (u32, s8) = (u32:7, s8:3);
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsMiddle) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, .., y) = (u32:7, u12:4, s8:3);
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsNone) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, .., y) = (u32:7, s8:3);
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTuplekSkipsNoneWithThree) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, y, .., z) = (u32:7, u12:4, s8:3);
  assert_eq(x, u32:7);
  assert_eq(y, u12:4);
  assert_eq(z, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsEnd) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, y, ..) = (u32:7, s8:3, u12:4);
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsManyAtEnd) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, y, ..) = (u32:7, s8:3, u12:4, u32:0);
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsManyInMiddle) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, .., y) = (u32:7, u8:3, u12:4, s8:3);
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsBeginning) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (.., x, y) = (u12:7, u8:3, u32:4, s8:3);
  assert_eq(x, u32:4);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleSkipsManyAtBeginning) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (.., x) = (u8:3, u12:4, u32:7);
  assert_eq(x, u32:7);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleNested) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, .., (.., y)) = (u32:7, u8:3, u18:5, (u12:4, u11:5, s8:3));
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleNestedSingleton) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, .., (y,)) = (u32:7, u8:3, (s8:3,));
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleIsLikeWildcard) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, .., (.., y)) = (u32:7, u18:5, (u12:4, s8:3));
  assert_eq(x, u32:7);
  assert_eq(y, s8:3);
}
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleDeeplyNested) {
  constexpr std::string_view kProgram = R"(
fn main() {
  let (x, y, .., ((.., z), .., d)) = (u32:7, u8:1,
                            ((u32:3, u64:4, uN[128]:5), u12:4, s8:3));
  assert_eq(x, u32:7);
  assert_eq(y, u8:1);
  assert_eq(z, uN[128]:5);
  }
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}

TEST_F(BytecodeInterpreterTest, RestOfTupleDeeplyNestedNonConstants) {
  constexpr std::string_view kProgram = R"(
fn main() {
  // Initial values
  let (xi, yi, zi): (u32, u8, uN[128]) = (u32:7, u8:1, uN[128]:5);
  let (x, y, .., ((.., z), .., d)) = (xi, yi,
                            ((u32:3, u64:4, zi), u12:4, s8:3));
  let (xx, yy, zz): (u32, u8, uN[128]) = (x, y, z);
  }
)";
  XLS_EXPECT_OK(Interpret(kProgram, "main"));
}
TEST_F(BytecodeInterpreterTest, DestructuringLet) {
  constexpr std::string_view kProgram = R"(
fn has_tuple_pattern() -> (u32, u64, uN[128]) {
  let (a, b, (c, d)) = (u4:0, u8:1, (u16:2, (u32:3, u64:4, uN[128]:5)));
  assert_eq(a, u4:0);
  assert_eq(b, u8:1);
  assert_eq(c, u16:2);
  assert_eq(d, (u32:3, u64:4, uN[128]:5));
  d
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "has_tuple_pattern"));

  ASSERT_TRUE(value.IsTuple());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t num_elements, value.GetLength());
  ASSERT_EQ(num_elements, 3);
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue element,
                           value.Index(InterpValue::MakeU32(0)));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 3);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(1)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 4);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(2)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 5);
}

TEST_F(BytecodeInterpreterTest, DestructuringLetWithRestOfTuple) {
  constexpr std::string_view kProgram = R"(
fn has_tuple_pattern() -> (u32, u64, uN[128]) {
  let (a, b, .., (c, .., d)) = (u4:0, u8:1, u9:2, u10:3, (u16:2, u17:2, (u32:3, u64:4, uN[128]:5)));
  assert_eq(a, u4:0);
  assert_eq(b, u8:1);
  assert_eq(c, u16:2);
  assert_eq(d, (u32:3, u64:4, uN[128]:5));
  d
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "has_tuple_pattern"));

  ASSERT_TRUE(value.IsTuple());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t num_elements, value.GetLength());
  ASSERT_EQ(num_elements, 3);
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue element,
                           value.Index(InterpValue::MakeU32(0)));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 3);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(1)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 4);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(2)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 5);
}

TEST_F(BytecodeInterpreterTest, DestructuringLetWithRestOfTupleSkipsZero) {
  constexpr std::string_view kProgram = R"(
fn has_tuple_pattern() -> (u32, u64, uN[128]) {
  let (a, b, .., (c, .., d)) = (u4:0, u8:1, (u16:2, (u32:3, u64:4, uN[128]:5)));
  assert_eq(a, u4:0);
  assert_eq(b, u8:1);
  assert_eq(c, u16:2);
  assert_eq(d, (u32:3, u64:4, uN[128]:5));
  d
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "has_tuple_pattern"));

  ASSERT_TRUE(value.IsTuple());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t num_elements, value.GetLength());
  ASSERT_EQ(num_elements, 3);
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue element,
                           value.Index(InterpValue::MakeU32(0)));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 3);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(1)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 4);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(2)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 5);
}

TEST_F(BytecodeInterpreterTest, ForWithRestOfTupleDestructuring) {
  constexpr std::string_view kProgram = R"(
fn sum_with_rest() -> u32 {
  let items = [(u32:1, u32:2, u32:3, u32:4), (u32:10, u32:20, u32:30, u32:40)];
  let (tail, ..) = for ((.., c, d), (acc, ..)) in items {
    (acc + c + d, u8:0, u16:0)
  }((u32:0, u8:1, u16:2));
  let middle = for ((a, .., d), acc) in items {
    acc + a + d
  }(u32:0);
  let head = for ((a, b, ..), acc) in items {
    acc + a + b
  }(u32:0);
  tail + middle + head
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "sum_with_rest"));
  EXPECT_THAT(value.GetBitValueUnsigned(), IsOkAndHolds(165));
}

TEST_F(BytecodeInterpreterTest, RunMatchArms) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32) -> u32 {
  match x {
    u32:42 => u32:64,
    u32:64 => u32:42,
    _ => x + u32:1
  }
})";

  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", {InterpValue::MakeU32(42)}));
  EXPECT_EQ(value, InterpValue::MakeU32(64)) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(
      value, Interpret(kProgram, "main", {InterpValue::MakeU32(64)}));
  EXPECT_EQ(value, InterpValue::MakeU32(42)) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(
      value, Interpret(kProgram, "main", {InterpValue::MakeU32(77)}));
  EXPECT_EQ(value, InterpValue::MakeU32(78)) << value.ToString();
}

TEST_F(BytecodeInterpreterTest, RunMatchArmsTuplePattern) {
  constexpr std::string_view kProgram = R"(
fn main(t: (u32, u32)) -> u32 {
  match t {
    (u32:42, u32:64) => u32:1,
    (u32:64, u32:42) => u32:2,
    _ => u32:3,
  }
})";

  auto tuple_one = InterpValue::MakeTuple(
      {InterpValue::MakeU32(42), InterpValue::MakeU32(64)});
  auto tuple_two = InterpValue::MakeTuple(
      {InterpValue::MakeU32(64), InterpValue::MakeU32(42)});
  auto tuple_three = InterpValue::MakeTuple(
      {InterpValue::MakeU32(64), InterpValue::MakeU32(64)});
  auto tuple_four = InterpValue::MakeTuple(
      {InterpValue::MakeU32(42), InterpValue::MakeU32(42)});

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "main", {tuple_one}));
  EXPECT_EQ(value, InterpValue::MakeU32(1)) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple_two}));
  EXPECT_EQ(value, InterpValue::MakeU32(2)) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple_three}));
  EXPECT_EQ(value, InterpValue::MakeU32(3)) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple_four}));
  EXPECT_EQ(value, InterpValue::MakeU32(3)) << value.ToString();
}

TEST_F(BytecodeInterpreterTest, RunMatchArmIrrefutablePattern) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32) -> u32 {
  match x {
    u32:42 => u32:64,
    y => y + u32:1,
    _ => u32:128,
  }
})";

  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", {InterpValue::MakeU32(42)}));
  EXPECT_EQ(value, InterpValue::MakeU32(64)) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(
      value, Interpret(kProgram, "main", {InterpValue::MakeU32(43)}));
  EXPECT_EQ(value, InterpValue::MakeU32(44)) << value.ToString();
}

TEST_F(BytecodeInterpreterTest, RunMatchNoTrailingWildcard) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32) -> u32 {
  match x {
    y => y + u32:1,
  }
})";

  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main", {InterpValue::MakeU32(1)}));
  EXPECT_EQ(value, InterpValue::MakeU32(2));
}

TEST_F(BytecodeInterpreterTest, RunMatchNoMatch) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32) -> u32 {
  match x {
    u32:1 => u32:2,
  }
})";

  absl::StatusOr<InterpValue> value =
      Interpret(kProgram, "main", {InterpValue::MakeU32(2)});

  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Match patterns are not exhaustive")));
}

TEST_F(BytecodeInterpreterTest, RunMatchWithNameRefs) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32, y: u32, z: u32) -> u32 {
  match x {
    y => x + y,
    z => x + z,
    _ => u32:0xdeadbeef,
  }
}
)";

  InterpValue one(InterpValue::MakeU32(1));
  InterpValue two(InterpValue::MakeU32(2));
  InterpValue three(InterpValue::MakeU32(3));
  InterpValue four(InterpValue::MakeU32(4));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "main", {one, one, two}));
  EXPECT_EQ(value, two) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {two, one, two}));
  EXPECT_EQ(value, four) << value.ToString();

  XLS_ASSERT_OK_AND_ASSIGN(value,
                           Interpret(kProgram, "main", {three, one, two}));
  EXPECT_EQ(value, InterpValue::MakeU32(0xdeadbeef)) << value.ToString();
}

TEST_F(BytecodeInterpreterTest, RunMatchWithRestOfTuple) {
  constexpr std::string_view kProgram = R"(
fn main(x: (u32, u32, u32, u32)) -> u32 {
  match x {
    (.., u32:1, y) => y,
    (u32:2, y, ..) => y,
    (u32:3, .., y) => y,
    (u32:4, .., y, _) => y,
    _ => u32:0xdeadbeef,
  }
}
)";

  InterpValue one(InterpValue::MakeU32(1));
  InterpValue two(InterpValue::MakeU32(2));
  InterpValue three(InterpValue::MakeU32(3));
  InterpValue four(InterpValue::MakeU32(4));

  // 1, 1, 1, 3 should return 3 (.., 1, y)
  auto tuple = InterpValue::MakeTuple({one, one, one, three});
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, three);

  // 2, 3, 4, 1 should return 3 (2, y, ..)
  tuple = InterpValue::MakeTuple({two, three, four, one});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, three);

  //  3, 4, 1, 2 should return 2 (3, .., y)
  tuple = InterpValue::MakeTuple({three, four, one, two});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, two);

  //  4, 1, 2, 3 should return 2 (4, .., y, _)
  tuple = InterpValue::MakeTuple({four, one, two, three});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, two);

  // 1, 1, 2, 3 should match none.
  tuple = InterpValue::MakeTuple({one, one, two, three});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, InterpValue::MakeU32(0xdeadbeef));
}

TEST_F(BytecodeInterpreterTest, RunMatchWithTupleOfTuples) {
  constexpr std::string_view kProgram = R"(
fn main(x: (u32, (u32, u32, u32), u32, u32)) -> u32 {
  match x {
    (.., u32:1, a) => a,
    (u32:2, (u32:0, _, b), ..) => b,
    (u32:3, (.., c), ..) => c,
    (u32:4, d, ..) => d.0,
    _ => u32:0xdeadbeef,
  }
}
)";

  InterpValue zero(InterpValue::MakeU32(0));
  InterpValue one(InterpValue::MakeU32(1));
  InterpValue two(InterpValue::MakeU32(2));
  InterpValue three(InterpValue::MakeU32(3));
  InterpValue four(InterpValue::MakeU32(4));

  // 1, 1, 1, 3 should return 3: matches on (.., u32:1, y) => y
  auto tuple = InterpValue::MakeTuple({one, one, one, three});
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, three);

  // 2, (0, 3, 4), 0, 0 should return 4:
  // matches on (u32:2, (u32:0, _, b), ..) => b
  tuple = InterpValue::MakeTuple(
      {two, InterpValue::MakeTuple({zero, three, four}), zero, zero});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, four);

  // 3, (0, 3, 4), 2, 2 should return 4: matches on (u32:3, (.., b), ..) => b
  tuple = InterpValue::MakeTuple(
      {two, InterpValue::MakeTuple({zero, three, four}), two, two});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, four);

  // 4, (2, 3, 4), 4, 4 should return 2: matches on (u32:4, z, ..) => z.0
  tuple = InterpValue::MakeTuple(
      {four, InterpValue::MakeTuple({two, three, four}), four, four});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, two);

  // 0, (2, 3, 4), 4, 4 should return 0xdeadbeef, no match.
  tuple = InterpValue::MakeTuple(
      {zero, InterpValue::MakeTuple({two, three, four}), four, four});
  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main", {tuple}));
  EXPECT_EQ(value, InterpValue::MakeU32(0xdeadbeef));
}

TEST_F(BytecodeInterpreterTest, RunTernaryConsequent) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  if true { u32:42 } else { u32:64 }
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(42)) << value.ToString();
}

TEST_F(BytecodeInterpreterTest, RunTernaryAlternate) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  if false { u32:42 } else { u32:64 }
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, InterpValue::MakeU32(64)) << value.ToString();
}

TEST_F(BytecodeInterpreterTest, BinopAnd) {
  constexpr std::string_view kProgram = R"(
fn do_and() -> u32 {
  let a = u32:0xa5a5a5a5;
  let b = u32:0xffffffff;
  a & b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_and"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, uint64_t{0xa5a5a5a5});
}

TEST_F(BytecodeInterpreterTest, BinopConcat) {
  constexpr std::string_view kProgram = R"(
fn do_concat() -> u64 {
  let a = u32:0xa5a5a5a5;
  let b = u32:0xffffffff;
  a ++ b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_concat"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, uint64_t{0xa5a5a5a5ffffffff});
}

TEST_F(BytecodeInterpreterTest, BinopDiv) {
  constexpr std::string_view kProgram = R"(
fn do_div() -> u32 {
  let a = u32:0x84208420;
  let b = u32:0x4;
  a / b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_div"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x21082108);
}

TEST_F(BytecodeInterpreterTest, BinopMul) {
  constexpr std::string_view kProgram = R"(
fn do_mul() -> u32 {
  let a = u32:0x21082108;
  let b = u32:0x4;
  a * b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_mul"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x84208420);
}

TEST_F(BytecodeInterpreterTest, BinopOr) {
  constexpr std::string_view kProgram = R"(
fn do_or() -> u32 {
  let a = u32:0xa5a5a5a5;
  let b = u32:0x5a5a5a5a;
  a | b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_or"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0xffffffff);
}

TEST_F(BytecodeInterpreterTest, BinopShll) {
  constexpr std::string_view kProgram = R"(
fn do_shll() -> u32 {
  let a = u32:0x21082108;
  let b = u32:0x2;
  a << b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_shll"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x84208420);
}

TEST_F(BytecodeInterpreterTest, BinopShra) {
  constexpr std::string_view kProgram = R"(
fn do_shrl() -> s32 {
  let a = s32:-128;
  let b = u32:2;
  a >> b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_shrl"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_val, bits.ToInt64());
  EXPECT_EQ(int_val, -32);
}

TEST_F(BytecodeInterpreterTest, BinopShrl) {
  constexpr std::string_view kProgram = R"(
fn do_shrl() -> u32 {
  let a = u32:0x84208420;
  let b = u32:0x2;
  a >> b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_shrl"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x21082108);
}

TEST_F(BytecodeInterpreterTest, BinopSub) {
  constexpr std::string_view kProgram = R"(
fn do_sub() -> u32 {
  let a = u32:0xa5a5a5a5;
  let b = u32:0x5a5a5a5a;
  a - b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_sub"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x4b4b4b4b);
}

TEST_F(BytecodeInterpreterTest, BinopXor) {
  constexpr std::string_view kProgram = R"(
fn do_xor() -> u32 {
  let a = u32:0xa5a5ffff;
  let b = u32:0x5a5affff;
  a ^ b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "do_xor"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0xffff0000);
}

TEST_F(BytecodeInterpreterTest, Unops) {
  constexpr std::string_view kProgram = R"(
fn unops() -> s32 {
  let a = s32:1;
  let b = !a;
  -b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "unops"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x2);
}

TEST_F(BytecodeInterpreterTest, CreateArray) {
  constexpr std::string_view kProgram = R"(
fn arrays() -> u32[3] {
  let a = u32:32;
  u32[3]:[u32:0, u32:1, a]
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "arrays"));
  ASSERT_TRUE(value.IsArray());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t num_elements, value.GetLength());
  ASSERT_EQ(num_elements, 3);
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue element,
                           value.Index(InterpValue::MakeU32(0)));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 0);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(1)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 1);

  XLS_ASSERT_OK_AND_ASSIGN(element, value.Index(InterpValue::MakeU32(2)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 32);
}

TEST_F(BytecodeInterpreterTest, IndexArray) {
  constexpr std::string_view kProgram = R"(
fn index_array() -> u32 {
  let a = u32[3]:[0, 1, 2];
  let b = bits[32][3]:[3, 4, 5];

  a[u32:0] + b[u32:1]
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "index_array"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToInt64());
  EXPECT_EQ(int_value, 4);
}

TEST_F(BytecodeInterpreterTest, IndexTuple) {
  constexpr std::string_view kProgram = R"(
fn index_tuple() -> u32 {
  let a = (u32:0, (u32:1, u32:2));
  let b = ((u32:3, (u32:4,)), u32:5);

  a.1.1 + b.0.1.0
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "index_tuple"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToInt64());
  EXPECT_EQ(int_value, 6);
}

TEST_F(BytecodeInterpreterTest, SimpleBitSlice) {
  constexpr std::string_view kProgram = R"(
fn simple_slice() -> u16 {
  let a = u32:0xdeadbeef;
  a[16:32]
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "simple_slice"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToUint64());
  EXPECT_EQ(int_value, 0xdead);
}

// Tests a slice from the start: a[-x:].
TEST_F(BytecodeInterpreterTest, NegativeStartSlice) {
  constexpr std::string_view kProgram = R"(
fn negative_start_slice() -> u16 {
  let a = u32:0xdeadbeef;
  a[-16:]
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "negative_start_slice"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToUint64());
  EXPECT_EQ(int_value, 0xdead);
}

// Tests a slice from the end: a[:-x].
TEST_F(BytecodeInterpreterTest, NegativeEndSlice) {
  constexpr std::string_view kProgram = R"(
fn negative_end_slice() -> u16 {
  let a = u32:0xdeadbeef;
  a[:-16]
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "negative_end_slice"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToUint64());
  EXPECT_EQ(int_value, 0xbeef);
}

// https://github.com/google/xls/issues/1784 -- note that the size of a slice
// can never be negative, but the bytecode interpreter can have inflated
// expectations that don't line up with what the type checker will accept. This
// test is to ensure that we don't crash when we encounter this case.
TEST_F(BytecodeInterpreterTest, NegativeSizeSlice) {
  constexpr std::string_view kProgram = R"(
fn negative_size_slice() -> bits[0] {
  (u32:0x42)[5:3]
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "negative_size_slice"));
  ASSERT_TRUE(value.IsUBits());
  const Bits& bits = value.GetBitsOrDie();
  EXPECT_EQ(bits.bit_count(), 0);
  EXPECT_EQ(bits.ToUint64().value(), 0);
}

TEST_F(BytecodeInterpreterTest, WidthSlice) {
  constexpr std::string_view kProgram = R"(
fn width_slice() -> s16 {
  let a = u32:0xdeadbeef;
  a[u32:8 +: s16]
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "width_slice"));
  ASSERT_TRUE(value.IsBits());
  ASSERT_TRUE(value.IsSigned());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToUint64());
  EXPECT_EQ(int_value, 0xadbe);
}

// Makes sure we properly handle an OOB width slice and don't leave an extra
// value on the stack.
TEST_F(BytecodeInterpreterTest, OobWidthSlice) {
  constexpr std::string_view kProgram = R"(
fn oob_slicer(a: u32) -> (u32, u32) {
  let b = u32:0xfeedf00d;
  let c = uN[128]:0xffffffffffffffffffffffffffffffff;
  let d = (u32:0xffffffff)[c +: u16];
  (a, b)
}

fn oob_width_slice() -> (u32, u32)[4] {
  let a = u32[4]:[u32:0, u32:1, u32:2, u32:3];
  map(a, oob_slicer)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result,
                           Interpret(kProgram, "oob_width_slice"));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* array_elements,
                           result.GetValues());
  for (int i = 0; i < array_elements->size(); i++) {
    XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* tuple_elements,
                             array_elements->at(i).GetValues());
    XLS_ASSERT_OK_AND_ASSIGN(uint64_t value,
                             tuple_elements->at(0).GetBitValueViaSign());
    EXPECT_EQ(value, i);
    XLS_ASSERT_OK_AND_ASSIGN(value, tuple_elements->at(1).GetBitValueViaSign());
    EXPECT_EQ(value, 0xfeedf00d);
  }
}

TEST_F(BytecodeInterpreterTest, SignedOobWidthSlice) {
  constexpr std::string_view kProgram = R"(
fn add_to_slice(start: uN[65]) -> s8 {
  let x = u32:0xffffffff;
  x[start+:s8] + s8:1
})";

  const InterpValue one = InterpValue::MakeSBits(8, 1);
  EXPECT_THAT(
      Interpret(kProgram, "add_to_slice", {InterpValue::MakeUBits(65, 32)}),
      IsOkAndHolds(one));
  const InterpValue wide_start =
      InterpValue::MakeUnsigned(Bits::PowerOfTwo(64, 65));
  EXPECT_THAT(Interpret(kProgram, "add_to_slice", {wide_start}),
              IsOkAndHolds(one));
}

TEST_F(BytecodeInterpreterTest, WidthSliceWithZext) {
  constexpr std::string_view kProgram = R"(
fn width_slice() -> u32 {
  let a = u32:0xdeadbeef;
  a[u32:16 +: u32]
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "width_slice"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_value, value.GetBitsOrDie().ToUint64());
  EXPECT_EQ(int_value, 0x0000dead);
}

// Tests a slice from both ends: a[-x:-y].
TEST_F(BytecodeInterpreterTest, BothNegativeSlice) {
  constexpr std::string_view kProgram = R"(
fn both_negative_slice() -> u8 {
  let a = u32:0xdeadbeef;
  a[-16:-8]
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "both_negative_slice"));
  ASSERT_TRUE(value.IsBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitsOrDie().ToUint64());
  EXPECT_EQ(int_value, 0xad);
}

TEST_F(BytecodeInterpreterTest, CastBitsExtend) {
  constexpr std::string_view kProgram = R"(
fn cast_extend() -> u32 {
  let a = u16:0xa5a5;
  let b = s16:0x8000;
  a as u32 + ((b as s32) as u32)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_extend"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x25a5);
}

TEST_F(BytecodeInterpreterTest, CastBitsSignExtend) {
  constexpr std::string_view kProgram = R"(
fn cast_sign_extend() -> s32 {
  let a = s16:0xffff;
  a as s32
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_sign_extend"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToInt64());
  EXPECT_EQ(int_val, -1);
}

TEST_F(BytecodeInterpreterTest, CastBitsShrink) {
  constexpr std::string_view kProgram = R"(
fn cast_shrink() -> u16 {
  let a = u32:0x0000a5a5;
  let b = s32:0x8fff5a5a;
  a as u16 + b as u16
})";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_shrink"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0xffff);
}

TEST_F(BytecodeInterpreterTest, CastArrayToBits) {
  constexpr std::string_view kProgram = R"(
fn cast_array_to_bits() -> u32 {
  let a = u8[4]:[0xc, 0xa, 0xf, 0xe];
  a as u32
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_array_to_bits"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x0c0a0f0e);
}

TEST_F(BytecodeInterpreterTest, CastBitsToArray) {
  constexpr std::string_view kProgram = R"(
fn cast_bits_to_array() -> u8 {
  let a = u32:0x0c0a0f0e;
  let b = a as u8[4];
  b[u32:2]
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_bits_to_array"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 0x0f);
}

TEST_F(BytecodeInterpreterTest, CastEnumToBits) {
  constexpr std::string_view kProgram = R"(enum MyEnum : u3 {
  VAL_0 = 0,
  VAL_1 = 1,
  VAL_2 = 2,
  VAL_3 = 3,
}

fn cast_enum_to_bits() -> u3 {
  let a = MyEnum::VAL_3;
  a as u3
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_enum_to_bits"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 3);
}

TEST_F(BytecodeInterpreterTest, CastEnumSignExtendToBits) {
  constexpr std::string_view kProgram = R"(enum MyEnum : s3 {
  VAL_0 = 0,
}

struct EnumInStruct {
  e: MyEnum,
}

fn cast_enum_to_bits() -> s32 {
  let foo = zero!<EnumInStruct>();
  let a = (foo.e as s32) - s32:1;
  a
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_enum_to_bits"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_val, bits.ToInt64());
  EXPECT_EQ(int_val, -1);
}

TEST_F(BytecodeInterpreterTest, CastBitsToEnum) {
  constexpr std::string_view kProgram = R"(enum MyEnum : u3 {
  VAL_0 = 0,
  VAL_1 = 1,
  VAL_2 = 2,
  VAL_3 = 3,
}

fn cast_bits_to_enum() -> MyEnum {
  let a = u3:2;
  a as MyEnum
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "cast_bits_to_enum"));
  InterpValue::EnumData enum_data = value.GetEnumData().value();
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, enum_data.value.ToUint64());
  EXPECT_EQ(int_val, 2);
}

TEST_F(BytecodeInterpreterTest, CastWithMissingData) {
  constexpr std::string_view kProgram = R"(enum MyEnum : u3 {
  VAL_0 = 0,
  VAL_1 = 1,
  VAL_2 = 2,
  VAL_3 = 3,
}

fn cast_bits_to_enum() -> MyEnum {
  let a = u3:2;
  a as MyEnum
})";

  auto import_data = CreateImportDataForTest();
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm, ParseAndTypecheckOrPrintError(
                                                     kProgram, &import_data));

  XLS_ASSERT_OK_AND_ASSIGN(
      Function * f, tm.module->GetMemberOrError<Function>("cast_bits_to_enum"));
  ASSERT_TRUE(f != nullptr);
  XLS_ASSERT_OK_AND_ASSIGN(
      std::unique_ptr<BytecodeFunction> bf,
      BytecodeEmitter::Emit(&import_data, tm.type_info, *f, ParametricEnv()));

  // Get a modifiable copy of the bytecodes.
  std::vector<Bytecode> bytecodes = bf->CloneBytecodes();

  // Clear out the data element of the last bytecode, the cast op.
  bytecodes[bytecodes.size() - 1] = Bytecode(Span::Fake(), Bytecode::Op::kCast);
  XLS_ASSERT_OK_AND_ASSIGN(bf,
                           BytecodeFunction::Create(f->owner(), f, tm.type_info,
                                                    std::move(bytecodes)));
  absl::StatusOr<InterpValue> result =
      BytecodeInterpreter::Interpret(&import_data, bf.get(), {});
  EXPECT_THAT(result.status(),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("Cast op requires Type data.")));
}

TEST_F(BytecodeInterpreterTest, Params) {
  constexpr std::string_view kProgram = R"(
fn has_params(x: u32, y: u64) -> u48 {
  let a = u48:100;
  let x = x as u48 + a;
  let y = x + y as u48;
  x + y
})";

  std::vector<InterpValue> params;
  params.push_back(InterpValue::MakeU32(1));
  params.push_back(InterpValue::MakeU64(10));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "has_params", params));

  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 212);
}

TEST_F(BytecodeInterpreterTest, SimpleFnCall) {
  constexpr std::string_view kProgram = R"(
fn callee(x: u32, y: u32) -> u32 {
  x + y
}

fn caller() -> u32{
  let a = u32:100;
  let b = u32:200;
  callee(a, b)
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "caller"));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 300);
}

TEST_F(BytecodeInterpreterTest, NestedFnCalls) {
  constexpr std::string_view kProgram = R"(
fn callee_callee(x: u32) -> u32 {
  x + u32:100
}

fn callee(x: u32, y: u32) -> u32 {
  x + callee_callee(y)
}

fn caller(a: u32) -> u32{
  let b = u32:200;
  callee(a, b)
})";

  std::vector<InterpValue> params;
  params.push_back(InterpValue::MakeU32(100));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "caller", params));

  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t int_val, bits.ToUint64());
  EXPECT_EQ(int_val, 400);
}

TEST_F(BytecodeInterpreterTest, NormalFunctionCallsTestUtility) {
  constexpr std::string_view kProgram = R"(
#[cfg(test)]
fn callee(x: u32, y: u32) -> u32 {
  x + y
}

fn caller() -> u32{
  let a = u32:100;
  let b = u32:200;
  callee(a, b)
})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "caller");
  EXPECT_THAT(
      value.status(),
      StatusIs(
          absl::StatusCode::kInvalidArgument,
          HasSubstr(
              "Test utility function 'callee' can only be called from tests")));
}

TEST_F(BytecodeInterpreterTest, SimpleParametric) {
  constexpr std::string_view kProgram = R"(
fn foo<N: u32>(x: uN[N]) -> uN[N] {
  x * x
}

fn main() -> u32 {
  let a = foo<u32:16>(u16:4);
  let b = foo(u32:8);
  a as u32 + b
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 80);
}

TEST_F(BytecodeInterpreterTest, NestedParametric) {
  constexpr std::string_view kProgram = R"(
fn second<N: u32, M: u32, O: u32>(x: uN[N], y: uN[M]) -> uN[O] {
  x as uN[O] + y as uN[O]
}

fn first<N:u32>(x: uN[N]) -> uN[N] {
  second<N, u32:48, u32:64>(x, u48:7) as uN[N]
}

fn main() -> u32 {
  first(u32:5)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 12);
}

TEST_F(BytecodeInterpreterTest, ParametricStruct) {
  constexpr std::string_view kProgram = R"(
struct MyStruct<N: u32, M: u32 = {N * u32:2}> {
  x: uN[N],
  y: uN[M]
}

fn foo<N: u32, M: u32>(x: MyStruct<N, M>) -> u32 {
  x.x as u32 + x.y as u32
}

fn main() -> u32 {
  foo(MyStruct { x: u16:100, y: u32:200 })
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 300);
}

TEST_F(BytecodeInterpreterTest, BuiltinBitSliceUpdate) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  bit_slice_update(u32:0xbeefbeef, u32:16, u32:0xdead)
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0xdeadbeef);
}

TEST_F(BytecodeInterpreterTest, BuiltinCeilLog2) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  ceillog2(u32:0xdeadbeef)
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 32);
}

TEST_F(BytecodeInterpreterTest, BuiltinClz) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  clz(u32:0xbeef)
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 16);
}

TEST_F(BytecodeInterpreterTest, BuiltinCtz) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  ctz(u32:0xbeef0000)
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 16);
}

TEST_F(BytecodeInterpreterTest, BuiltinOneHot) {
  constexpr std::string_view kProgram = R"(
fn main() -> u8 {
  let input = u3:0x5;
  let r0 = one_hot(input, false);
  let r1 = one_hot(input, true);
  r0 ++ r1
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0x41);
}

TEST_F(BytecodeInterpreterTest, BuiltinOneHotSel) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  let cases = u32[8]:[u32:0x1, u32:0x20, u32:0x300, u32:0x4000,
                      u32:0x50000, u32:0x600000, u32:0x7000000, u32:0x80000000];
  let selector = u8:0xaa;
  one_hot_sel(selector, cases)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0x80604020);
}

TEST_F(BytecodeInterpreterTest, BuiltinPrioritySel) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  let cases = u32[8]:[u32:0x1, u32:0x20, u32:0x300, u32:0x4000,
                      u32:0x50000, u32:0x600000, u32:0x7000000, u32:0x80000000];
  let selector = u8:0xaa;
  let default_value = u32:0xdeadbeef;
  priority_sel(selector, cases, default_value)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0x00000020);
}

TEST_F(BytecodeInterpreterTest, BuiltinPrioritySelUsesDefault) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  let cases = u32[8]:[u32:0x1, u32:0x20, u32:0x300, u32:0x4000,
                      u32:0x50000, u32:0x600000, u32:0x7000000, u32:0x80000000];
  let selector = u8:0x0;
  let default_value = u32:0xdeadbeef;
  priority_sel(selector, cases, default_value)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0xdeadbeef);
}

TEST_F(BytecodeInterpreterTest, BuiltinRange) {
  if (kDefaultTypeInferenceVersion == TypeInferenceVersion::kVersion2) {
    // The range() builtin is deprecated and no longer supported in TIv2.
    return;
  }

  constexpr std::string_view kProgram = R"(
fn main() -> u32[5] {
  range(u32:100, u32:105)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* elements,
                           value.GetValues());
  EXPECT_EQ(elements->size(), 5);
  for (int i = 0; i < elements->size(); i++) {
    XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value,
                             elements->at(i).GetBitValueViaSign());
    EXPECT_EQ(int_value, i + 100);
  }
}

TEST_F(BytecodeInterpreterTest,
       BuiltinArraySizeWithUserDefinedParametricOperand) {
  constexpr std::string_view kProgram = R"(
fn make_u32_array<N: u32>() -> u32[N] { zero!<u32[N]>() }

fn u32_array_size<N: u32>() -> u32 { array_size(make_u32_array<N>()) }

fn main() -> u32 {
    u32_array_size<u32:1>() + u32_array_size<u32:2>()
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 3);
}

TEST_F(BytecodeInterpreterTest, BuiltinGate) {
  constexpr std::string_view kProgram = R"(
fn main(p: bool, x: u32) -> u32 {
  gate!(p, x)
})";
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue value,
      Interpret(kProgram, "main",
                {InterpValue::MakeBool(true), InterpValue::MakeU32(0xbeef)}));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0xbeef);

  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main",
                                            {InterpValue::MakeBool(false),
                                             InterpValue::MakeU32(0xbeef)}));
  XLS_ASSERT_OK_AND_ASSIGN(int_value, value.GetBitValueViaSign());
  EXPECT_EQ(int_value, 0x0);
}

TEST_F(BytecodeInterpreterTest, BuiltinSMulp) {
  constexpr std::string_view kProgram = R"(
fn main(x: s10, y: s10) -> s10 {
  let mulp = smulp(x, y);
  let sum: u10 = mulp.0 + mulp.1;
  sum as s10
})";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "main",
                                     {InterpValue::MakeSBits(10, 3),
                                      InterpValue::MakeSBits(10, -5)}));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  EXPECT_THAT(bits.ToInt64(), IsOkAndHolds(-15));

  XLS_ASSERT_OK_AND_ASSIGN(value, Interpret(kProgram, "main",
                                            {InterpValue::MakeSBits(10, 511),
                                             InterpValue::MakeSBits(10, -5)}));
  XLS_ASSERT_OK_AND_ASSIGN(bits, value.GetBits());
  EXPECT_THAT(bits.ToInt64(), IsOkAndHolds(-507));
}

TEST_F(BytecodeInterpreterTest, BuiltinUMulp) {
  constexpr std::string_view kProgram = R"(
fn main(x: u10, y: u10) -> u10 {
  let mulp = umulp(x, y);
  mulp.0 + mulp.1
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value,
                           Interpret(kProgram, "main",
                                     {InterpValue::MakeUBits(10, 3),
                                      InterpValue::MakeUBits(10, 5)}));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, value.GetBits());
  EXPECT_THAT(bits.ToInt64(), IsOkAndHolds(15));

  XLS_ASSERT_OK_AND_ASSIGN(value,
                           Interpret(kProgram, "main",
                                     {InterpValue::MakeUBits(10, 1023),
                                      InterpValue::MakeUBits(10, 1000)}));
  XLS_ASSERT_OK_AND_ASSIGN(bits, value.GetBits());
  EXPECT_THAT(bits.ToInt64(), IsOkAndHolds(24));
}

TEST_F(BytecodeInterpreterTest, RangeExpr) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32[8] {
  u32:8..u32:16
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* elements,
                           value.GetValues());
  EXPECT_EQ(elements->size(), 8);
  for (int i = 0; i < elements->size(); i++) {
    XLS_ASSERT_OK_AND_ASSIGN(int64_t int_value,
                             elements->at(i).GetBitValueViaSign());
    EXPECT_EQ(int_value, i + 8);
  }
}

TEST_F(BytecodeInterpreterTest, RangeExprEmpty) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32[0] {
  u32:100..u32:100
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* elements,
                           value.GetValues());
  EXPECT_EQ(elements->size(), 0);
}

TEST_F(BytecodeInterpreterTest, TypeMaxExprU7) {
  constexpr std::string_view kProgram = R"(
fn main() -> u7 {
  u7::MAX
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_THAT(value.GetBitValueViaSign(), IsOkAndHolds(0x7f));
}

TEST_F(BytecodeInterpreterTest, TypeMaxExprS7) {
  constexpr std::string_view kProgram = R"(
fn main() -> s3 {
  s3::MAX
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_THAT(value.GetBitValueViaSign(), IsOkAndHolds(3));
}

TEST_F(BytecodeInterpreterTest, TypeMaxExprTypeAlias) {
  constexpr std::string_view kProgram = R"(
type MyU9 = uN[9];
fn main() -> MyU9 {
  MyU9::MAX
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_THAT(value.GetBitValueViaSign(), IsOkAndHolds(0x1ff));
}

TEST_F(BytecodeInterpreterTest, MultipleExpressionStatements) {
  constexpr std::string_view kProgram = R"(
fn main() -> u32 {
  u32:42;
  u32:64
})";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_THAT(value.GetBitValueViaSign(), IsOkAndHolds(64));
}

TEST_F(BytecodeInterpreterTest, ForWithCover) {
  constexpr std::string_view kProgram = R"(
struct SomeStruct {
  some_bool: bool
}

fn f(s: SomeStruct) {
  for  (_, _) in u32:0..u32:4 {
    cover!("whee", s.some_bool);
  }(())
}

fn main() {
  f(SomeStruct{some_bool: true})
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_TRUE(value.IsUnit());
}

TEST_F(BytecodeInterpreterTest, BuiltinCoverInFn) {
  constexpr std::string_view kProgram = R"(
fn main(cond: bool) -> () {
  let () = cover!("first_label", cond);
  cover!("second_label", !cond)
}
)";
  EXPECT_THAT(Interpret(kProgram, "main", {InterpValue::MakeBool(true)}),
              IsOkAndHolds(InterpValue::MakeUnit()));
  EXPECT_THAT(Interpret(kProgram, "main", {InterpValue::MakeBool(false)}),
              IsOkAndHolds(InterpValue::MakeUnit()));
}

TEST_F(BytecodeInterpreterTest, RunBuiltinCoverStackOrder) {
  FileTable file_table;
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue label,
                           InterpValue::MakeArray({InterpValue::MakeU8('o'),
                                                   InterpValue::MakeU8('k')}));
  Bytecode call_op(kFakeSpan, Bytecode::Op::kCall);

  InterpreterStack valid_stack = InterpreterStack::CreateForTest(
      file_table, {label, InterpValue::MakeBool(true)});
  XLS_ASSERT_OK(RunBuiltinCover(call_op, valid_stack));
  EXPECT_THAT(valid_stack.Pop(), IsOkAndHolds(InterpValue::MakeUnit()));
  EXPECT_TRUE(valid_stack.empty());

  InterpreterStack swapped_stack = InterpreterStack::CreateForTest(
      file_table, {InterpValue::MakeBool(true), label});
  EXPECT_THAT(RunBuiltinCover(call_op, swapped_stack),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST_F(BytecodeInterpreterTest, AssertEqStructs) {
  constexpr std::string_view kProgram = R"(
struct InnerStruct {
    x: u32,
    y: u32,
}

struct MyStruct {
    a: u32,
    b: u16[4],
    c: InnerStruct,
}

fn doomed() {
    let a = MyStruct {
        a: u32:0,
        b: u16[4]:[u16:1, u16:2, u16:3, u16:4],
        c: InnerStruct {
            x: u32:5,
            y: u32:6,
        }
    };

    let b = MyStruct {
        a: u32:7,
        b: u16[4]:[u16:8, ...],
        c: InnerStruct {
            x: u32:12,
            y: u32:13,
        }
    };

    assert_eq(a, b)
})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       HasSubstr(R"(lhs and rhs were not equal:
  MyStruct {
<     a: u32:0,
>     a: u32:7,
      b: [
<         u16:1,
>         u16:8,
<         u16:2,
>         u16:8,
<         u16:3,
>         u16:8,
<         u16:4
>         u16:8
      ],
      c: InnerStruct {
<         x: u32:5,
>         x: u32:12,
<         y: u32:6
>         y: u32:13
      }
  })")));
}

TEST_F(BytecodeInterpreterTest, AssertEqTheStructFromIssue828) {
  constexpr std::string_view kProgram = R"(
struct S {
  a: u32,
  b: u32,
  c: u32,
  d: u32,
  e: u32,
  f: u32,
  g: u32,
  h: u32,
  i: u32,
  j: u32,
}

fn doomed() {
  let _ = assert_eq(
    S {
      a: u32: 42,
      b: u32: 42,
      c: u32: 142,
      d: u32: 142,
      e: u32: 42,
      f: u32: 42,
      g: u32: 42,
      h: u32: 42,
      i: u32: 242,
      j: u32: 42,
    },
    S {
      a: u32: 42,
      b: u32: 42,
      c: u32: 142,
      d: u32: 42,
      e: u32: 42,
      f: u32: 42,
      g: u32: 242,
      h: u32: 242,
      i: u32: 42,
      j: u32: 42,
    });
} )";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       AllOf(HasSubstr("were not equal"),
                                             HasSubstr(
                                                 R"(lhs and rhs were not equal:
  S {
      a: u32:42,
      b: u32:42,
      c: u32:142,
<     d: u32:142,
>     d: u32:42,
      e: u32:42,
      f: u32:42,
<     g: u32:42,
>     g: u32:242,
<     h: u32:42,
>     h: u32:242,
<     i: u32:242,
>     i: u32:42,
      j: u32:42
  })"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqArray) {
  constexpr std::string_view kProgram = R"(
fn doomed() {
    let a = u32[4]: [1, 2, 3, 4];
    assert_eq(a, u32[4]:[1, 20, 3, 4])})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(
      value.status(),
      StatusIs(absl::StatusCode::kInternal,
               AllOf(HasSubstr("were not equal"), HasSubstr("<     u32:2"),
                     HasSubstr(">     u32:20"),
                     HasSubstr("first differing index: 1"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqArrayPreservesSemanticSumFormatting) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u8),
}

fn doomed() {
  assert_eq([Option::None, Option::Some(u8:7)],
            [Option::None, Option::Some(u8:9)]);
})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       AllOf(HasSubstr("first differing index: 1"),
                             HasSubstr("Option::Some(u8:7)"),
                             HasSubstr("Option::Some(u8:9)"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqTuple) {
  constexpr std::string_view kProgram = R"(
fn doomed() {
    let a = (u32:1, u32:42, u10:4);
    assert_eq(a, (u32:100, u32:42, u10:4))})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       AllOf(HasSubstr("were not equal"),
                                             HasSubstr("<     u32:1"),
                                             HasSubstr(">     u32:100"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqArraysOfStructs) {
  constexpr std::string_view kProgram = R"(
struct InnerStruct {
    x: u32,
    y: u32,
}

struct MyStruct {
    c: InnerStruct[2],
}

fn doomed() {
    let a = MyStruct {
        c: InnerStruct[2]:[
            InnerStruct {
                x: u32:1,
                y: u32:2,
            },
            InnerStruct {
                x: u32:3,
                y: u32:4,
            }
        ],
    };
    let b = MyStruct {
        c: InnerStruct[2]:[
            InnerStruct {
                x: u32:5,
                y: u32:6,
            },
            InnerStruct {
                x: u32:7,
                y: u32:8,
            },
        ],
    };

    assert_eq(a, b)
})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       AllOf(HasSubstr("were not equal"),
                                             HasSubstr(R"(MyStruct {
      c: [
          InnerStruct {
<             x: u32:1,
>             x: u32:5,
<             y: u32:2
>             y: u32:6
          },
          InnerStruct {
<             x: u32:3,
>             x: u32:7,
<             y: u32:4
>             y: u32:8
          }
      ]
  })"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqEnums) {
  constexpr std::string_view kProgram = R"(
enum Flowers : u24 {
    ROSES = u24:0xFF007F,
    VIOLETS = u24:0xEE82EE,
}

fn doomed() {
    let a = Flowers::ROSES;
    let b = Flowers::VIOLETS;
    assert_eq(a, b)
})";
  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  VLOG(1) << "Got status: " << value.status().ToString();
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       AllOf(HasSubstr("Flowers::ROSES  // u24:16711807"),
                             HasSubstr("Flowers::VIOLETS  // u24:15631086"))));
}

TEST_F(BytecodeInterpreterTest, AssertEqSemanticSums) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
  Pair { lhs: u32, rhs: u32 },
}

fn doomed() {
  let a = Option::Pair { lhs: u32:1, rhs: u32:2 };
  let b = Option::Pair { lhs: u32:1, rhs: u32:3 };
  assert_eq(a, b)
})";

  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInternal,
                                       AllOf(HasSubstr("were not equal"),
                                             HasSubstr("Option::Pair {"),
                                             HasSubstr("<     rhs: u32:2"),
                                             HasSubstr(">     rhs: u32:3"))));
}

TEST_F(BytecodeInterpreterTest, CheckedCastSnToSn) {
  constexpr std::string_view kProgram = R"(
fn main(x: s32) -> s4 {
  checked_cast<s4>(x)
}
)";

  for (int64_t x = -32; x <= 32; ++x) {
    absl::StatusOr<InterpValue> value =
        Interpret(kProgram, "main", {InterpValue::MakeSBits(32, x)});

    if (x >= -8 && x < 8) {
      XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, value->GetBitValueViaSign());
      EXPECT_EQ(x, bit_value);
    } else {
      EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInvalidArgument,
                                           HasSubstr("unable to cast")));
    }
  }
}

TEST_F(BytecodeInterpreterTest, CheckedCastSnToUn) {
  constexpr std::string_view kProgram = R"(
fn main(x: s32) -> u4 {
  checked_cast<u4>(x)
}
)";

  for (int64_t x = -32; x <= 32; ++x) {
    absl::StatusOr<InterpValue> value =
        Interpret(kProgram, "main", {InterpValue::MakeSBits(32, x)});

    if (x >= 0 && x < 16) {
      XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, value->GetBitValueViaSign());
      EXPECT_EQ(x, bit_value);
    } else {
      EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInvalidArgument,
                                           HasSubstr("unable to cast")));
    }
  }
}

TEST_F(BytecodeInterpreterTest, CheckedCastUnToSn) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32) -> s4 {
  checked_cast<s4>(x)
}
)";

  for (int64_t x = 0; x <= 32; ++x) {
    absl::StatusOr<InterpValue> value =
        Interpret(kProgram, "main", {InterpValue::MakeUBits(32, x)});

    if (x < 8) {
      XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, value->GetBitValueViaSign());
      EXPECT_EQ(x, bit_value);
    } else {
      EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInvalidArgument,
                                           HasSubstr("unable to cast")));
    }
  }
}

TEST_F(BytecodeInterpreterTest, CheckedCastUnToUn) {
  constexpr std::string_view kProgram = R"(
fn main(x: u32) -> u4 {
  checked_cast<u4>(x)
}
)";

  for (int64_t x = 0; x < 32; ++x) {
    absl::StatusOr<InterpValue> value =
        Interpret(kProgram, "main", {InterpValue::MakeUBits(32, x)});

    if (x < 16) {
      XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, value->GetBitValueViaSign());
      EXPECT_EQ(x, bit_value);
    } else {
      EXPECT_THAT(value.status(), StatusIs(absl::StatusCode::kInvalidArgument,
                                           HasSubstr("unable to cast")));
    }
  }
}

TEST_F(BytecodeInterpreterTest, CheckHighlightLineByLineDifferences) {
  // The basic functionality: highlight changing text in a sea of sameness.
  EXPECT_EQ(HighlightLineByLineDifferences("+---------+\n"
                                           "|assistant|\n"
                                           "+---------+",
                                           "+---------+\n"
                                           "|  tiger  |\n"
                                           "+---------+"),
            "  +---------+\n"
            "< |assistant|\n"
            "> |  tiger  |\n"
            "  +---------+\n");

  // Single lines work, even though we don't do this in practice.
  EXPECT_EQ(HighlightLineByLineDifferences("assistant", "tiger"),
            "< assistant\n"
            "> tiger\n");

  // No difference, no </> (but two spaces of prefix and a newline).
  EXPECT_EQ(HighlightLineByLineDifferences("your card", "your card"),
            "  your card\n");

  // The empty string counts as one item, which doesn't change.
  EXPECT_EQ(HighlightLineByLineDifferences("", ""), "  \n");

  // Some replacement, some production
  EXPECT_EQ(
      HighlightLineByLineDifferences("hat\n(empty)", "hat\nwith a\nrabbit"),
      "  hat\n"
      "< (empty)\n"
      "> with a\n"
      "> rabbit\n");

  // Just vanishing, no replacement.
  EXPECT_EQ(HighlightLineByLineDifferences("hat\nwith a\nrabbit", "hat"),
            "  hat\n"
            "< with a\n"
            "< rabbit\n");

  // Pure production, no replacement.
  EXPECT_EQ(HighlightLineByLineDifferences("hat", "hat\npigeon\nrabbit"),
            "  hat\n"
            "> pigeon\n"
            "> rabbit\n");

  // We do not, however, detect disappearances at the beginning --
  // since the compared types are the same, insertions/deletions don't really
  // happen and aren't worth the effort to print succinctly.
  EXPECT_EQ(HighlightLineByLineDifferences("jack\njack\nqueen", "queen"),
            "< jack\n"
            "> queen\n"
            "< jack\n"
            "< queen\n");
}

TEST_F(BytecodeInterpreterTest, RolloverHookTestForAdd) {
  constexpr std::string_view kProgram = R"(
fn main(x: u2, y: u2) -> u2 {
  x + y
}
)";

  for (uint64_t flat = 0; flat < 16; ++flat) {
    ImportData import_data = CreateImportDataForTest();
    const FileTable& file_table = import_data.file_table();
    uint64_t x = (flat >> 0) & 0x3;
    uint64_t y = (flat >> 2) & 0x3;
    std::vector<Span> source_spans;
    XLS_ASSERT_OK_AND_ASSIGN(
        InterpValue result,
        Interpret(
            kProgram, "main",
            {
                InterpValue::MakeUBits(2, x),
                InterpValue::MakeUBits(2, y),
            },
            BytecodeInterpreterOptions().rollover_hook(
                [&](const RolloverEvent e) { source_spans.push_back(e.span); }),
            &import_data));
    VLOG(1) << "flat: " << std::hex << flat << " x: " << x << " y: " << y
            << " result: " << result.ToString();

    for (const Span& source_span : source_spans) {
      VLOG(1) << "Rollover span: " << source_span.ToString(file_table);
    }

    if (x + y >= 4) {  // We should have a rollover in these cases.
      ASSERT_EQ(source_spans.size(), 1);
      EXPECT_EQ(source_spans.at(0).ToString(file_table), "test.x:3:3-3:8");
    } else {
      ASSERT_TRUE(source_spans.empty());
    }
  }
}

TEST_F(BytecodeInterpreterTest, RolloverHookTestForSub) {
  constexpr std::string_view kProgram = R"(
fn main(x: u2, y: u2) -> u2 {
  x - y
}
)";

  for (uint64_t flat = 0; flat < 16; ++flat) {
    ImportData import_data = CreateImportDataForTest();
    const FileTable& file_table = import_data.file_table();
    uint64_t x = (flat >> 0) & 0x3;
    uint64_t y = (flat >> 2) & 0x3;
    std::vector<Span> source_spans;
    XLS_ASSERT_OK_AND_ASSIGN(
        InterpValue result,
        Interpret(kProgram, "main",
                  {
                      InterpValue::MakeUBits(2, x),
                      InterpValue::MakeUBits(2, y),
                  },
                  BytecodeInterpreterOptions().rollover_hook(
                      [&](RolloverEvent e) { source_spans.push_back(e.span); }),
                  &import_data));
    VLOG(1) << "flat: " << std::hex << flat << " x: " << x << " y: " << y
            << " result: " << result.ToString();

    for (const Span& source_span : source_spans) {
      VLOG(1) << "Rollover span: " << source_span.ToString(file_table);
    }

    if (static_cast<int64_t>(x) - static_cast<int64_t>(y) <
        0) {  // We should have a rollover in these cases.
      ASSERT_EQ(source_spans.size(), 1);
      EXPECT_EQ(source_spans.at(0).ToString(file_table), "test.x:3:3-3:8");
    } else {
      ASSERT_TRUE(source_spans.empty());
    }
  }
}

TEST_F(BytecodeInterpreterTest, RolloverHookTestForUMul) {
  constexpr std::string_view kProgram = R"(
fn main(x: u2, y: u2) -> u2 {
  x * y
}
)";

  for (uint64_t flat = 0; flat < 16; ++flat) {
    ImportData import_data = CreateImportDataForTest();
    const FileTable& file_table = import_data.file_table();
    uint64_t x = (flat >> 0) & 0x3;
    uint64_t y = (flat >> 2) & 0x3;
    std::vector<Span> source_spans;
    XLS_ASSERT_OK_AND_ASSIGN(
        InterpValue result,
        Interpret(kProgram, "main",
                  {
                      InterpValue::MakeUBits(2, x),
                      InterpValue::MakeUBits(2, y),
                  },
                  BytecodeInterpreterOptions().rollover_hook(
                      [&](RolloverEvent e) { source_spans.push_back(e.span); }),
                  &import_data));
    VLOG(1) << "flat: " << std::hex << flat << " x: " << x << " y: " << y
            << " result: " << result.ToString();

    for (const Span& source_span : source_spans) {
      VLOG(1) << "Rollover span: " << source_span.ToString(file_table);
    }

    if (x * y >= 4) {  // We should have a rollover in these cases.
      ASSERT_EQ(source_spans.size(), 1);
      EXPECT_EQ(source_spans.at(0).ToString(file_table), "test.x:3:3-3:8");
    } else {
      ASSERT_TRUE(source_spans.empty());
    }
  }
}

TEST_F(BytecodeInterpreterTest, RolloverHookTestForSMul) {
  constexpr std::string_view kProgram = R"(
fn main(x: s2, y: s2) -> s2 {
  x * y
}
)";

  for (int64_t x : {-2, -1, 0, 1}) {
    for (int64_t y : {-2, -1, 0, 1}) {
      ImportData import_data = CreateImportDataForTest();
      const FileTable& file_table = import_data.file_table();
      std::vector<Span> source_spans;
      XLS_ASSERT_OK_AND_ASSIGN(
          InterpValue result,
          Interpret(
              kProgram, "main",
              {
                  InterpValue::MakeSBits(2, x),
                  InterpValue::MakeSBits(2, y),
              },
              BytecodeInterpreterOptions().rollover_hook(
                  [&](RolloverEvent e) { source_spans.push_back(e.span); }),
              &import_data));

      XLS_ASSERT_OK_AND_ASSIGN(int64_t got, result.GetBitValueViaSign());
      bool rollover = x * y != got;
      VLOG(1) << " x: " << x << " y: " << y << " result: " << result.ToString()
              << " rollover: " << rollover;
      if (rollover) {
        ASSERT_EQ(source_spans.size(), 1);
        EXPECT_EQ(source_spans.at(0).ToString(file_table), "test.x:3:3-3:8");
      } else {
        ASSERT_TRUE(source_spans.empty());
      }
    }
  }
}

TEST_F(BytecodeInterpreterTest, EnumInStructGithubIssue1541) {
  constexpr std::string_view kProgram = R"(enum MyEnum: u2 { ZERO_VALUE = 0 }
struct MyStruct { e: MyEnum }

fn f() -> MyStruct { MyStruct{ e: MyEnum::ZERO_VALUE } }
fn g() -> MyStruct { zero!<MyStruct>() }
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue f_result, Interpret(kProgram, "f", {}));
  VLOG(1) << "f_result: " << f_result;

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue g_result, Interpret(kProgram, "g", {}));
  VLOG(1) << "g_result: " << g_result;

  EXPECT_EQ(f_result, g_result);
  EXPECT_TRUE(f_result.GetValuesOrDie()[0].IsEnum());
  EXPECT_TRUE(g_result.GetValuesOrDie()[0].IsEnum());
}

TEST_F(BytecodeInterpreterTest, MapWithParametricFunction) {
  constexpr std::string_view kProgram =
      R"(
fn f<N:u32>(x: u32) -> u32 { x + N }

fn g() -> u32[3] {
  // Should result in [3, 4, 8].
  map([u32:1, u32:2], f<u32:2>) ++ map([u32:3], f<u32:5>)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "g", {}));
  VLOG(1) << "f_result: " << result;

  ASSERT_TRUE(result.IsArray());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t num_elements, result.GetLength());
  ASSERT_EQ(num_elements, 3);
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue element,
                           result.Index(InterpValue::MakeU32(0)));
  XLS_ASSERT_OK_AND_ASSIGN(int64_t bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 3);

  XLS_ASSERT_OK_AND_ASSIGN(element, result.Index(InterpValue::MakeU32(1)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 4);

  XLS_ASSERT_OK_AND_ASSIGN(element, result.Index(InterpValue::MakeU32(2)));
  XLS_ASSERT_OK_AND_ASSIGN(bit_value, element.GetBitValueViaSign());
  EXPECT_EQ(bit_value, 8);
}

TEST_F(BytecodeInterpreterTest, ImplFunctionUsingDefaultParametricValue) {
  constexpr std::string_view kProgram = R"(
struct Foo<U: u32, V: u32 = {U + 10}> {
  value: u32
}

impl Foo<U, V> {
  fn default() -> Self { Foo<U, V> { value: U + V } }
}

fn main() -> u32 {
  Foo<2>::default().value
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  EXPECT_EQ(result, InterpValue::MakeU32(14));
}

TEST_F(BytecodeInterpreterTest, GenericTypePassthroughFunction) {
  constexpr std::string_view kProgram = R"(
#![feature(generics)]

struct S { a: u32 }

fn foo<T: type>(a: T) -> T { a }

type MyInt = u34;

fn main() -> (u32, u16[3], (s8, s8), S, MyInt) {
  (foo<u32>(5),
   foo<u16[3]>([1, 2, 3]),
   foo((s8:5, s8:6)),
   foo<S>(S { a: 5 }),
   foo<MyInt>(10))
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(
      *values,
      ElementsAre(
          InterpValue::MakeU32(5),
          *InterpValue::MakeArray(std::vector<InterpValue>{
              InterpValue::MakeUBits(16, 1), InterpValue::MakeUBits(16, 2),
              InterpValue::MakeUBits(16, 3)}),
          InterpValue::MakeTuple(std::vector<InterpValue>{
              InterpValue::MakeSBits(8, 5), InterpValue::MakeSBits(8, 6)}),
          InterpValue::MakeTuple(
              std::vector<InterpValue>{InterpValue::MakeU32(5)}),
          InterpValue::MakeUBits(34, 10)));
}

TEST_F(BytecodeInterpreterTest, GenericSquareFunction) {
  constexpr std::string_view kProgram = R"(
#![feature(generics)]

fn square<T: type>(a: T) -> T { a * a }

fn main() -> (u32, s64) {
  (square(u32:5), square<s64>(-12))
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(*values, ElementsAre(InterpValue::MakeU32(25),
                                   InterpValue::MakeSBits(64, 144)));
}

TEST_F(BytecodeInterpreterTest, GenericStruct) {
  constexpr std::string_view kProgram = R"(
#![feature(generics)]

struct Optional<T: type> {
  has_value: bool,
  value: T
}

fn make_optional<T: type>(value: T) -> Optional<T> {
  Optional<T> { has_value: true, value: value }
}

fn make_nullopt<T: type>() -> Optional<T> {
  zero!<Optional<T>>()
}

fn main() -> (Optional<u32>, Optional<u32>, Optional<u32[3]>,
              Optional<Optional<u32>>) {
  (make_optional(u32:5),
   make_nullopt<u32>(),
   make_optional<u32[3]>([1, 2, 3]),
   make_optional(make_optional(u32:5)))
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(
      *values,
      ElementsAre(
          InterpValue::MakeTuple(std::vector<InterpValue>{
              InterpValue::MakeBool(true), InterpValue::MakeU32(5)}),
          InterpValue::MakeTuple(std::vector<InterpValue>{
              InterpValue::MakeBool(false), InterpValue::MakeU32(0)}),
          InterpValue::MakeTuple(std::vector<InterpValue>{
              InterpValue::MakeBool(true),
              *InterpValue::MakeArray(std::vector<InterpValue>{
                  InterpValue::MakeU32(1), InterpValue::MakeU32(2),
                  InterpValue::MakeU32(3)})}),
          InterpValue::MakeTuple(std::vector<InterpValue>{
              InterpValue::MakeBool(true),
              InterpValue::MakeTuple(std::vector<InterpValue>{
                  InterpValue::MakeBool(true), InterpValue::MakeU32(5)})})));
}

TEST_F(BytecodeInterpreterTest, GenericImplDispatch) {
  constexpr std::string_view kProgram = R"(
#![feature(generics)]

struct U32Wrapper { a: u32 }
struct S64Wrapper { a: s64 }

impl U32Wrapper {
  fn foo(self) -> u32 { self.a + 5 }
}

impl S64Wrapper {
  fn foo(self) -> s64 { self.a * self.a }
}

fn call_foo<R: type, T: type>(value: T) -> R {
  value.foo()
}

fn main() -> (u32, s64) {
  (call_foo<u32>(U32Wrapper { a: 10 }), call_foo<s64>(S64Wrapper { a: -2 }))
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(*values,
              ElementsAre(InterpValue::MakeU32(15), InterpValue::MakeS64(4)));
}

TEST_F(BytecodeInterpreterTest, ToBits) {
  constexpr std::string_view kProgram = R"(
enum E : u2 {
  X = 1
}

#[derive(ToBits)]
struct Bar {
  data: u3
}

struct Baz {
  x: u3,
  y: u3
}

impl Baz {
  fn to_bits(self) -> u6 { self.y ++ self.x }
}

#[derive(ToBits)]
struct Foo {
  a: u3,
  b: s2,
  c: u2[3],
  d: (bool, bool),
  e: E,
  f: Bar,
  g: Baz
}

fn main() -> bits[bit_count<Foo>()] {
  let f = Foo {
    a: 2,
    b: -1,
    c: [1, 0, 2],
    d: (false, true),
    e: E::X,
    f: Bar { data: 3 },
    g: Baz { x: 1, y: 2 }
  };

  f.to_bits()
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(Bits bits, result.GetBits());
  EXPECT_EQ(bits, UBits(0x5a4ad1, 24));
}

TEST_F(BytecodeInterpreterTest, MapArrayElementInstanceMethod) {
  constexpr std::string_view kProgram =
      R"(
struct S {
  x: u32
}

impl S {
  fn plus1(self) -> u32 {
    self.x + 1
  }
}

fn main() -> u32[3] {
  map([S { x: 10 }, S { x: 1 }, S { x: 5 }], S::plus1)
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, *InterpValue::MakeArray({InterpValue::MakeU32(11),
                                            InterpValue::MakeU32(2),
                                            InterpValue::MakeU32(6)}));
}

TEST_F(BytecodeInterpreterTest, MapStaticImplFunction) {
  constexpr std::string_view kProgram =
      R"(
struct S {}

impl S {
  fn plus1(x: u32) -> u32 {
    x + 1
  }
}

fn main() -> u32[3] {
  map([u32:10, 1, 5], S::plus1)
}
)";

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, *InterpValue::MakeArray({InterpValue::MakeU32(11),
                                            InterpValue::MakeU32(2),
                                            InterpValue::MakeU32(6)}));
}

TEST_F(BytecodeInterpreterTest, MapAuxiliaryObjectFunction) {
  constexpr std::string_view kProgram =
      R"(
struct S {
  x: u32
}

impl S {
  fn plus(self, y: u32) -> u32 {
    self.x + y
  }
}

fn main() -> u32[3] {
  let inst = S { x: 10 };
  map([u32:10, 1, 5], inst.plus)
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_EQ(value, *InterpValue::MakeArray({InterpValue::MakeU32(20),
                                            InterpValue::MakeU32(11),
                                            InterpValue::MakeU32(15)}));
}

TEST_F(BytecodeInterpreterTest, SymbolicRangeHuge) {
  if (kDefaultTypeInferenceVersion == TypeInferenceVersion::kVersion2) {
    // The range() builtin is deprecated and no longer supported in TIv2.
    return;
  }
  constexpr std::string_view kProgram = R"(
fn main() -> u32[4294967295] {
  range(u32:0, u32:4294967295)
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue value, Interpret(kProgram, "main"));
  EXPECT_TRUE(value.is_range());
  XLS_ASSERT_OK_AND_ASSIGN(int64_t len, value.GetLength());
  EXPECT_EQ(len, 4294967295LL);

  XLS_ASSERT_OK_AND_ASSIGN(InterpValue elem, value.Index(123456789));
  XLS_ASSERT_OK_AND_ASSIGN(uint64_t val, elem.GetBitValueUnsigned());
  EXPECT_EQ(val, 123456789);
}

TEST_F(BytecodeInterpreterTest, SemanticSumConstructorsAndEquality) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
  Pair { lhs: u32, rhs: u32 },
}

fn unwrap_or_sum(x: Option) -> u32 {
  match x {
    Option::Some(v) => v,
    Option::Pair { lhs, rhs } => lhs + rhs,
    Option::None => u32:0,
  }
}

fn main() -> (u32, u32, bool, bool) {
  (
    unwrap_or_sum(Option::Some(u32:7)),
    unwrap_or_sum(Option::Pair { lhs: u32:3, rhs: u32:4 }),
    Option::Some(u32:5) == Option::Some(u32:5),
    Option::Some(u32:5) != Option::Pair { lhs: u32:5, rhs: u32:0 }
  )
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(
      *values,
      ElementsAre(InterpValue::MakeU32(7), InterpValue::MakeU32(7),
                  InterpValue::MakeBool(true), InterpValue::MakeBool(true)));
}

TEST_F(BytecodeInterpreterTest,
       SemanticSumConstructorsPreserveRawPayloadsAndFieldOrder) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Small(u3) = 0, Large(u8) = 1 }
enum Outer: s3 {
  Empty() = -3,
  Tuple(Inner, u4[2]) = -1,
  Struct { prefix: u2, nested: Inner, items: u4[2] } = 2,
}
fn make_tuple(x: Inner, items: u4[2]) -> Outer { Outer::Tuple(x, items) }
fn make_struct(x: Inner, items: u4[2]) -> Outer {
  Outer::Struct { items, nested: x, prefix: u2:2 }
}
fn make_empty() -> Outer { Outer::Empty() }
)";
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue items,
      InterpValue::MakeArray(
          {InterpValue::MakeUBits(4, 3), InterpValue::MakeUBits(4, 12)}));
  for (int64_t tag : {0, 3}) {
    SCOPED_TRACE(tag);
    const InterpValue incoming = InterpValue::MakeTuple(
        {InterpValue::MakeUBits(2, tag),
         InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0xfa)})});
    // Keep the dirty Small padding, or the undeclared tag 3, inside the newly
    // constructed outer value. Array index zero occupies the low nibble.
    const int64_t tuple_payload = (tag << 16) | 0xfac3;
    EXPECT_THAT(Interpret(kProgram, "make_tuple", {incoming, items}),
                IsOkAndHolds(InterpValue::MakeTuple(
                    {InterpValue::MakeUBits(3, 7),
                     InterpValue::MakeTuple(
                         {InterpValue::MakeUBits(20, tuple_payload)})})));
    EXPECT_THAT(Interpret(kProgram, "make_struct", {incoming, items}),
                IsOkAndHolds(InterpValue::MakeTuple(
                    {InterpValue::MakeUBits(3, 2),
                     InterpValue::MakeTuple({InterpValue::MakeUBits(
                         20, (2 << 18) | tuple_payload)})})));
  }
  EXPECT_THAT(Interpret(kProgram, "make_empty", {}),
              IsOkAndHolds(InterpValue::MakeTuple(
                  {InterpValue::MakeUBits(3, 5),
                   InterpValue::MakeTuple({InterpValue::MakeUBits(20, 0)})})));
}

// Shared source entry points accept raw sum images supplied by the host tests.
constexpr std::string_view kTransparentSumProgram = R"(
enum Message: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Wrapped(Message) = 0, Wide(u16) = 1 }
struct Container { value: Message, pair: (Message, Message), items: Message[2] }

fn identity(x: Message) -> Message { x }
fn transport(x: Message, choose: bool) -> Message {
  let c = Container { value: x, pair: (x, x), items: [x, x] };
  let items = update(c.items, u32:1, identity(c.pair.0));
  if choose { items[u32:1] } else { c.value }
}
fn wrap(x: Message) -> Outer { Outer::Wrapped(x) }
fn unwrap(x: Outer) -> Message {
  match x { Outer::Wrapped(v) => v, Outer::Wide(_) => Message::Small(u4:0) }
}
fn ignore(x: Outer) -> bool {
  match x { Outer::Wrapped(_) => true, Outer::Wide(_) => false }
}
fn bind_if(x: Outer) -> Message {
  if let Outer::Wrapped(v) = x { v } else { Message::Small(u4:0) }
}
fn tuple_bind(x: Outer) -> Message {
  match (x, u1:0) {
    (Outer::Wrapped(v), _) => v,
    _ => Message::Small(u4:0),
  }
}
fn observe(x: Outer) -> u4 {
  match x { Outer::Wrapped(Message::Small(v)) => v, _ => u4:0 }
}
fn explicit_match(x: Outer) -> u4 {
  match x {
    Outer::Wrapped(inner) => match inner { Message::Small(v) => v, _ => u4:0 },
    _ => u4:0,
  }
}
fn equal(x: Message, y: Message) -> (bool, bool) { (x == y, x != y) }
fn outer_equal(x: Outer, y: Outer) -> bool { x == y }
fn outer_compare(x: Outer, y: Outer) -> (bool, bool, Outer, Outer) {
  (x == y, x != y, x, y)
}
fn assert_outer_equal(x: Outer[2], y: Outer[2]) -> (Outer[2], Outer[2]) {
  assert_eq(x, y);
  (x, y)
}
fn tuple_equal(x: (u1, Message), y: (u1, Message)) -> bool { x == y }
fn aggregate_equal(x: Message, y: Message) -> bool {
  let a = Container { value: x, pair: (x, x), items: [x, x] };
  let b = Container { value: y, pair: (y, y), items: [y, y] };
  a == b
}
fn assert_equal(x: Message[2], y: Message[2]) { assert_eq(x, y); }
fn trace_value(x: Message) -> Message { trace_fmt!("{}", x); x }
const SMALL = Message::Small(u4:10);
fn constant_pattern(x: Message) -> bool { match x { SMALL => true, _ => false } }
fn local_constant_pattern(x: Message) -> bool {
  let y = Message::Small(u4:10);
  match x { y => true, _ => false }
}
)";

// Verifies: Transport and outer construction preserve inherited sum bits.
// Catches: Padding rewrites and premature observation of nested constructors.
TEST_F(BytecodeInterpreterTest, SemanticSumTransportPreservesInheritedBits) {
  for (int64_t tag : {0, 3}) {
    SCOPED_TRACE(tag);
    const InterpValue incoming = InterpValue::MakeTuple(
        {InterpValue::MakeUBits(2, tag),
         InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0xfa)})});
    for (bool choose : {false, true}) {
      EXPECT_THAT(Interpret(kTransparentSumProgram, "transport",
                            {incoming, InterpValue::MakeBool(choose)}),
                  IsOkAndHolds(incoming));
    }
    const InterpValue wrapped =
        InterpValue::MakeTuple({InterpValue::MakeUBits(1, 0),
                                InterpValue::MakeTuple({InterpValue::MakeUBits(
                                    16, (tag << 8) | 0xfa)})});
    // The outer constructor creates six zero padding bits; the inherited
    // ten-bit inner representation, including an unobserved tag, stays intact.
    EXPECT_THAT(Interpret(kTransparentSumProgram, "wrap", {incoming}),
                IsOkAndHolds(wrapped));
    for (std::string_view function : {"unwrap", "bind_if", "tuple_bind"}) {
      SCOPED_TRACE(function);
      EXPECT_THAT(Interpret(kTransparentSumProgram, function, {wrapped}),
                  IsOkAndHolds(incoming));
    }
    EXPECT_THAT(Interpret(kTransparentSumProgram, "ignore", {wrapped}),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    EXPECT_THAT(Interpret(kTransparentSumProgram, "observe", {wrapped}),
                IsOkAndHolds(InterpValue::MakeUBits(4, tag == 0 ? 10 : 0)));
    if (tag == 3) {
      EXPECT_THAT(
          Interpret(kTransparentSumProgram, "explicit_match", {wrapped}),
          StatusIs(
              absl::StatusCode::kInternal,
              HasSubstr("Semantic sum observer received a malformed value")));
    }
  }
}

InterpValue MakeByteOrEnd(int64_t tag, int64_t payload) {
  return internal::CreateEncodedSumTuple(InterpValue::MakeUBits(2, tag),
                                         InterpValue::MakeU8(payload));
}

TEST_F(BytecodeInterpreterTest, GenericEqualityUsesEachConcreteType) {
  constexpr std::string_view kProgram = R"(
#![feature(generics)]
enum Inner: u2 { Byte(u8) = 0, End = 1 }
enum Reversed: u2 { End = 1, Byte(u8) = 0 }
enum Outer { Wrap(Inner), Unit }
fn compare<T: type>(x: T, y: T) -> (bool, bool, T, T) {
  (x == y, x != y, x, y)
}
fn main(x: Inner, y: Inner, a: Reversed, b: Reversed, p: u8, q: u8)
    -> ((bool, bool, u8, u8), (bool, bool, Inner, Inner),
        (bool, bool, Reversed, Reversed), (bool, bool, bool, bool, bool, bool)) {
  let left = Outer::Wrap(x);
  let right = Outer::Wrap(y);
  let in_pattern = match left { Outer::Wrap(y) => true, _ => false };
  let in_body = match left { Outer::Wrap(child) => child == y, _ => false };
  (compare(p, q), compare(x, y), compare(a, b),
   (left == right, left != right, [(x,)] == [(y,)], [(x,)] != [(y,)],
    in_pattern, in_body))
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm, ParseAndTypecheckOrPrintError(
                                                     kProgram, &*import_data_));
  XLS_ASSERT_OK_AND_ASSIGN(Function * main,
                           tm.module->GetMemberOrError<Function>("main"));
  XLS_ASSERT_OK_AND_ASSIGN(
      auto bytecode, BytecodeEmitter::Emit(&*import_data_, tm.type_info, *main,
                                           ParametricEnv()));
  for (int64_t lhs_tag = 0; lhs_tag < 4; ++lhs_tag) {
    for (int64_t rhs_tag = 0; rhs_tag < 4; ++rhs_tag) {
      for (int64_t payload : {1, 2}) {
        SCOPED_TRACE(lhs_tag);
        SCOPED_TRACE(rhs_tag);
        SCOPED_TRACE(payload);
        const InterpValue x = MakeByteOrEnd(lhs_tag, 1);
        const InterpValue y = MakeByteOrEnd(rhs_tag, payload);
        const InterpValue p = InterpValue::MakeU8(1);
        const InterpValue q = InterpValue::MakeU8(payload);
        const bool equal = lhs_tag == rhs_tag && (lhs_tag != 0 || payload == 1);
        const InterpValue eq = InterpValue::MakeBool(equal);
        const InterpValue ne = InterpValue::MakeBool(!equal);
        const InterpValue sums = InterpValue::MakeTuple({eq, ne, x, y});
        const InterpValue bytes =
            InterpValue::MakeTuple({InterpValue::MakeBool(payload == 1),
                                    InterpValue::MakeBool(payload != 1), p, q});
        EXPECT_THAT(BytecodeInterpreter::Interpret(
                        &*import_data_, bytecode.get(), {x, y, x, y, p, q}),
                    IsOkAndHolds(InterpValue::MakeTuple(
                        {bytes, sums, sums,
                         InterpValue::MakeTuple({eq, ne, eq, ne, eq, eq})})));
      }
    }
  }
}

TEST_F(BytecodeInterpreterTest, NamedPayloadPatternsBindInDeclarationOrder) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Byte(u8) = 0, End = 1 }
enum Message {
  Pair { left: Inner, right: Inner },
  Nested { first: (bool, u8, Inner), last: Inner },
}
type Alias = Message;
fn pick(x: Message) -> Inner {
  match x {
    Message::Pair { right: n, left: n } => n,
    Message::Nested { last: n, first: (true, .., n) } => n,
    _ => Inner::End,
  }
}
fn main(a: Inner, b: Inner) -> (Inner, Inner, Inner, Inner, Inner) {
  let pair = Message::Pair { left: a, right: b };
  let declared = match pair {
    Message::Pair { left: n, right: n } => n,
    _ => Inner::End,
  };
  let shorthand = if let Alias::Pair { right, left: right } = pair {
    right
  } else {
    Inner::End
  };
  let nested = Message::Nested { last: b, first: (true, u8:42, a) };
  let expected = b;
  let prebound = match pair {
    Message::Pair { right: expected, left: expected } => expected,
    _ => Inner::End,
  };
  (declared, pick(pair), shorthand, pick(nested), prebound)
}
)";
  for (const auto& [left, right, matches] :
       {std::tuple{MakeByteOrEnd(0, 7), MakeByteOrEnd(0, 7), true},
        std::tuple{MakeByteOrEnd(0, 7), MakeByteOrEnd(0, 9), false},
        std::tuple{MakeByteOrEnd(1, 1), MakeByteOrEnd(1, 2), true},
        std::tuple{MakeByteOrEnd(3, 1), MakeByteOrEnd(3, 2), true},
        std::tuple{MakeByteOrEnd(3, 1), MakeByteOrEnd(2, 1), false}}) {
    // DSLX equality cannot distinguish the two possible bindings on success.
    const InterpValue fallback = MakeByteOrEnd(1, 0);
    const InterpValue result = matches ? left : fallback;
    EXPECT_THAT(
        Interpret(kProgram, "main", {left, right}),
        IsOkAndHolds(InterpValue::MakeTuple(
            {result, result, result, result, matches ? right : fallback})));
  }
}

TEST_F(BytecodeInterpreterTest, ReorderedFieldsKeepDistinctObservationPaths) {
  constexpr std::string_view kProgram = R"(
enum Leaf: u1 { A(u4) = 0, B = 1 }
enum Pair { Both { left: Leaf, right: Leaf } }
fn f(x: Pair) -> u4 {
  match x {
    Pair::Both { right: Leaf::A(u4:0), left: _ } => u4:0,
    Pair::Both { left: Leaf::A(n), right: _ } => n,
    _ => u4:15,
  }
}
pub fn main(a: u4, b: u4) -> u4 {
  f(Pair::Both { left: Leaf::A(a), right: Leaf::A(b) })
}
)";
  EXPECT_THAT(
      Interpret(kProgram, "main",
                {InterpValue::MakeUBits(4, 3), InterpValue::MakeUBits(4, 10)}),
      IsOkAndHolds(InterpValue::MakeUBits(4, 3)));
}

TEST_F(BytecodeInterpreterTest, NestedSumTagsInSourceMatch) {
  constexpr std::string_view kProgram = R"(
enum Leaf: u2 { Red() = 0, Blue() = 1 }
enum Inner: u2 { A() = 0, B(Leaf) = 1 }
enum Outer: u2 { Wrap(Inner) = 0, Unit = 1 }
fn exact(x: Outer) -> u8 {
  match x {
    Outer::Wrap(Inner::A()) => u8:10,
    Outer::Wrap(Inner::B(_)) => u8:20,
    Outer::Unit => u8:30,
    invalid! => u8:99,
  }
}
fn wildcard(x: Outer) -> u8 {
  match x { Outer::Wrap(Inner::A()) => u8:10, _ => u8:40, invalid! => u8:99 }
}
)";
  auto wrap = [](int64_t inner, int64_t leaf) {
    return InterpValue::MakeTuple(
        {InterpValue::MakeUBits(2, 0),
         InterpValue::MakeTuple(
             {InterpValue::MakeUBits(4, (inner << 2) | leaf)})});
  };
  EXPECT_THAT(Interpret(kProgram, "exact", {wrap(1, 2)}),
              IsOkAndHolds(InterpValue::MakeU8(20)));
  EXPECT_THAT(Interpret(kProgram, "wildcard", {wrap(2, 0)}),
              IsOkAndHolds(InterpValue::MakeU8(40)));
  EXPECT_THAT(Interpret(kProgram, "exact", {wrap(2, 0)}),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("The value was not matched")));
}

// Verifies: Typed comparisons ignore padding and locate meaningful differences.
// Catches: Raw equality in operators, constant patterns, or assert_eq.
TEST_F(BytecodeInterpreterTest, SemanticSumEqualityIgnoresPaddingRecursively) {
  const InterpValue dirty = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(2, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0xfa)})});
  const InterpValue canonical = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(2, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0x0a)})});
  EXPECT_FALSE(dirty.Eq(canonical));
  EXPECT_THAT(Interpret(kTransparentSumProgram, "constant_pattern", {dirty}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(
      Interpret(kTransparentSumProgram, "local_constant_pattern", {dirty}),
      IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(
      Interpret(kTransparentSumProgram, "equal", {dirty, canonical}),
      IsOkAndHolds(InterpValue::MakeTuple(
          {InterpValue::MakeBool(true), InterpValue::MakeBool(false)})));
  EXPECT_THAT(
      Interpret(kTransparentSumProgram, "aggregate_equal", {dirty, canonical}),
      IsOkAndHolds(InterpValue::MakeBool(true)));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue lhs,
                           InterpValue::MakeArray({dirty, canonical}));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue rhs,
                           InterpValue::MakeArray({canonical, dirty}));
  EXPECT_THAT(Interpret(kTransparentSumProgram, "assert_equal", {lhs, rhs}),
              IsOkAndHolds(InterpValue::MakeUnit()));

  const InterpValue different = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(2, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0x0b)})});
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue unequal_rhs,
                           InterpValue::MakeArray({canonical, different}));
  EXPECT_THAT(
      Interpret(kTransparentSumProgram, "assert_equal", {lhs, unequal_rhs}),
      StatusIs(absl::StatusCode::kInternal,
               HasSubstr("first differing index: 1")));
}

// Verifies: Active inner padding is ignored independently of outer padding.
// Catches: Recursive equality or assertion diagnostics comparing packed slots.
TEST_F(BytecodeInterpreterTest, SemanticSumEqualityIgnoresNestedPadding) {
  const InterpValue dirty = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(1, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(16, 0xfcfa)})});
  const InterpValue canonical = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(1, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(16, 0x000a)})});
  const InterpValue different = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(1, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(16, 0x000b)})});
  EXPECT_FALSE(dirty.Eq(canonical));
  for (const InterpValue& rhs : {canonical, different}) {
    const bool equal = rhs.Eq(canonical);
    EXPECT_THAT(
        Interpret(kTransparentSumProgram, "outer_compare", {dirty, rhs}),
        IsOkAndHolds(InterpValue::MakeTuple({InterpValue::MakeBool(equal),
                                             InterpValue::MakeBool(!equal),
                                             dirty, rhs})));
  }
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue lhs,
                           InterpValue::MakeArray({dirty, dirty}));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue rhs,
                           InterpValue::MakeArray({canonical, canonical}));
  EXPECT_THAT(
      Interpret(kTransparentSumProgram, "assert_outer_equal", {lhs, rhs}),
      IsOkAndHolds(InterpValue::MakeTuple({lhs, rhs})));
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue unequal_rhs,
                           InterpValue::MakeArray({canonical, different}));
  EXPECT_THAT(Interpret(kTransparentSumProgram, "assert_outer_equal",
                        {lhs, unequal_rhs}),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("first differing index: 1")));
}

// Verifies: Unit-constructor syntax only observes its own constructor.
// Catches: An earlier unit arm rejecting an unobserved malformed inner tag.
TEST_F(BytecodeInterpreterTest, SemanticSumUnitPatternsAreShallow) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Empty = 0, Wrapped(Inner) = 1 }
enum Shell: u1 { Empty = 0, Wrap(Outer) = 1 }
fn matched(x: Outer) -> bool {
  match x { Outer::Empty => false, Outer::Wrapped(_) => true }
}
fn conditional(x: Outer) -> bool {
  if let Outer::Empty = x { false } else { true }
}
fn tuple_pattern(x: Outer) -> bool {
  match (x, u1:0) { (Outer::Empty, _) => false, _ => true }
}
fn nested_pattern(x: Outer) -> bool {
  match Shell::Wrap(x) { Shell::Wrap(Outer::Empty) => false, _ => true }
}
)";
  const InterpValue wrapped = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(1, 1),
       InterpValue::MakeTuple({InterpValue::MakeUBits(10, 0x3e5)})});
  for (std::string_view function :
       {"matched", "conditional", "tuple_pattern", "nested_pattern"}) {
    SCOPED_TRACE(function);
    EXPECT_THAT(Interpret(kProgram, function, {wrapped}),
                IsOkAndHolds(InterpValue::MakeBool(true)));
  }
}

TEST_F(BytecodeInterpreterTest, SemanticSumConstantAndRuntimePatterns) {
  constexpr std::string_view kImported = R"(
pub enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
pub enum Outer: u1 { Empty = 0, Wrapped(Inner) = 1 }
pub const EMPTY = Outer::Empty;
)";
  constexpr std::string_view kProgram = R"(
import imported;
type Outer = imported::Outer;
const EMPTY = Outer::Empty;
fn named(x: Outer) -> bool { match x { EMPTY => true, _ => false } }
fn loaded(x: Outer) -> bool {
  let wrapped = Outer::Wrapped(imported::Inner::Small(u4:0));
  match x { wrapped => true, _ => false }
}
fn module_constant(x: Outer) -> bool {
  match x { imported::EMPTY => true, _ => false }
}
)";
  for (std::string_view function : {"named", "loaded", "module_constant"}) {
    for (int64_t tag : {0, 1}) {
      SCOPED_TRACE(function);
      SCOPED_TRACE(tag);
      ImportData import_data = CreateImportDataForTest();
      XLS_ASSERT_OK(
          ParseAndTypecheck(kImported, "imported.x", "imported", &import_data));
      const InterpValue incoming = InterpValue::MakeTuple(
          {InterpValue::MakeUBits(1, tag),
           InterpValue::MakeTuple({InterpValue::MakeUBits(10, 0x3e5)})});
      const auto result = Interpret(kProgram, function, {incoming},
                                    BytecodeInterpreterOptions(), &import_data);
      // The let binding requires both Wrapped and an inner Small tag.
      EXPECT_THAT(result, IsOkAndHolds(InterpValue::MakeBool(
                              tag == 0 && function != "loaded")));
    }
  }
}

// Verifies: Constants reuse observations at overlapping structural paths.
// Catches: Type-pointer keys, distinct-path aliasing, or stale dispatch state.
TEST_F(BytecodeInterpreterTest,
       SemanticSumConstantObservationPathsAndLifetime) {
  constexpr std::string_view kProgram = R"(
enum Inner: u1 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Empty = 0, Wrap(Inner) = 1 }
const ONE = Inner::Small(u4:1);
const TWO = Inner::Small(u4:2);
const WRAPPED = Outer::Wrap(ONE);
const PAIR = (Outer::Wrap(TWO), WRAPPED);
fn select(x: Outer) -> u32 {
  match (x, WRAPPED) {
    (Outer::Wrap(ONE), Outer::Empty) => u32:90,
    PAIR => u32:2,
    (Outer::Wrap(TWO), _) => u32:91,
    (WRAPPED, WRAPPED) => u32:1,
    (Outer::Wrap(Inner::Small(v)), Outer::Wrap(ONE)) => v as u32,
    _ => u32:0,
  }
}
fn main(x: Outer) -> (u32, Outer) {
  let total = for (item, total) in [x, Outer::Wrap(TWO), x] {
    let n = select(item);
    let next = match item {
      WRAPPED => match Outer::Wrap(Inner::Small(u4:3)) {
        WRAPPED => u32:90,
        Outer::Wrap(Inner::Small(v)) => v as u32,
        _ => u32:0,
      },
      _ => select(item),
    };
    total + n + next
  }(u32:0);
  (total, x)
}
)";
  // Inactive inner padding is dirty. Descendant-first, ancestor-first, and
  // distinct tuple paths must agree without changing the returned raw image.
  const InterpValue dirty = internal::CreateEncodedSumTuple(
      InterpValue::MakeUBits(1, 1), InterpValue::MakeUBits(9, 0xf1));
  EXPECT_THAT(
      Interpret(kProgram, "main", {dirty}),
      IsOkAndHolds(InterpValue::MakeTuple({InterpValue::MakeU32(12), dirty})));
}

TEST_F(BytecodeInterpreterTest, SemanticSumPatternsStopAtFirstMismatch) {
  constexpr std::string_view kProgram = R"(
enum Code: u2 { Valid = 0 }
enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u1 { Other(u1) = 0, Wrap(Inner, Code) = 1 }
const OTHER = Outer::Other(u1:0);
const EXPECTED = (true, OTHER);
fn ordered(x: Outer) -> bool {
  match (false, x) { EXPECTED => true, _ => false }
}
fn first_constructor(x: Outer) -> bool {
  match x { Outer::Wrap(_, _) => true, OTHER => false, _ => false }
}
fn alternatives(x: Outer, take_first: bool) -> bool {
  let other = OTHER;
  match (x, take_first) {
    (Outer::Wrap(_, _), true) | (other, _) => true,
    _ => false,
  }
}
)";
  const auto raw = [](int64_t inner_tag, int64_t code) {
    return internal::CreateEncodedSumTuple(
        InterpValue::MakeUBits(1, 1),
        InterpValue::MakeUBits(12, (inner_tag << 10) | code));
  };
  const InterpValue invalid_scrutinee = raw(3, 0);
  EXPECT_THAT(Interpret(kProgram, "ordered", {raw(3, 3)}),
              IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(Interpret(kProgram, "first_constructor", {invalid_scrutinee}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(Interpret(kProgram, "alternatives",
                        {invalid_scrutinee, InterpValue::MakeBool(true)}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(Interpret(kProgram, "alternatives",
                        {invalid_scrutinee, InterpValue::MakeBool(false)}),
              IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(Interpret(kProgram, "ordered", {invalid_scrutinee}),
              IsOkAndHolds(InterpValue::MakeBool(false)));
}

TEST_F(BytecodeInterpreterTest, SemanticSumNestedPatternAndMatchEntry) {
  constexpr std::string_view kProgram = R"(
enum Code: u2 { Valid = 0 }
enum Inner: u2 { Empty = 0, Carry(Code) = 1, Big(u8) = 2 }
enum Outer: u1 { Wrap(Inner) = 0, Wide(u16) = 1 }
fn nested_pattern(x: Outer) -> bool {
  match x { Outer::Wrap(Inner::Empty) => false, _ => true }
}
fn nested_match(x: Outer) -> bool {
  match x {
    Outer::Wrap(inner) => match inner { Inner::Empty => false, _ => true },
    _ => false,
  }
}
fn matching_payload(x: Outer) -> bool {
  match x { Outer::Wrap(Inner::Carry(code)) => code == Code::Valid, _ => false }
}
fn alternatives(x: Outer, skip: bool) -> bool {
  match (x, skip) {
    (Outer::Wrap(_), true) | (Outer::Wrap(Inner::Carry(Code::Valid)), _) => true,
    _ => false,
  }
}
fn ignore(x: Outer) -> bool {
  match x { Outer::Wrap(_) => true, _ => false }
}
)";
  // Carry(Valid), Carry(undeclared Code), and an undeclared Inner tag.
  for (int64_t inner : {0x100, 0x103, 0x300}) {
    SCOPED_TRACE(inner);
    const InterpValue incoming = InterpValue::MakeTuple(
        {InterpValue::MakeUBits(1, 0),
         InterpValue::MakeTuple({InterpValue::MakeUBits(16, inner)})});
    EXPECT_THAT(Interpret(kProgram, "ignore", {incoming}),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    EXPECT_THAT(Interpret(kProgram, "nested_pattern", {incoming}),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    EXPECT_THAT(Interpret(kProgram, "alternatives",
                          {incoming, InterpValue::MakeBool(true)}),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    const auto nested_match = Interpret(kProgram, "nested_match", {incoming});
    if (inner != 0x300) {
      EXPECT_THAT(nested_match, IsOkAndHolds(InterpValue::MakeBool(true)));
    } else {
      EXPECT_THAT(nested_match, StatusIs(absl::StatusCode::kInternal,
                                         HasSubstr("malformed value")));
    }
    for (const auto& observed :
         {Interpret(kProgram, "matching_payload", {incoming}),
          Interpret(kProgram, "alternatives",
                    {incoming, InterpValue::MakeBool(false)})}) {
      if (inner == 0x103) {
        EXPECT_THAT(observed,
                    StatusIs(absl::StatusCode::kInternal, HasSubstr("Code")));
      } else {
        EXPECT_THAT(observed,
                    IsOkAndHolds(InterpValue::MakeBool(inner == 0x100)));
      }
    }
  }
}

// Verifies: Reuse is confined to dispatch, not the body, loop, or next match.
// Catches: Stale payloads across matches and collisions between tuple paths.
TEST_F(BytecodeInterpreterTest, SemanticSumMatchObservationLifetime) {
  constexpr std::string_view kProgram = R"(
enum Message: u1 { Small(u4) = 0, Big(u8) = 1 }
fn main() -> u32 {
  for (x, total) in [Message::Small(u4:1), Message::Big(u8:8),
                     Message::Small(u4:3)] {
    let first = match (x, Message::Small(u4:7)) {
      (Message::Small(u4:0), _) | (Message::Small(u4:1), _) => u32:1,
      (Message::Small(v), Message::Small(w)) => (v + w) as u32,
      (Message::Big(v), _) => match Message::Small((v as u4) + u4:1) {
        Message::Small(w) => w as u32,
        _ => u32:0,
      },
      _ => u32:0,
    };
    let second = match x {
      Message::Small(v) => v as u32,
      Message::Big(v) => v as u32,
    };
    total + first + second
  }(u32:0)
}
)";
  // (1 + 1) + (9 + 8) + (10 + 3).
  EXPECT_THAT(Interpret(kProgram, "main"),
              IsOkAndHolds(InterpValue::MakeU32(32)));
}

// Verifies: Tracing formats dirty sums without changing the returned bits.
// Catches: Padding becoming visible or being rewritten during observation.
TEST_F(BytecodeInterpreterTest,
       SemanticSumTracingPreservesDirtyRepresentation) {
  const InterpValue dirty = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(2, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0xfa)})});
  DslxInterpreterEvents events;
  EXPECT_THAT(Interpret(kTransparentSumProgram, "trace_value", {dirty},
                        BytecodeInterpreterOptions(), nullptr, &events),
              IsOkAndHolds(dirty));
  EXPECT_THAT(events.GetTraceMessageStrings(),
              ElementsAre("Message::Small(10)"));

  DslxInterpreterEvents call_events;
  BytecodeInterpreterOptions call_options;
  call_options.trace_calls(true);
  EXPECT_THAT(Interpret(kTransparentSumProgram, "identity", {dirty},
                        call_options, nullptr, &call_events),
              IsOkAndHolds(dirty));
  EXPECT_THAT(call_events.GetTraceMessageStrings(),
              ElementsAre("identity(Message::Small(10))",
                          "identity(...) => Message::Small(10)"));
}

TEST_F(BytecodeInterpreterTest,
       SemanticSumEqualityIgnoresNestedTagsAfterAMismatch) {
  const InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(2, 3),
       InterpValue::MakeTuple({InterpValue::MakeUBits(8, 0xe5)})});
  const InterpValue wrapped = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(1, 0),
       InterpValue::MakeTuple({InterpValue::MakeUBits(16, 0x3e5)})});
  const InterpValue wide = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(1, 1),
       InterpValue::MakeTuple({InterpValue::MakeUBits(16, 0)})});
  for (bool reverse : {false, true}) {
    EXPECT_THAT(Interpret(kTransparentSumProgram, "outer_equal",
                          {reverse ? wide : wrapped, reverse ? wrapped : wide}),
                IsOkAndHolds(InterpValue::MakeBool(false)));
  }
  const InterpValue lhs =
      InterpValue::MakeTuple({InterpValue::MakeUBits(1, 0), malformed});
  const InterpValue rhs =
      InterpValue::MakeTuple({InterpValue::MakeUBits(1, 1), malformed});
  EXPECT_THAT(Interpret(kTransparentSumProgram, "tuple_equal", {lhs, rhs}),
              IsOkAndHolds(InterpValue::MakeBool(false)));
}

TEST_F(BytecodeInterpreterTest, NamedSumConstantMatchesClosedConstructor) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u2 { Empty = 0, Wrapped(Inner) = 1 }
const EMPTY = Outer::Empty;
const SMALL = Outer::Wrapped(Inner::Small(u4:5));
fn named(x: Outer) -> u2 {
  const LOCAL = SMALL;
  match x { EMPTY => u2:1, LOCAL => u2:2, _ => u2:0 }
}
fn projected(x: Outer) -> u2 {
  const (LOCAL,) = (SMALL,);
  match x { EMPTY => u2:1, LOCAL => u2:2, _ => u2:0 }
}
fn spelled(x: Outer) -> u2 {
  match x {
    Outer::Empty => u2:1,
    Outer::Wrapped(Inner::Small(u4:5)) => u2:2,
    _ => u2:0,
  }
}
fn folded() -> u2 {
  const match SMALL { EMPTY => u2:1, SMALL => u2:2, _ => u2:0 }
}
)";
  auto outer = [](int64_t tag, int64_t payload) {
    return internal::CreateEncodedSumTuple(InterpValue::MakeUBits(2, tag),
                                           InterpValue::MakeUBits(10, payload));
  };
  for (std::string_view function : {"named", "projected", "spelled"}) {
    SCOPED_TRACE(function);
    for (auto [input, expected] :
         {std::pair{outer(0, 0x3ff), 1},     // Empty with inactive payload.
          std::pair{outer(1, 0x0e5), 2},     // Small(5) with inactive padding.
          std::pair{outer(1, 0x0e4), 0},     // Small(4).
          std::pair{outer(1, 0x105), 0},     // Big(5).
          std::pair{outer(1, 0x3e5), 0}}) {  // Undeclared inner tag.
      EXPECT_THAT(Interpret(kProgram, function, {input}),
                  IsOkAndHolds(InterpValue::MakeUBits(2, expected)));
    }
    EXPECT_THAT(
        Interpret(kProgram, function, {outer(3, 0)}),
        StatusIs(absl::StatusCode::kInternal, HasSubstr("malformed value")));
  }
  EXPECT_THAT(Interpret(kProgram, "folded", {}),
              IsOkAndHolds(InterpValue::MakeUBits(2, 2)));
}

TEST_F(BytecodeInterpreterTest, ClosedSumPatternWithAggregatePayload) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
struct Fields { items: Inner[2] }
enum Outer { Wrap((Fields, bool)), Empty }
const FIVE = Inner::Small(u4:5);
const PAYLOAD = (Fields { items: [FIVE, FIVE] }, true);
const EXPECTED = Outer::Wrap(PAYLOAD);
fn main(x: Inner) -> bool {
  let value = Outer::Wrap((Fields { items: [FIVE, x] }, true));
  match value { EXPECTED => true, _ => false }
}
fn field(x: Inner) -> bool {
  let value = Outer::Wrap((Fields { items: [FIVE, x] }, true));
  match value { Outer::Wrap(PAYLOAD) => true, _ => false }
}
)";
  for (auto [tag, payload, expected] :
       {std::tuple{0, 0xe5, true}, std::tuple{0, 0xe4, false},
        std::tuple{3, 0xe5, false}}) {
    InterpValue inner = internal::CreateEncodedSumTuple(
        InterpValue::MakeUBits(2, tag), InterpValue::MakeU8(payload));
    for (std::string_view fn : {"main", "field"}) {
      SCOPED_TRACE(fn);
      EXPECT_THAT(Interpret(kProgram, fn, {inner}),
                  IsOkAndHolds(InterpValue::MakeBool(expected)));
    }
  }
}

TEST_F(BytecodeInterpreterTest, SumPatternsCheckOnlyReachedEnumMembers) {
  constexpr std::string_view kImported = R"(
pub enum Code: u2 { Ok = 0 }
pub enum Box: u2 { Wrap((u8, Code)) = 0, Empty = 1 }
pub const PAIR = (u8:7, Code::Ok);
pub const WANTED = Box::Wrap(PAIR);
)";
  constexpr std::string_view kProgram = R"(
import imported;
type Code = imported::Code;
type Box = imported::Box;
const PAIR = imported::PAIR;
const WANTED = Box::Wrap(PAIR);
fn spelled(x: Box) -> bool {
  match x { Box::Wrap((u8:7, Code::Ok)) => true, _ => false }
}
fn named(x: Box) -> bool { match x { WANTED => true, _ => false } }
fn qualified(x: Box) -> bool { match x { imported::WANTED => true, _ => false } }
fn field(x: Box) -> bool { match x { Box::Wrap(PAIR) => true, _ => false } }
fn projected(x: Box) -> bool {
  const (LOCAL,) = (PAIR,);
  match x { Box::Wrap(LOCAL) => true, _ => false }
}
fn bind(x: Box) -> bool {
  match x { Box::Wrap((u8:7, code)) => code == Code::Ok, _ => false }
}
fn load(x: Box) -> bool {
  let ok = Code::Ok;
  match x { Box::Wrap((u8:7, ok)) => true, _ => false }
}
fn compare_then_read(x: Box) -> bool {
  let expected = Box::Wrap((u8:9, Code::Ok));
  match x {
    expected => true,
    Box::Wrap((u8:7, Code::Ok)) => true,
    _ => false,
  }
}
fn bind_pair(x: Box) -> bool {
  match x { Box::Wrap(pair) => pair == PAIR, _ => false }
}
fn load_pair(x: Box) -> bool {
  let pair = PAIR;
  match x { Box::Wrap(pair) => true, _ => false }
}
fn ignore(x: Box) -> bool {
  match x { Box::Wrap((u8:7, _)) => true, _ => false }
}
enum Packet { Both((Box, bool), bool), Empty }
const FIELDS = (WANTED, true);
fn closed(x: Box) -> bool {
  let packet = Packet::Both((x, true), true);
  match packet { Packet::Both(FIELDS, true) => true, _ => false }
}
fn by_value(x: Box) -> bool {
  let expected = WANTED;
  match x { expected => true, _ => false }
}
fn open_field(x: Box) -> bool {
  let packet = Packet::Both((x, true), true);
  match packet { Packet::Both(FIELDS, _) => true, _ => false }
}
)";
  XLS_ASSERT_OK(
      ParseAndTypecheck(kImported, "imported.x", "imported", &*import_data_));
  XLS_ASSERT_OK_AND_ASSIGN(TypecheckedModule tm, ParseAndTypecheckOrPrintError(
                                                     kProgram, &*import_data_));
  using Result = testing::Matcher<const absl::StatusOr<InterpValue>&>;
  const Result bad_code = StatusIs(
      absl::StatusCode::kInternal,
      AllOf(HasSubstr("Code"), HasSubstr("expected a declared member")));
  const Result yes = IsOkAndHolds(InterpValue::MakeBool(true));
  const Result no = IsOkAndHolds(InterpValue::MakeBool(false));
  for (const auto& [name, wrong_byte, right_byte] :
       {std::tuple{"spelled", no, bad_code}, std::tuple{"named", no, bad_code},
        std::tuple{"qualified", no, bad_code},
        std::tuple{"field", no, bad_code},
        std::tuple{"projected", no, bad_code}, std::tuple{"bind", no, bad_code},
        std::tuple{"load", no, bad_code},
        std::tuple{"compare_then_read", no, bad_code},
        std::tuple{"closed", no, bad_code},
        // Binding or loading the ordinary tuple exposes all its members.
        std::tuple{"bind_pair", bad_code, bad_code},
        std::tuple{"load_pair", bad_code, bad_code},
        std::tuple{"ignore", no, yes}, std::tuple{"by_value", no, no},
        std::tuple{"open_field", no, no}}) {
    SCOPED_TRACE(name);
    XLS_ASSERT_OK_AND_ASSIGN(Function * fn,
                             tm.module->GetMemberOrError<Function>(name));
    XLS_ASSERT_OK_AND_ASSIGN(
        auto bytecode, BytecodeEmitter::Emit(&*import_data_, tm.type_info, *fn,
                                             ParametricEnv()));
    auto run = [&](int64_t byte, int64_t code) {
      return BytecodeInterpreter::Interpret(
          &*import_data_, bytecode.get(),
          {internal::CreateEncodedSumTuple(
              InterpValue::MakeUBits(2, 0),
              InterpValue::MakeUBits(10, (byte << 2) | code))});
    };
    EXPECT_THAT(run(8, 2), wrong_byte);
    EXPECT_THAT(run(7, 2), right_byte);
    EXPECT_THAT(run(7, 0), yes);
  }
}

TEST_F(BytecodeInterpreterTest, ClosedSumPatternsVisitStructsAndArraysInOrder) {
  constexpr std::string_view kProgram = R"(
enum Code: u2 { Ok = 0, Other = 1 }
struct Fields { flag: bool, codes: Code[2] }
enum Message: u1 { Data(Fields) = 0, End = 1 }
const WANTED = Message::Data(Fields { flag: true, codes: [Code::Ok, Code::Ok] });
fn main(x: Message) -> bool { match x { WANTED => true, _ => false } }
)";
  auto match = [&](int64_t payload) {
    return Interpret(
        kProgram, "main",
        {internal::CreateEncodedSumTuple(InterpValue::MakeUBits(1, 0),
                                         InterpValue::MakeUBits(5, payload))});
  };
  // The flag precedes the array. Index zero occupies the low two bits.
  EXPECT_THAT(match(0b10000), IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(match(0b00010), IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(match(0b11001), IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(match(0b11000),
              StatusIs(absl::StatusCode::kInternal, HasSubstr("Code")));
}

TEST_F(BytecodeInterpreterTest, SumPatternsObserveFieldsInDeclarationOrder) {
  constexpr std::string_view kProgram = R"(
enum Code: u1 { Ok = 0 }
enum Leaf: u1 { Other = 0, Some(Code) = 1 }
enum Root: u1 { Pair { first: Leaf, second: Leaf } = 0, None = 1 }
const WANTED = Root::Pair { first: Leaf::Other, second: Leaf::Some(Code::Ok) };
fn named(x: Root) -> bool {
  match x { WANTED => true, _ => false }
}
fn declared(x: Root) -> bool {
  match x { Root::Pair { first: Leaf::Other, second: Leaf::Some(Code::Ok) } => true, _ => false }
}
fn reversed(x: Root) -> bool {
  match x { Root::Pair { second: Leaf::Some(Code::Ok), first: Leaf::Other } => true, _ => false }
}
fn nested(x: Root) -> bool {
  match (x, true) {
    (Root::Pair { second: Leaf::Some(Code::Ok), first: Leaf::Other }, _) => true,
    _ => false,
  }
}
fn open_pattern(x: Root) -> bool {
  let expected = Leaf::Other;
  match x {
    Root::Pair { second: Leaf::Some(Code::Ok), first: expected } => true,
    _ => false,
  }
}
)";
  auto pair = [](int64_t payload) {
    return internal::CreateEncodedSumTuple(InterpValue::MakeUBits(1, 0),
                                           InterpValue::MakeUBits(4, payload));
  };
  for (std::string_view fn :
       {"named", "declared", "reversed", "nested", "open_pattern"}) {
    SCOPED_TRACE(fn);
    EXPECT_THAT(Interpret(kProgram, fn, {pair(0b0010)}),
                IsOkAndHolds(InterpValue::MakeBool(true)));
    // The first field misses before the invalid Code in the second is reached.
    EXPECT_THAT(Interpret(kProgram, fn, {pair(0b1011)}),
                IsOkAndHolds(InterpValue::MakeBool(false)));
    EXPECT_THAT(Interpret(kProgram, fn, {pair(0b0011)}),
                StatusIs(absl::StatusCode::kInternal, HasSubstr("Code")));
  }
}

TEST_F(BytecodeInterpreterTest, SemanticSumWithUndeclaredTagEqualsItself) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 {
  None = 0,
  Some(u32) = 1,
}

fn main(x: Option) -> bool {
  x == x
}
)";
  InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple(
           {InterpValue::MakeUBits(/*bit_count=*/32, /*value=*/7)})});
  EXPECT_THAT(Interpret(kProgram, "main", {malformed}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
}

TEST_F(BytecodeInterpreterTest, SemanticSumRuntimeOperandsAndNamedOrder) {
  constexpr std::string_view kProgram = R"(
enum E {
  Unit,
  Tuple(u32, u32),
  Named { first: u32, second: u32 },
}

fn main(first: u32, second: u32) -> u32 {
  let positional = E::Tuple(u32:10, second);
  let named = E::Named { second: trace!(second), first: trace!(first) };
  let positional_value = match positional {
    E::Tuple(a, b) => a * u32:2 + b,
    _ => u32:0,
  };
  let named_value = match named {
    E::Named { second: b, first: a } => a * u32:10 + b,
    _ => u32:0,
  };
  positional_value + named_value
}
)";
  DslxInterpreterEvents events;
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue result,
      Interpret(kProgram, "main",
                {InterpValue::MakeU32(3), InterpValue::MakeU32(5)},
                BytecodeInterpreterOptions(), nullptr, &events));
  EXPECT_EQ(result, InterpValue::MakeU32(60));
  // Construction visits declaration slots even when source fields are reversed.
  EXPECT_THAT(events.GetTraceMessageStrings(),
              ElementsAre("trace of first: 3", "trace of second: 5"));
}

TEST_F(BytecodeInterpreterTest, MatchAlternativesStopAtFirstSuccess) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
enum Outer: u2 { Empty = 0, Wrapped(Inner) = 1 }
fn constructor_first(x: Outer, other: Outer) -> bool {
  match x {
    Outer::Wrapped(_) | other => { trace_fmt!("group"); true },
    _ => { trace_fmt!("fallback"); false },
  }
}
fn value_first(x: Outer, other: Outer) -> bool {
  match x { other | Outer::Wrapped(_) => true, _ => false }
}
fn accepts(flag: bool, x: Outer, expected: Outer) -> bool {
  match (flag, x) {
    (true, _) | (_, expected) => true,
    _ => false,
  }
}
)";
  auto outer = [](int64_t tag, int64_t payload) {
    return internal::CreateEncodedSumTuple(InterpValue::MakeUBits(2, tag),
                                           InterpValue::MakeUBits(10, payload));
  };
  const InterpValue empty = outer(0, 0);
  const InterpValue wrapped = outer(1, 0x005);
  const InterpValue invalid_nested = outer(1, 0x3e5);  // Inner tag 3.
  const auto malformed =
      StatusIs(absl::StatusCode::kInternal,
               HasSubstr("Semantic sum observer received a malformed value"));
  for (std::string_view function : {"constructor_first", "value_first"}) {
    SCOPED_TRACE(function);
    EXPECT_THAT(Interpret(kProgram, function, {outer(3, 0), empty}), malformed);
  }
  auto check_trace = [&](const InterpValue& x, const InterpValue& other,
                         bool selected) {
    DslxInterpreterEvents events;
    EXPECT_THAT(Interpret(kProgram, "constructor_first", {x, other},
                          BytecodeInterpreterOptions(), nullptr, &events),
                IsOkAndHolds(InterpValue::MakeBool(selected)));
    EXPECT_THAT(events.GetTraceMessageStrings(),
                ElementsAre(selected ? "group" : "fallback"));
  };
  check_trace(invalid_nested, empty, true);  // First, skipping equality.
  check_trace(empty, empty, true);           // Second only.
  check_trace(wrapped, wrapped, true);       // Both.
  check_trace(empty, wrapped, false);        // Neither.
  EXPECT_THAT(Interpret(kProgram, "value_first", {invalid_nested, empty}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  auto accepts = [&](bool flag, const InterpValue& expected) {
    return Interpret(kProgram, "accepts",
                     {InterpValue::MakeBool(flag), invalid_nested, expected});
  };
  EXPECT_THAT(accepts(true, empty), IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(accepts(false, empty), IsOkAndHolds(InterpValue::MakeBool(false)));
  EXPECT_THAT(accepts(false, outer(1, 0x301)),
              IsOkAndHolds(InterpValue::MakeBool(true)));
  EXPECT_THAT(accepts(false, wrapped),
              IsOkAndHolds(InterpValue::MakeBool(false)));
}

TEST_F(BytecodeInterpreterTest, SemanticSumAssertionsUseTypedEquality) {
  constexpr std::string_view kProgram = R"(
#![feature(generics)]
enum Inner: u2 { Byte(u8) = 0, End = 1 }
enum Code: u2 { Ok = 0 }
enum Outer: u1 { Wrap(Inner) = 0, Status(Code) = 1 }
fn check<T: type>(x: T, y: T, equal: bool) {
  if equal { assert_eq(x, y) } else { assert_ne(x, y) }
}
fn direct(x: Inner, y: Inner, equal: bool) { check(x, y, equal) }
fn nested(x: Outer, y: Outer, equal: bool) { check(x, y, equal) }
)";
  auto outer = [](int64_t tag, int64_t payload) {
    return internal::CreateEncodedSumTuple(InterpValue::MakeUBits(1, tag),
                                           InterpValue::MakeUBits(10, payload));
  };
  const InterpValue invalid = MakeByteOrEnd(3, 1);
  const InterpValue byte = MakeByteOrEnd(0, 7);
  for (const auto& [entry, lhs, rhs, equal, lhs_text, rhs_text] :
       {std::tuple{"direct", invalid, MakeByteOrEnd(3, 2), true,
                   "lhs: <Sum tag u2:3", "rhs: <Sum tag u2:3"},
        std::tuple{"direct", invalid, MakeByteOrEnd(2, 1), false,
                   "lhs: <Sum tag u2:3", "rhs: <Sum tag u2:2"},
        std::tuple{"direct", invalid, byte, false, "lhs: <Sum tag u2:3",
                   "rhs: Inner::Byte(u8:7)"},
        std::tuple{"direct", byte, invalid, false, "lhs: Inner::Byte(u8:7)",
                   "rhs: <Sum tag u2:3"},
        std::tuple{"direct", MakeByteOrEnd(1, 1), MakeByteOrEnd(1, 2), true,
                   "lhs: Inner::End", "rhs: Inner::End"},
        std::tuple{"nested", outer(0, 0x301), outer(0, 0x302), true,
                   "lhs: <Sum tag u2:3", "rhs: <Sum tag u2:3"},
        std::tuple{"nested", outer(0, 0x301), outer(0, 7), false,
                   "lhs: <Sum tag u2:3", "rhs: Outer::Wrap(Inner::Byte(u8:7))"},
        std::tuple{"nested", outer(1, 2), outer(1, 2), true, "lhs: <Enum value",
                   "rhs: <Enum value"},
        std::tuple{"nested", outer(1, 2), outer(1, 0), false,
                   "lhs: <Enum value", "rhs: Outer::Status(Code::Ok"}}) {
    SCOPED_TRACE(entry);
    SCOPED_TRACE(lhs.ToString());
    SCOPED_TRACE(rhs.ToString());
    EXPECT_THAT(
        Interpret(kProgram, entry, {lhs, rhs, InterpValue::MakeBool(equal)}),
        IsOkAndHolds(InterpValue::MakeUnit()));
    EXPECT_THAT(
        Interpret(kProgram, entry, {lhs, rhs, InterpValue::MakeBool(!equal)}),
        StatusIs(absl::StatusCode::kInternal,
                 AllOf(HasSubstr("FailureError: test.x:"),
                       HasSubstr(equal ? "were equal" : "were not equal"),
                       HasSubstr(lhs_text), HasSubstr(rhs_text))));
  }
}

TEST_F(BytecodeInterpreterTest, AssertEqReportsFirstSemanticArrayDifference) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Byte(u8) = 0, End = 1 }
fn main(x: Inner[2], y: Inner[2]) { assert_eq(x, y) }
)";
  // Index 0 differs in raw bits only. Both full arrays are unprintable.
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue lhs,
      InterpValue::MakeArray({MakeByteOrEnd(3, 1), MakeByteOrEnd(0, 7)}));
  for (const auto& [last, expected] :
       {std::pair{MakeByteOrEnd(0, 9), "Inner::Byte(u8:9)"},
        std::pair{MakeByteOrEnd(2, 9), "<Sum tag u2:2"}}) {
    XLS_ASSERT_OK_AND_ASSIGN(
        InterpValue rhs, InterpValue::MakeArray({MakeByteOrEnd(3, 2), last}));
    EXPECT_THAT(
        Interpret(kProgram, "main", {lhs, rhs}),
        StatusIs(absl::StatusCode::kInternal,
                 AllOf(HasSubstr("FailureError: test.x:3:"),
                       HasSubstr("were not equal"),
                       HasSubstr(
                           "first differing index: 1 :: Inner::Byte(u8:7) vs "),
                       HasSubstr(expected))));
  }
}

// Negative test: Malformed tags report errors before normal or invalid raw arms.
TEST_F(BytecodeInterpreterTest, SemanticSumMatchRejectsMalformedInput) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 {
  None = 0,
  Some(u32) = 1,
}

fn main(x: Option) -> u32 {
  match x {
    Option::None => u32:0,
    Option::Some(v) => v,
    invalid!(raw) => raw as u32,
  }
}
fn named(x: Option) -> u32 {
  match x { _bound => u32:0, invalid! => u32:1 }
}
)";
  InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple(
           {InterpValue::MakeUBits(/*bit_count=*/32, /*value=*/7)})});
  for (std::string_view function : {"main", "named"}) {
    EXPECT_THAT(
        Interpret(kProgram, function, {malformed}),
        StatusIs(
            absl::StatusCode::kInternal,
            HasSubstr("Semantic sum observer received a malformed value")));
  }
}

TEST_F(BytecodeInterpreterTest, FailSemanticSumValueIsOpaqueInPhase1) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
}

fn doomed() -> Option {
  let x = Option::Some(u32:42);
  fail!("failure", x)
}
)";
  absl::StatusOr<InterpValue> value = Interpret(kProgram, "doomed");
  EXPECT_THAT(value.status(),
              StatusIs(absl::StatusCode::kInternal,
                       AllOf(HasSubstr("<semantic sum value omitted>"),
                             Not(HasSubstr("u32:42")))));
}

TEST_F(BytecodeInterpreterTest, FailTokenReportsOriginalFailure) {
  constexpr std::string_view kProgram = R"(
fn doomed(x: token) -> token {
  fail!("failure", x)
}
)";
  const InterpValue token = InterpValue::MakeToken();
  EXPECT_THAT(Interpret(kProgram, "doomed", {token}).status(),
              StatusIs(absl::StatusCode::kInternal,
                       AllOf(HasSubstr("program being interpreted failed"),
                             HasSubstr("token:"),
                             Not(HasSubstr("Cannot format a token type")))));
}

TEST_F(BytecodeInterpreterTest, SemanticSumChainedIfLetUsesDistinctSumTypes) {
  constexpr std::string_view kProgram = R"(
enum First {
  Missing,
  Found(u32),
}

enum Second {
  Absent,
  Present(u32),
}

fn choose(first: First, second: Second) -> u32 {
  if let First::Found(value) = first {
    value
  } else if let Second::Present(value) = second {
    value
  } else {
    u32:0
  }
}

fn main() -> (u32, u32, u32) {
  (
    choose(First::Found(u32:7), Second::Present(u32:9)),
    choose(First::Missing, Second::Present(u32:9)),
    choose(First::Missing, Second::Absent)
  )
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(*values,
              ElementsAre(InterpValue::MakeU32(7), InterpValue::MakeU32(9),
                          InterpValue::MakeU32(0)));
}

TEST_F(BytecodeInterpreterTest,
       SemanticSumIfLetChecksOnlyTheRootTagForValidity) {
  constexpr std::string_view kProgram = R"(
enum Option: u2 {
  None = 0,
  Some(u32) = 1,
}

enum Wrapped: u1 { Empty = 0, Item(Option) = 1 }

fn root(x: Option) -> u32 {
  if let Option::Some(v) = x { v } else { u32:0 }
}
fn nested(x: Wrapped) -> u32 {
  if let Wrapped::Item(Option::Some(v)) = x { v } else { u32:0 }
}
)";
  InterpValue malformed = InterpValue::MakeTuple(
      {InterpValue::MakeUBits(/*bit_count=*/2, /*value=*/3),
       InterpValue::MakeTuple(
           {InterpValue::MakeUBits(/*bit_count=*/32, /*value=*/7)})});
  EXPECT_THAT(
      Interpret(kProgram, "root", {malformed}),
      StatusIs(absl::StatusCode::kInternal,
               HasSubstr("Semantic sum observer received a malformed value")));
  // Item carries the same Option wire image; only the nested comparison misses.
  const InterpValue wrapped = internal::CreateEncodedSumTuple(
      InterpValue::MakeUBits(1, 1),
      InterpValue::MakeUBits(34, (int64_t{3} << 32) | 7));
  EXPECT_THAT(Interpret(kProgram, "nested", {wrapped}),
              IsOkAndHolds(InterpValue::MakeU32(0)));
}

TEST_F(BytecodeInterpreterTest, IfLetLoweringPreservesLocalConstMatchPattern) {
  constexpr std::string_view kProgram = R"(
enum Inner: u2 { Small(u4) = 0, Big(u8) = 1 }
enum E: u2 { A = 0, B(Inner) = 1 }

fn contains_if_let(x: E) -> bool {
  if let E::B(_) = x { true } else { false }
}

fn main(x: E) -> bool {
  const LAST = E::A;
  match x { LAST => true, _ => false }
}
)";
  // Lowering the unrelated if let clones the module. LAST still denotes the
  // constructor A, so an input tagged B misses without observing its child.
  const InterpValue malformed_child = internal::CreateEncodedSumTuple(
      InterpValue::MakeUBits(2, 1), InterpValue::MakeUBits(10, 0x3e5));
  EXPECT_THAT(Interpret(kProgram, "main", {malformed_child}),
              IsOkAndHolds(InterpValue::MakeBool(false)));
  const InterpValue a = internal::CreateEncodedSumTuple(
      InterpValue::MakeUBits(2, 0), InterpValue::MakeUBits(10, 0x3ff));
  EXPECT_THAT(Interpret(kProgram, "main", {a}),
              IsOkAndHolds(InterpValue::MakeBool(true)));
}

TEST_F(BytecodeInterpreterTest, ZeroMacroSemanticSumUsesZeroDiscriminant) {
  constexpr std::string_view kProgram = R"(
enum Message : u3 {
  Request(u8) = 3,
  Idle(u8, bool) = 0,
}

fn main() -> (bool, u8, bool) {
  match zero!<Message>() {
    Message::Idle(code, ack) => (true, code, ack),
    _ => (false, u8:255, true),
  }
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(*values,
              ElementsAre(InterpValue::MakeBool(true), InterpValue::MakeU8(0),
                          InterpValue::MakeBool(false)));
}

TEST_F(BytecodeInterpreterTest,
       SemanticSumConstructorWithInactiveEmptyEnumPayload) {
  constexpr std::string_view kProgram = R"(
enum Empty: u2 {
}

enum MaybeImpossible {
  Unit,
  Impossible(Empty),
}

fn main() -> bool {
  MaybeImpossible::Unit == MaybeImpossible::Unit
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main"));
  EXPECT_TRUE(result.Eq(InterpValue::MakeBool(true)));
}

TEST_F(BytecodeInterpreterTest, SemanticSumEqualityInsideAggregates) {
  constexpr std::string_view kProgram = R"(
enum Option {
  None,
  Some(u32),
  Pair { lhs: u32, rhs: u32 },
}

struct Holder {
  left: Option,
  right: Option,
}

fn main() -> (bool, bool, bool, bool, bool, bool, bool, bool, bool) {
  let some = Option::Some(u32:5);
  let same = Option::Some(u32:5);
  let different = Option::Some(u32:6);
  let other = Option::Pair { lhs: u32:5, rhs: u32:0 };
  let none = Option::None;
  let array_lhs = Option[2]:[some, none];
  let array_rhs = Option[2]:[same, none];
  let array_different = Option[2]:[different, none];
  let array_other = Option[2]:[other, none];
  let tuple_lhs = (some, none);
  let tuple_rhs = (same, none);
  let tuple_different = (different, none);
  let tuple_other = (other, none);
  let struct_lhs = Holder { left: some, right: none };
  let struct_rhs = Holder { left: same, right: none };
  let struct_different = Holder { left: different, right: none };
  let struct_other = Holder { left: other, right: none };
  (
    array_lhs == array_rhs,
    array_lhs != array_different,
    array_lhs != array_other,
    tuple_lhs == tuple_rhs,
    tuple_lhs != tuple_different,
    tuple_lhs != tuple_other,
    struct_lhs == struct_rhs,
    struct_lhs != struct_different,
    struct_lhs != struct_other
  )
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  XLS_ASSERT_OK_AND_ASSIGN(const std::vector<InterpValue>* values,
                           result.GetValues());
  EXPECT_THAT(
      *values,
      ElementsAre(InterpValue::MakeBool(true), InterpValue::MakeBool(true),
                  InterpValue::MakeBool(true), InterpValue::MakeBool(true),
                  InterpValue::MakeBool(true), InterpValue::MakeBool(true),
                  InterpValue::MakeBool(true), InterpValue::MakeBool(true),
                  InterpValue::MakeBool(true)));
}

TEST_F(BytecodeInterpreterTest, SemanticSumConstructorsAllowNestedSumPayloads) {
  constexpr std::string_view kProgram = R"(
enum Inner {
  None,
  Some(u32),
}

enum Outer {
  Wrapped(Inner),
  Nothing,
}

fn main() -> bool {
  let x = Outer::Nothing;
  let y = Outer::Nothing;
  match x {
    Outer::Nothing => x == y,
    Outer::Wrapped(_) => false,
  }
}
)";
  XLS_ASSERT_OK_AND_ASSIGN(InterpValue result, Interpret(kProgram, "main", {}));
  EXPECT_TRUE(result.Eq(InterpValue::MakeBool(true)));
}

TEST_F(BytecodeInterpreterTest, ImportedSumReturningFunctionCall) {
  constexpr std::string_view kImported = R"(
pub enum Option {
  None,
  Some(u32),
}

pub fn make_some(x: u32) -> Option {
  Option::Some(x)
}
)";
  constexpr std::string_view kProgram = R"(
import imported;

fn main(x: u32) -> u32 {
  match imported::make_some(x) {
    imported::Option::Some(v) => v,
    imported::Option::None => u32:0,
    invalid! => u32:0,
  }
}
)";

  ImportData import_data = CreateImportDataForTest();
  XLS_ASSERT_OK(
      ParseAndTypecheck(kImported, "imported.x", "imported", &import_data));
  XLS_ASSERT_OK_AND_ASSIGN(
      InterpValue result,
      Interpret(kProgram, "main", {InterpValue::MakeU32(7)},
                BytecodeInterpreterOptions(), &import_data));
  EXPECT_EQ(result, InterpValue::MakeU32(7));
}

}  // namespace
}  // namespace xls::dslx
