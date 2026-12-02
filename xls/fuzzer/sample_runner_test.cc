// Copyright 2023 The XLS Authors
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

#include "xls/fuzzer/sample_runner.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "xls/common/file/filesystem.h"
#include "xls/common/file/temp_directory.h"
#include "xls/common/status/matchers.h"
#include "xls/common/status/status_macros.h"
#include "xls/dslx/frontend/ast.h"
#include "xls/dslx/frontend/module.h"
#include "xls/dslx/frontend/pos.h"
#include "xls/dslx/interp_value.h"
#include "xls/dslx/interp_value_utils.h"
#include "xls/dslx/type_system/type.h"
#include "xls/fuzzer/cpp_sample_runner.h"
#include "xls/fuzzer/sample.h"
#include "xls/fuzzer/sample.pb.h"
#include "xls/fuzzer/sample_summary.pb.h"
#include "xls/ir/bits.h"
#include "xls/ir/ir_parser.h"
#include "xls/ir/value.h"
#include "xls/simulation/check_simulator.h"
#include "xls/tests/testvector.pb.h"
#include "xls/tools/eval_utils.h"

namespace xls {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::StartsWith;

// An adder implementation using a proc in DSLX.
constexpr std::string_view kProcAdderDSLX = R"(
proc main {
  operand_0: chan<u32> in;
  operand_1: chan<u32> in;
  result: chan<u32> out;

  init { () }

  config(operand_0: chan<u32> in,
         operand_1: chan<u32> in,
         result: chan<u32> out
         ) {
    (operand_0, operand_1, result)
  }

  next(state: ()) {
    let tok = join();
    let (tok_operand_0_val, operand_0_val) = recv(tok, operand_0);
    let (tok_operand_1_val, operand_1_val) = recv(tok, operand_1);
    let tok_recv = join(tok_operand_0_val, tok_operand_1_val);

    let result_val = operand_0_val + operand_1_val;
    let tok_send = send(tok_recv, result, result_val);
    ()
  }
}
)";

// A simple counter implementation using a proc in DSLX.
constexpr std::string_view kProcCounterDSLX = R"(
proc main {
  enable_counter: chan<bool> in;
  result: chan<u32> out;

  init { u32:42 }

  config(enable_counter: chan<bool> in,
         result: chan<u32> out
         ) {
    (enable_counter, result)
  }

  next(counter_value: u32) {
    let (tok_enable_counter, enable_counter_val) = recv(join(), enable_counter);

    let result_val = if enable_counter_val == true {counter_value + u32:1}
      else {counter_value};
    let tok_send = send(tok_enable_counter, result, result_val);
    result_val
  }
}
)";

// An IR function with a loop which runs for many iterations.
constexpr std::string_view kLongLoopIR = R"(package long_loop

fn body(i: bits[64], accum: bits[64]) -> bits[64] {
  ret one: bits[64] = literal(value=1)
}

top fn main(x: bits[64]) -> bits[64] {
  zero: bits[64] = literal(value=0, id=1)
  ret result: bits[64] = counted_for(zero, trip_count=0xffff_ffff_ffff, stride=1, body=body, id=5)
}
)";

absl::StatusOr<dslx::InterpValue> InterpValueFromIrString(std::string_view s) {
  XLS_ASSIGN_OR_RETURN(Value v, Parser::ParseTypedValue(s));
  return dslx::ValueToInterpValue(v);
}

dslx::SumType MakeSampleRunnerChoiceType(dslx::Module& module) {
  const dslx::Span kFakeSpan = dslx::Span::Fake();

  auto* choice_name = module.Make<dslx::NameDef>(kFakeSpan, "Choice", nullptr);
  auto* none_name = module.Make<dslx::NameDef>(kFakeSpan, "None", nullptr);
  auto* byte_name = module.Make<dslx::NameDef>(kFakeSpan, "Byte", nullptr);
  auto* wide_name = module.Make<dslx::NameDef>(kFakeSpan, "Wide", nullptr);

  auto* u8_type = module.Make<dslx::BuiltinTypeAnnotation>(
      kFakeSpan, dslx::BuiltinType::kU8,
      module.GetOrCreateBuiltinNameDef(dslx::BuiltinType::kU8));
  auto* u16_type = module.Make<dslx::BuiltinTypeAnnotation>(
      kFakeSpan, dslx::BuiltinType::kU16,
      module.GetOrCreateBuiltinNameDef(dslx::BuiltinType::kU16));

  auto* none =
      module.Make<dslx::SumVariant>(kFakeSpan, none_name, std::monostate{});
  auto* byte = module.Make<dslx::SumVariant>(
      kFakeSpan, byte_name,
      module.Make<dslx::TupleTypeAnnotation>(
          kFakeSpan, std::vector<dslx::TypeAnnotation*>{u8_type}));
  auto* wide = module.Make<dslx::SumVariant>(
      kFakeSpan, wide_name,
      module.Make<dslx::TupleTypeAnnotation>(
          kFakeSpan, std::vector<dslx::TypeAnnotation*>{u16_type}));
  auto* choice_def = module.Make<dslx::SumDef>(
      kFakeSpan, choice_name, std::vector<dslx::ParametricBinding*>{},
      std::vector<dslx::SumVariant*>{none, byte, wide},
      /*is_public=*/false);
  choice_name->set_definer(choice_def);

  std::vector<dslx::SumTypeVariant> variants;
  variants.push_back(dslx::SumTypeVariant::MakeUnit(*none));

  std::vector<std::unique_ptr<dslx::Type>> byte_members;
  byte_members.push_back(dslx::BitsType::MakeU8());
  variants.push_back(
      dslx::SumTypeVariant::MakeTuple(*byte, std::move(byte_members)));

  std::vector<std::unique_ptr<dslx::Type>> wide_members;
  wide_members.push_back(
      std::make_unique<dslx::BitsType>(/*is_signed=*/false, 16));
  variants.push_back(
      dslx::SumTypeVariant::MakeTuple(*wide, std::move(wide_members)));

  return dslx::SumType(*choice_def, std::move(variants));
}

absl::StatusOr<dslx::InterpValue> SignedInterpValueFromIrString(
    std::string_view s) {
  XLS_ASSIGN_OR_RETURN(Value v, Parser::ParseTypedValue(s));
  XLS_ASSIGN_OR_RETURN(Bits bits, v.GetBitsWithStatus());
  return dslx::InterpValue::MakeSigned(bits);
}

absl::Status AppendToArgsBatchEntry(
    std::vector<dslx::InterpValue>& args_batch_entry, std::string_view s) {
  XLS_ASSIGN_OR_RETURN(dslx::InterpValue interp_value,
                       InterpValueFromIrString(s));
  args_batch_entry.push_back(interp_value);
  return absl::OkStatus();
}

absl::Status AddArgsBatchEntry(ArgsBatch& args_batch,
                               const std::vector<std::string_view>& values) {
  std::vector<dslx::InterpValue>& entry = args_batch.emplace_back();
  entry.reserve(values.size());
  for (std::string_view s : values) {
    XLS_RETURN_IF_ERROR(AppendToArgsBatchEntry(entry, s));
  }
  return absl::OkStatus();
}

absl::StatusOr<ArgsBatch> ToArgsBatch(
    const std::vector<std::vector<std::string_view>>& arg_values) {
  ArgsBatch args_batch;
  for (const std::vector<std::string_view>& values : arg_values) {
    XLS_RETURN_IF_ERROR(AddArgsBatchEntry(args_batch, values));
  }
  return args_batch;
}

class SampleRunnerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    XLS_ASSERT_OK_AND_ASSIGN(temp_dir_, TempDirectory::Create());
  }

  void TearDown() override {
    // Take ownership of the `temp_dir_` so it will be destroyed on return; this
    // lets us use early-exit control flow.
    TempDirectory temp_dir = *std::move(temp_dir_);
    temp_dir_.reset();

    // If the test failed, preserve the outputs in the undeclared outputs
    // directory (assuming one exists).
    if (!HasFailure()) {
      return;
    }

    const char* test_undeclared_outputs_dir =
        getenv("TEST_UNDECLARED_OUTPUTS_DIR");
    if (test_undeclared_outputs_dir == nullptr) {
      return;
    }
    std::filesystem::path undeclared_outputs_dir(test_undeclared_outputs_dir);

    const testing::TestInfo* test_info =
        testing::UnitTest::GetInstance()->current_test_info();
    if (test_info == nullptr) {
      return;
    }
    CHECK(test_info->name() != nullptr);

    std::filesystem::path test_outputs_path =
        undeclared_outputs_dir / test_info->name();
    if (test_info->type_param() != nullptr) {
      test_outputs_path /= test_info->type_param();
    }
    if (test_info->value_param() != nullptr) {
      test_outputs_path /= test_info->value_param();
    }
    CHECK(std::filesystem::create_directories(test_outputs_path));
    std::filesystem::copy(temp_dir.path(), test_outputs_path,
                          std::filesystem::copy_options::recursive);
  }

  std::filesystem::path GetTempPath() { return temp_dir_->path(); }

 private:
  std::optional<TempDirectory> temp_dir_;
};

TEST_F(SampleRunnerTest, InterpretDSLXSingleValue) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_convert_to_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_EQ(absl::StripAsciiWhitespace(results), "bits[8]:0x8e")
      << "args_batch = " << ArgsBatchToText(args_batch);
}

TEST_F(SampleRunnerTest, InterpretDSLXMultipleValues) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_convert_to_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"},
                                        {"bits[8]:222", "bits[8]:240"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e", "bits[8]:0xce"));
}

TEST_F(SampleRunnerTest, InterpretInvalidDSLX) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "syntaxerror!!! fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_convert_to_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"}}));
  EXPECT_THAT(runner.Run(Sample(std::string(dslx_text), options, args_batch)),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Expected start of top-level construct")));
  EXPECT_THAT(GetFileContents(GetTempPath() / "exception.txt"),
              IsOkAndHolds(HasSubstr("Expected start of top-level construct")));
}

TEST_F(SampleRunnerTest, DSLXToIR) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  ArgsBatch no_args;
  XLS_ASSERT_OK(runner.Run(Sample(std::string(dslx_text), options, no_args)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.ir"),
              IsOkAndHolds(HasSubstr("package sample")));
}

TEST_F(SampleRunnerTest, EvaluateIR) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"},
                                        {"bits[8]:222", "bits[8]:240"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string dslx_results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(dslx_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e", "bits[8]:0xce"));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string ir_results,
      GetFileContents(GetTempPath() / "sample.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e", "bits[8]:0xce"));
}

TEST_F(SampleRunnerTest, EvaluateIRWithSemanticSumArgument) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text = R"(
enum Choice {
  None,
  Byte(u8),
  Wide(u16),
}

fn main(x: Choice) -> u16 {
  match x {
    Choice::None => u16:0,
    Choice::Byte(value) => value as u16 + u16:1,
    Choice::Wide(value) => value + u16:2,
  }
}
)";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);

  dslx::FileTable file_table;
  dslx::Module module("sample_runner_test", /*fs_path=*/std::nullopt,
                      file_table);
  dslx::SumType choice_type = MakeSampleRunnerChoiceType(module);

  const std::vector<dslx::InterpValue> none_payload;
  const std::vector<dslx::InterpValue> byte_payload = {
      dslx::InterpValue::MakeU8(0x2a)};
  const std::vector<dslx::InterpValue> wide_payload = {
      dslx::InterpValue::MakeUBits(/*bit_count=*/16, 0x1234)};
  XLS_ASSERT_OK_AND_ASSIGN(
      dslx::InterpValue none,
      dslx::CreateSumValue(choice_type, "None", none_payload));
  XLS_ASSERT_OK_AND_ASSIGN(
      dslx::InterpValue byte,
      dslx::CreateSumValue(choice_type, "Byte", byte_payload));
  XLS_ASSERT_OK_AND_ASSIGN(
      dslx::InterpValue wide,
      dslx::CreateSumValue(choice_type, "Wide", wide_payload));
  ArgsBatch args_batch = {{none}, {byte}, {wide}};

  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string dslx_results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(dslx_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[16]:0x0", "bits[16]:0x2b", "bits[16]:0x1236"));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string ir_results,
      GetFileContents(GetTempPath() / "sample.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[16]:0x0", "bits[16]:0x2b", "bits[16]:0x1236"));
}

// Construct the raw IR image directly so invalid tags and dirty padding reach
// the runner without passing through a DSLX constructor.
Value MessageImage(int64_t tag, int64_t payload) {
  return Value::Tuple(
      {Value(UBits(tag, 2)), Value::Tuple({Value(UBits(payload, 8))})});
}

class SemanticSumReplayTest : public SampleRunnerTest,
                              public ::testing::WithParamInterface<bool> {
 protected:
  void CheckReplay(std::string program, SampleOptions options,
                   testvector::SampleInputsProto inputs,
                   const std::vector<Value>& expected) {
    options.set_ir_converter_args({"--top=main"});
    options.set_use_jit(true);
    options.set_optimize_ir(true);
    options.set_codegen(GetParam());
    options.set_simulate(GetParam());
    options.set_use_system_verilog(false);
    SampleRunner runner(GetTempPath());
    ASSERT_THAT(
        runner.Run(Sample(std::move(program), options, std::move(inputs))),
        IsOkAndHolds(CompletedSampleKind::kSuccess));

    // The interpreter and JIT share each IR results file. The runner compares
    // their outputs in memory, so check that it actually ran both.
    const fuzzer::SampleTimingProto& timing = runner.timing();
    EXPECT_TRUE(timing.has_unoptimized_interpret_ir_ns());
    EXPECT_TRUE(timing.has_unoptimized_jit_ns());
    EXPECT_TRUE(timing.has_optimized_interpret_ir_ns());
    EXPECT_TRUE(timing.has_optimized_jit_ns());
    std::vector<std::string_view> artifacts = {
        "sample.x.results", "sample.ir.results", "sample.opt.ir.results"};
    if (options.simulate()) {
      artifacts.push_back("sample.v.results");
    }
    for (std::string_view artifact : artifacts) {
      SCOPED_TRACE(artifact);
      std::string path = (GetTempPath() / artifact).string();
      if (options.IsProcSample()) {
        const std::string channel = options.lower_to_proc_scoped_channels()
                                        ? "_result"
                                        : "sample__result";
        EXPECT_THAT(
            ParseChannelValuesFromFile(path),
            IsOkAndHolds(ElementsAre(::testing::Pair(channel, expected))));
      } else {
        EXPECT_THAT(ParseValuesFile(path), IsOkAndHolds(expected));
      }
    }
  }

  void CheckBoxArguments(std::string_view variants);
  void CheckProcState(bool boxed, bool proc_scoped);
};

void SemanticSumReplayTest::CheckBoxArguments(std::string_view variants) {
  std::string program = absl::StrCat("enum Message: u2 { ", variants, " }", R"(
struct Data { offset: s8 }
struct Box { child: Message, data: Data }

fn main(left: Box, right: (Box, bool))
    -> (bool, bool, bool, bool, s8, s8, Box, (Box, bool)) {
  let (other, _) = right;
  let pair = (left, true);
  (left == other, left != other, pair == right, pair != right,
   left.data.offset >> u32:1, other.data.offset >> u32:1, left, right)
}
)");

  testvector::SampleInputsProto inputs;
  std::vector<Value> expected;
  struct RightInput {
    int64_t payload;
    int64_t offset;
    bool marker;
  };
  constexpr RightInput kRightInputs[] = {
      {1, 0x80, true}, {2, 0x80, true}, {2, 0x7f, true}, {2, 0x80, false}};
  for (int64_t left_tag = 0; left_tag < 4; ++left_tag) {
    const Value left = Value::Tuple(
        {MessageImage(left_tag, 1), Value::Tuple({Value(UBits(0x80, 8))})});
    for (int64_t right_tag = 0; right_tag < 4; ++right_tag) {
      for (const auto& [payload, offset, marker] : kRightInputs) {
        const Value other =
            Value::Tuple({MessageImage(right_tag, payload),
                          Value::Tuple({Value(UBits(offset, 8))})});
        const Value right = Value::Tuple({other, Value::Bool(marker)});
        inputs.mutable_function_args()->add_args(
            absl::StrCat(left.ToString(), "; ", right.ToString()));
        const bool equal = left_tag == right_tag &&
                           (left_tag != 0 || payload == 1) && offset == 0x80;
        const bool pair_equal = equal && marker;
        expected.push_back(Value::Tuple(
            {Value::Bool(equal), Value::Bool(!equal), Value::Bool(pair_equal),
             Value::Bool(!pair_equal), Value(UBits(0xc0, 8)),
             Value(UBits(offset == 0x80 ? 0xc0 : 0x3f, 8)), left, right}));
      }
    }
  }
  SampleOptions options;
  options.set_codegen_args(
      {"--generator=combinational", "--nouse_system_verilog"});
  CheckReplay(std::move(program), options, std::move(inputs), expected);
}

TEST_P(SemanticSumReplayTest, BoxArgumentsByteFirst) {
  CheckBoxArguments("Byte(u8) = 0, End = 1");
}

TEST_P(SemanticSumReplayTest, BoxArgumentsByteLast) {
  CheckBoxArguments("End = 1, Byte(u8) = 0");
}

TEST_F(SampleRunnerTest, DetectsChangedSumImageDespiteEquality) {
  // The IR result agrees on equality but echoes the wrong operand.
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [](const std::vector<std::string>&,
                          const std::filesystem::path&,
                          const SampleOptions&) -> absl::StatusOr<std::string> {
        return Value::Tuple({Value::Bool(true), MessageImage(3, 2)}).ToString();
      }});
  constexpr std::string_view kProgram = R"(
enum Message: u2 { End = 1, Byte(u8) = 0 }
fn main(left: Message, right: Message) -> (bool, Message) {
  (left == right, left)
}
)";
  SampleOptions options;
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  testvector::SampleInputsProto inputs;
  inputs.mutable_function_args()->add_args(absl::StrCat(
      MessageImage(3, 1).ToString(), "; ", MessageImage(3, 2).ToString()));
  EXPECT_THAT(
      runner.Run(Sample(std::string(kProgram), options, std::move(inputs))),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("Result miscompare for sample 0")));
  EXPECT_THAT(ParseValuesFile((GetTempPath() / "sample.x.results").string()),
              IsOkAndHolds(ElementsAre(
                  Value::Tuple({Value::Bool(true), MessageImage(3, 1)}))));
}

TEST_F(SampleRunnerTest, EvaluateIRWithImportedSemanticSumArgumentAndResult) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text = R"(
import xls.fuzzer.testdata.semantic_sum_provider;

fn main(value: semantic_sum_provider::Option) -> semantic_sum_provider::Option {
  semantic_sum_provider::identity(value)
}
)";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(true);

  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"(bits[1]:0x0, (bits[8]:0x0))"},
                                        {"(bits[1]:0x1, (bits[8]:0x2a))"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));

  for (const std::string& artifact :
       {"sample.x.results", "sample.ir.results", "sample.opt.ir.results"}) {
    XLS_ASSERT_OK_AND_ASSIGN(std::string results,
                             GetFileContents(GetTempPath() / artifact));
    EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(results), "\n",
                               absl::SkipEmpty()),
                ElementsAre("(bits[1]:0x0, (bits[8]:0x0))",
                            "(bits[1]:0x1, (bits[8]:0x2a))"));
  }
}

TEST_F(SampleRunnerTest, EvaluateIRWide) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: bits[100], y: bits[100]) -> bits[100] { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(
      ArgsBatch args_batch,
      ToArgsBatch({
          {
              "bits[100]:0xc9f2c9cd04674edea40000000",  // 10**30
              "bits[100]:0xc9f2c9cd04674edea40000000",  // 10**30
          },
          {
              "bits[100]:0x100000000000000000000",  // 2**80
              "bits[100]:0x200000000000000000000",  // 2**81
          },
      }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string dslx_results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(dslx_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[100]:0x9_3e59_39a0_8ce9_dbd4_8000_0000",
                          "bits[100]:0x3_0000_0000_0000_0000_0000"));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string ir_results,
      GetFileContents(GetTempPath() / "sample.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[100]:0x9_3e59_39a0_8ce9_dbd4_8000_0000",
                          "bits[100]:0x3_0000_0000_0000_0000_0000"));
}

TEST_F(SampleRunnerTest, InterpretMixedSignedness) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: s8) -> s8 { (x as s8) + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  ArgsBatch args_batch;
  std::vector<dslx::InterpValue>& args = args_batch.emplace_back();
  XLS_ASSERT_OK_AND_ASSIGN(dslx::InterpValue unsigned_value,
                           InterpValueFromIrString("bits[8]:42"));
  XLS_ASSERT_OK_AND_ASSIGN(dslx::InterpValue signed_value,
                           SignedInterpValueFromIrString("bits[8]:100"));
  args.push_back(unsigned_value);
  args.push_back(signed_value);
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string dslx_results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(dslx_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string ir_results,
      GetFileContents(GetTempPath() / "sample.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
}

TEST_F(SampleRunnerTest, InterpretMixedSignednessUnsignedInputs) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: s8) -> s8 { (x as s8) + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:0xb0",
                                                         "bits[8]:0x0a",
                                                     },
                                                 }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string dslx_results,
                           GetFileContents(GetTempPath() / "sample.x.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(dslx_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0xba"));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string ir_results,
      GetFileContents(GetTempPath() / "sample.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0xba"));
}

TEST_F(SampleRunnerTest, EvaluateIRMiscompareSingleResult) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [](const std::vector<std::string>&,
                          const std::filesystem::path&,
                          const SampleOptions&) -> absl::StatusOr<std::string> {
        return "bits[8]:1\n";
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));

  static constexpr std::string_view kExpectedError =
      R"(Result miscompare for sample 0:
args: bits[8]:0x2a; bits[8]:0x64
evaluated unopt IR (JIT), evaluated unopt IR (interpreter) =
   bits[8]:0x1
interpreted DSLX =
   bits[8]:0x8e)";
  EXPECT_THAT(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(kExpectedError)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string exception,
                           GetFileContents(GetTempPath() / "exception.txt"));
  EXPECT_THAT(exception, HasSubstr(kExpectedError));
}

TEST_F(SampleRunnerTest, EvaluateIRMiscompareMultipleResults) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [](const std::vector<std::string>&,
                          const std::filesystem::path&,
                          const SampleOptions&) -> absl::StatusOr<std::string> {
        return "bits[8]:100\n"
               "bits[8]:1\n";
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:40",
                                                         "bits[8]:60",
                                                     },
                                                     {
                                                         "bits[8]:2",
                                                         "bits[8]:1",
                                                     },
                                                 }));

  static constexpr std::string_view kExpectedError =
      R"(Result miscompare for sample 1:
args: bits[8]:0x2; bits[8]:0x1
evaluated unopt IR (JIT), evaluated unopt IR (interpreter) =
   bits[8]:0x1
interpreted DSLX =
   bits[8]:0x3)";
  EXPECT_THAT(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)),
      StatusIs(absl::StatusCode::kInvalidArgument,
               AllOf(HasSubstr(kExpectedError),
                     Not(HasSubstr("Result miscompare for sample 0:")))));
  XLS_ASSERT_OK_AND_ASSIGN(std::string exception,
                           GetFileContents(GetTempPath() / "exception.txt"));
  EXPECT_THAT(exception,
              AllOf(HasSubstr(kExpectedError),
                    Not(HasSubstr("Result miscompare for sample 0:"))));
}

TEST_F(SampleRunnerTest, EvaluateIRMiscompareNumberOfResults) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [](const std::vector<std::string>&,
                          const std::filesystem::path&,
                          const SampleOptions&) -> absl::StatusOr<std::string> {
        return "bits[8]:100\n"
               "bits[8]:100\n";
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:64",
                                                     },
                                                 }));

  EXPECT_THAT(runner.Run(Sample(std::string(dslx_text), options, args_batch)),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("Results for evaluated unopt IR (JIT) has 2 "
                                 "values, argument batch has 1")));
  XLS_ASSERT_OK_AND_ASSIGN(std::string exception,
                           GetFileContents(GetTempPath() / "exception.txt"));
  EXPECT_THAT(exception, HasSubstr("Results for evaluated unopt IR (JIT) has 2 "
                                   "values, argument batch has 1"));
}

TEST_F(SampleRunnerTest, InterpretOptIR) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string opt_ir,
                           GetFileContents(GetTempPath() / "sample.opt.ir"));
  EXPECT_THAT(opt_ir, HasSubstr("package sample"));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string opt_ir_results,
      GetFileContents(GetTempPath() / "sample.opt.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(opt_ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
}

TEST_F(SampleRunnerTest, InterpretOptIRMiscompare) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [](const std::vector<std::string>& args,
                          const std::filesystem::path&, const SampleOptions&) {
        bool use_llvm_jit = absl::c_any_of(args, [](const std::string& arg) {
          return arg == "--use_llvm_jit";
        });
        bool is_opt_ir = absl::c_any_of(args, [](const std::string& arg) {
          return absl::EndsWith(arg, ".opt.ir");
        });

        if (use_llvm_jit && is_opt_ir) {
          return "bits[8]:0\n";  // incorrect result
        }
        return "bits[8]:100\n";  // correct result
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:40",
                                                         "bits[8]:60",
                                                     },
                                                 }));
  ASSERT_THAT(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)),
      StatusIs(absl::StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Result miscompare for sample 0"),
                     HasSubstr("\nevaluated opt IR (JIT) =\n   bits[8]:0x0"))));
}

TEST_F(SampleRunnerTest, CodegenCombinational) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_codegen(true);
  options.set_codegen_ng(true);
  options.set_codegen_args({"--generator=combinational"});
  options.set_use_system_verilog(false);
  options.set_simulate(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));

  XLS_ASSERT_OK_AND_ASSIGN(std::string verilog,
                           GetFileContents(GetTempPath() / "sample.v"));
  EXPECT_THAT(verilog, HasSubstr("endmodule"));
  // A combinational block should not have a blocking assignment.
  EXPECT_THAT(verilog, Not(HasSubstr("<=")));

  XLS_ASSERT_OK_AND_ASSIGN(std::string verilog_results,
                           GetFileContents(GetTempPath() / "sample.v.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(verilog_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));

  // Codegen NG results should match.
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string verilog_ng_results,
      GetFileContents(GetTempPath() / "sample.ng.v.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(verilog_ng_results),
                             "\n", absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
}

TEST_F(SampleRunnerTest, CodegenCombinationalWrongResults) {
  SampleRunner runner(
      GetTempPath(),
      {.simulate_module_main =
           [](const std::vector<std::string>&, const std::filesystem::path&,
              const SampleOptions&) -> absl::StatusOr<std::string> {
        return "bits[8]:1\n";
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_codegen(true);
  options.set_codegen_args({"--generator=combinational"});
  options.set_use_system_verilog(false);
  options.set_simulate(true);
  options.set_simulator("iverilog");
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));
  EXPECT_THAT(runner.Run(Sample(std::string(dslx_text), options, args_batch)),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Result miscompare for sample 0"))));
}

TEST_F(SampleRunnerTest, CodegenPipeline) {
  if (!DefaultSimulatorSupportsSystemVerilog()) {
    GTEST_SKIP() << "uses SystemVerilog, default simulator does not support";
  }
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_codegen(true);
  options.set_codegen_args({
      "--generator=pipeline",
      "--pipeline_stages=2",
      "--reset_data_path=false",
  });
  options.set_use_system_verilog(true);
  options.set_simulate(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));

  XLS_ASSERT_OK_AND_ASSIGN(std::string verilog,
                           GetFileContents(GetTempPath() / "sample.sv"));
  // A combinational block should have a blocking assignment.
  EXPECT_THAT(verilog, HasSubstr("<="));

  XLS_ASSERT_OK_AND_ASSIGN(
      std::string verilog_results,
      GetFileContents(GetTempPath() / "sample.sv.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(verilog_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
}

TEST_F(SampleRunnerTest, IRInput) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view ir_text = R"(
package foo

top fn foo(x: bits[8], y: bits[8]) -> bits[8] {
  ret add.1: bits[8] = add(x, y)
}
)";
  SampleOptions options;
  options.set_input_is_dslx(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));
  XLS_ASSERT_OK(runner.Run(Sample(std::string(ir_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string ir,
                           GetFileContents(GetTempPath() / "sample.ir"));
  EXPECT_THAT(ir, HasSubstr("package foo"));
  XLS_ASSERT_OK_AND_ASSIGN(std::string opt_ir,
                           GetFileContents(GetTempPath() / "sample.opt.ir"));
  EXPECT_THAT(opt_ir, HasSubstr("package foo"));

  XLS_ASSERT_OK_AND_ASSIGN(
      std::string opt_results,
      GetFileContents(GetTempPath() / "sample.opt.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(opt_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
}

TEST_F(SampleRunnerTest, BadIRInput) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view ir_text = "bogus ir string";
  SampleOptions options;
  options.set_input_is_dslx(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[8]:42",
                                                         "bits[8]:100",
                                                     },
                                                 }));
  EXPECT_THAT(runner.Run(Sample(std::string(ir_text), options, args_batch)),
              StatusIs(absl::StatusCode::kInternal,
                       AllOf(HasSubstr("eval_ir_main"),
                             HasSubstr("returned a non-zero exit status"),
                             HasSubstr("Expected 'package' keyword"))));
  EXPECT_THAT(GetFileContents(GetTempPath() / "eval_ir_main.stderr"),
              IsOkAndHolds(HasSubstr("Expected 'package' keyword")));
}

TEST_F(SampleRunnerTest, Timeout) {
  SampleRunner runner(GetTempPath());
  SampleOptions options;
  options.set_input_is_dslx(false);
  options.set_optimize_ir(false);
  options.set_use_jit(false);
  options.set_codegen(false);
  options.set_timeout_seconds(3);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[64]:42",
                                                     },
                                                 }));
  EXPECT_THAT(runner.Run(Sample(std::string(kLongLoopIR), options, args_batch)),
              StatusIs(absl::StatusCode::kDeadlineExceeded,
                       AllOf(HasSubstr("timed out after 3 seconds"))));
}

TEST_F(SampleRunnerTest, CodegenCombinationalProcWithNoState) {
  SampleRunner runner(GetTempPath());
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_codegen(true);
  options.set_codegen_args({"--generator=combinational"});
  options.set_use_system_verilog(false);
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_simulate(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[32]:42",
                                                         "bits[32]:100",
                                                     },
                                                 }));
  XLS_ASSERT_OK(runner.Run(
      Sample(std::string(kProcAdderDSLX), options, args_batch,
             /*ir_channel_names=*/{"sample__operand_0", "sample__operand_1"})));

  constexpr std::string_view expected_result =
      "sample__result : {\n  bits[32]:0x8e\n}";
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.x.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.ir.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.opt.ir.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.v.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
}

TEST_F(SampleRunnerTest, CodegenPipelineProcWithState) {
  if (!DefaultSimulatorSupportsSystemVerilog()) {
    GTEST_SKIP() << "uses SystemVerilog, default simulator does not support";
  }
  SampleRunner runner(GetTempPath());
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_codegen(true);
  options.set_codegen_ng(true);
  options.set_codegen_args({
      "--generator=pipeline",
      "--pipeline_stages=2",
      "--reset=rst",
      "--reset_data_path=false",
  });
  options.set_use_system_verilog(true);
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_simulate(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})));

  constexpr std::string_view expected_result =
      "sample__result : {\n  bits[32]:0x2b\n  bits[32]:0x2b\n}";
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.x.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.ir.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.opt.ir.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.sv.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.ng.sv.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
}

TEST_F(SampleRunnerTest, ProcScopedCodegenPipelineProcWithState) {
  if (!DefaultSimulatorSupportsSystemVerilog()) {
    GTEST_SKIP() << "uses SystemVerilog, default simulator does not support";
  }
  SampleRunner runner(GetTempPath());
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_lower_to_proc_scoped_channels(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_codegen(true);
  options.set_codegen_ng(false);
  options.set_codegen_args({
      "--codegen_version=1.5",
      "--generator=pipeline",
      "--pipeline_stages=2",
      "--reset=rst",
      "--reset_data_path=false",
  });
  options.set_use_system_verilog(true);
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_simulate(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"_enable_counter"})));

  constexpr std::string_view expected_result =
      "_result : {\n  bits[32]:0x2b\n  bits[32]:0x2b\n}";
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.x.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.ir.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.opt.ir.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
  EXPECT_THAT(GetFileContents(GetTempPath() / "sample.sv.results"),
              IsOkAndHolds(HasSubstr(expected_result)));
}

void SemanticSumReplayTest::CheckProcState(bool boxed, bool proc_scoped) {
  std::string_view item = boxed ? R"(
struct Item { child: Message }
const INITIAL = Item { child: Message::End };
)"
                                : R"(
type Item = Message;
const INITIAL = Message::End;
)";
  std::string program =
      absl::StrCat("enum Message: u2 { End = 1, Byte(u8) = 0 }", item, R"(
proc main {
  input: chan<Item> in;
  result: chan<(bool, bool, Item)> out;

  config(input: chan<Item> in, result: chan<(bool, bool, Item)> out) {
    (input, result)
  }

  init { INITIAL }

  next(previous: Item) {
    let (tok, incoming) = recv(join(), input);
    let comparison = (previous == incoming, previous != incoming, previous);
    let _ = send(tok, result, comparison);
    incoming
  }
}
)");

  struct Tick {
    int64_t tag;
    int64_t payload;
    bool equal_to_previous;
  };
  constexpr Tick kTicks[] = {{3, 1, false}, {3, 2, true}, {2, 2, false},
                             {1, 7, false}, {1, 9, true}, {0, 1, false},
                             {0, 2, false}};
  testvector::SampleInputsProto inputs;
  auto* input = inputs.mutable_channel_inputs()->add_inputs();
  input->set_channel_name(proc_scoped ? "_input" : "sample__input");
  std::vector<Value> expected;
  Value previous = MessageImage(1, 0);
  for (const auto& [tag, payload, equal] : kTicks) {
    Value incoming = MessageImage(tag, payload);
    input->add_values((boxed ? Value::Tuple({incoming}) : incoming).ToString());
    expected.push_back(
        Value::Tuple({Value::Bool(equal), Value::Bool(!equal),
                      boxed ? Value::Tuple({previous}) : previous}));
    previous = std::move(incoming);
  }

  SampleOptions options;
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_lower_to_proc_scoped_channels(proc_scoped);
  options.set_codegen_args({"--generator=pipeline", "--pipeline_stages=1",
                            "--reset=rst", "--reset_data_path=true",
                            "--nouse_system_verilog"});
  CheckReplay(std::move(program), options, std::move(inputs), expected);
}

TEST_P(SemanticSumReplayTest, SumState) {
  CheckProcState(/*boxed=*/false, /*proc_scoped=*/false);
}

TEST_P(SemanticSumReplayTest, StructState) {
  CheckProcState(/*boxed=*/true, /*proc_scoped=*/false);
}

TEST_P(SemanticSumReplayTest, ProcScopedSumState) {
  CheckProcState(/*boxed=*/false, /*proc_scoped=*/true);
}

TEST_P(SemanticSumReplayTest, ProcScopedStructState) {
  CheckProcState(/*boxed=*/true, /*proc_scoped=*/true);
}

INSTANTIATE_TEST_SUITE_P(Ir, SemanticSumReplayTest, ::testing::Values(false));
INSTANTIATE_TEST_SUITE_P(Verilog, SemanticSumReplayTest,
                         ::testing::Values(true));

TEST_F(SampleRunnerTest, MiscompareNumberOfChannels) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main =
           [](const std::vector<std::string>&, const std::filesystem::path&,
              const SampleOptions&) -> absl::StatusOr<std::string> {
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>(
                {{"sample__result", {}}, {"extra_channel_name", {}}}));
      }});
  SampleOptions options;
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));
  EXPECT_THAT(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})),
      StatusIs(absl::StatusCode::kInvalidArgument,
               HasSubstr("evaluated unopt IR (JIT) has 2 channel(s), "
                         "interpreted DSLX has 1 channel(s).")));
}

TEST_F(SampleRunnerTest, MiscompareChannelNames) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main =
           [](const std::vector<std::string>&, const std::filesystem::path&,
              const SampleOptions&) -> absl::StatusOr<std::string> {
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>(
                {{"sample__enable_counter", {}}}));
      }});
  SampleOptions options;
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));
  EXPECT_THAT(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})),
      StatusIs(
          absl::StatusCode::kInvalidArgument,
          HasSubstr(
              "A channel named sample__enable_counter is present in evaluated "
              "unopt IR (JIT), but it is not present in interpreted DSLX.")));
}

TEST_F(SampleRunnerTest, MiscompareMissingChannel) {
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main =
           [](const std::vector<std::string>&, const std::filesystem::path&,
              const SampleOptions&) -> absl::StatusOr<std::string> {
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>({}));
      }});
  SampleOptions options;
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));
  EXPECT_THAT(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})),
      StatusIs(
          absl::StatusCode::kInvalidArgument,
          AllOf(
              HasSubstr("evaluated unopt IR (JIT) has 0 channel(s), "
                        "interpreted DSLX has 1 channel(s)."),
              HasSubstr("The IR channel names in evaluated unopt IR (JIT) are: "
                        "[]."),
              HasSubstr("The IR channel names in interpreted DSLX are: "
                        "['sample__result']."))));
}

TEST_F(SampleRunnerTest, MiscompareNumberOfChannelValues) {
  XLS_ASSERT_OK_AND_ASSIGN(Value value,
                           Parser::ParseTypedValue("bits[32]:0x2b"));
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main =
           [value](const std::vector<std::string>&,
                   const std::filesystem::path&,
                   const SampleOptions&) -> absl::StatusOr<std::string> {
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>(
                {{"sample__result", {value}}}));
      }});
  SampleOptions options;
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));

  static constexpr std::string_view expected_error =
      "In evaluated unopt IR (JIT), channel 'sample__result' has 1 entries. "
      "However, in interpreted DSLX, channel 'sample__result' has 2 entries.";
  EXPECT_THAT(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(expected_error)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string exception,
                           GetFileContents(GetTempPath() / "exception.txt"));
  EXPECT_THAT(exception, HasSubstr(expected_error));
}

TEST_F(SampleRunnerTest, MiscompareChannelValues) {
  XLS_ASSERT_OK_AND_ASSIGN(Value correct_value,
                           Parser::ParseTypedValue("bits[32]:43"));
  XLS_ASSERT_OK_AND_ASSIGN(Value incorrect_value,
                           Parser::ParseTypedValue("bits[32]:42"));
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main =
           [correct_value, incorrect_value](
               const std::vector<std::string>&, const std::filesystem::path&,
               const SampleOptions&) -> absl::StatusOr<std::string> {
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>(
                {{"sample__result", {correct_value, incorrect_value}}}));
      }});
  SampleOptions options;
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_optimize_ir(false);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch, ToArgsBatch({
                                                     {
                                                         "bits[1]:1",
                                                     },
                                                     {
                                                         "bits[1]:0",
                                                     },
                                                 }));

  static constexpr std::string_view expected_error =
      "In evaluated unopt IR (JIT), at position 1 channel 'sample__result' has "
      "value u32:42. However, in interpreted DSLX, the value is u32:43.";
  EXPECT_THAT(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr(expected_error)));
  XLS_ASSERT_OK_AND_ASSIGN(std::string exception,
                           GetFileContents(GetTempPath() / "exception.txt"));
  EXPECT_THAT(exception, HasSubstr(expected_error));
}

TEST_F(SampleRunnerTest, EvaluateIrPassesLlvmOptLevel) {
  std::vector<std::vector<std::string>> recorded_args;
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [&recorded_args](const std::vector<std::string>& args,
                                        const std::filesystem::path&,
                                        const SampleOptions&)
           -> absl::StatusOr<std::string> {
        recorded_args.push_back(args);
        return "bits[8]:0x8e\n";
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_use_jit(true);
  options.set_optimize_ir(true);
  options.set_llvm_opt_level(1);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));

  // Expect 4 eval_ir_main calls: unopt interpreter, unopt JIT, opt JIT, opt
  // interpreter.
  ASSERT_EQ(recorded_args.size(), 4);
  int jit_calls = 0;
  int interp_calls = 0;
  for (const std::vector<std::string>& args : recorded_args) {
    if (absl::c_linear_search(args, "--use_llvm_jit")) {
      ++jit_calls;
      EXPECT_THAT(args, Contains("--llvm_opt_level=1"));
    } else {
      ++interp_calls;
      EXPECT_THAT(args, Contains("--nouse_llvm_jit"));
      EXPECT_THAT(args, Not(Contains(StartsWith("--llvm_opt_level="))));
    }
  }
  EXPECT_EQ(jit_calls, 2);
  EXPECT_EQ(interp_calls, 2);
}

TEST_F(SampleRunnerTest, EvaluateIrOmitsLlvmOptLevelWhenUnset) {
  std::vector<std::vector<std::string>> recorded_args;
  SampleRunner runner(
      GetTempPath(),
      {.eval_ir_main = [&recorded_args](const std::vector<std::string>& args,
                                        const std::filesystem::path&,
                                        const SampleOptions&)
           -> absl::StatusOr<std::string> {
        recorded_args.push_back(args);
        return "bits[8]:0x8e\n";
      }});
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_use_jit(true);
  options.set_optimize_ir(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));

  ASSERT_EQ(recorded_args.size(), 4);
  for (const std::vector<std::string>& args : recorded_args) {
    EXPECT_THAT(args, Not(Contains(StartsWith("--llvm_opt_level="))));
  }
}

TEST_F(SampleRunnerTest, EvaluateIrWithLlvmOptLevelEndToEnd) {
  SampleRunner runner(GetTempPath());
  constexpr std::string_view dslx_text =
      "fn main(x: u8, y: u8) -> u8 { x + y }";
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_use_jit(true);
  options.set_optimize_ir(true);
  options.set_llvm_opt_level(1);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[8]:42", "bits[8]:100"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(dslx_text), options, args_batch)));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string opt_ir_results,
      GetFileContents(GetTempPath() / "sample.opt.ir.results"));
  EXPECT_THAT(absl::StrSplit(absl::StripAsciiWhitespace(opt_ir_results), "\n",
                             absl::SkipEmpty()),
              ElementsAre("bits[8]:0x8e"));
}

TEST_F(SampleRunnerTest, EvaluateIrProcPassesLlvmOptLevel) {
  XLS_ASSERT_OK_AND_ASSIGN(Value expected_value,
                           Parser::ParseTypedValue("bits[32]:43"));
  std::vector<std::vector<std::string>> recorded_args;
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main = [&recorded_args, expected_value](
                             const std::vector<std::string>& args,
                             const std::filesystem::path&, const SampleOptions&)
           -> absl::StatusOr<std::string> {
        recorded_args.push_back(args);
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>(
                {{"sample__result", {expected_value, expected_value}}}));
      }});
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_use_jit(true);
  options.set_optimize_ir(true);
  options.set_llvm_opt_level(1);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[1]:1"}, {"bits[1]:0"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})));

  // Expect 4 eval_proc_main calls: unopt interpreter, unopt JIT, opt JIT, opt
  // interpreter.
  ASSERT_EQ(recorded_args.size(), 4);
  int jit_calls = 0;
  int interp_calls = 0;
  for (const std::vector<std::string>& args : recorded_args) {
    if (absl::c_linear_search(args, "--backend=serial_jit")) {
      ++jit_calls;
      EXPECT_THAT(args, Contains("--llvm_opt_level=1"));
    } else {
      ++interp_calls;
      EXPECT_THAT(args, Contains("--backend=ir_interpreter"));
      EXPECT_THAT(args, Not(Contains(StartsWith("--llvm_opt_level="))));
    }
  }
  EXPECT_EQ(jit_calls, 2);
  EXPECT_EQ(interp_calls, 2);
}

TEST_F(SampleRunnerTest, EvaluateIrProcOmitsLlvmOptLevelWhenUnset) {
  XLS_ASSERT_OK_AND_ASSIGN(Value expected_value,
                           Parser::ParseTypedValue("bits[32]:43"));
  std::vector<std::vector<std::string>> recorded_args;
  SampleRunner runner(
      GetTempPath(),
      {.eval_proc_main = [&recorded_args, expected_value](
                             const std::vector<std::string>& args,
                             const std::filesystem::path&, const SampleOptions&)
           -> absl::StatusOr<std::string> {
        recorded_args.push_back(args);
        return ChannelValuesToString(
            absl::flat_hash_map<std::string, std::vector<Value>>(
                {{"sample__result", {expected_value, expected_value}}}));
      }});
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_use_jit(true);
  options.set_optimize_ir(true);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[1]:1"}, {"bits[1]:0"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})));

  ASSERT_EQ(recorded_args.size(), 4);
  for (const std::vector<std::string>& args : recorded_args) {
    EXPECT_THAT(args, Not(Contains(StartsWith("--llvm_opt_level="))));
  }
}

TEST_F(SampleRunnerTest, EvaluateIrProcWithLlvmOptLevelEndToEnd) {
  SampleRunner runner(GetTempPath());
  SampleOptions options;
  options.set_input_is_dslx(true);
  options.set_ir_converter_args({"--top=main"});
  options.set_sample_type(fuzzer::SAMPLE_TYPE_PROC);
  options.set_use_jit(true);
  options.set_optimize_ir(true);
  options.set_llvm_opt_level(1);
  XLS_ASSERT_OK_AND_ASSIGN(ArgsBatch args_batch,
                           ToArgsBatch({{"bits[1]:1"}, {"bits[1]:0"}}));
  XLS_ASSERT_OK(
      runner.Run(Sample(std::string(kProcCounterDSLX), options, args_batch,
                        /*ir_channel_names=*/{"sample__enable_counter"})));
  XLS_ASSERT_OK_AND_ASSIGN(
      std::string opt_ir_results,
      GetFileContents(GetTempPath() / "sample.opt.ir.results"));
  EXPECT_THAT(opt_ir_results, HasSubstr("bits[32]:0x2b"));
}

}  // namespace
}  // namespace xls
