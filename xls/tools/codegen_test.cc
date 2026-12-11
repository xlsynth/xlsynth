// Copyright 2026 The XLS Authors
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

#include "xls/tools/codegen.h"

#include <memory>
#include <optional>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/codegen/codegen_options.h"
#include "xls/common/status/matchers.h"
#include "xls/common/status/status_macros.h"
#include "xls/ir/bits.h"
#include "xls/ir/block.h"
#include "xls/ir/function.h"
#include "xls/ir/function_builder.h"
#include "xls/ir/ir_test_base.h"
#include "xls/ir/package.h"
#include "xls/ir/register.h"
#include "xls/ir/value.h"
#include "xls/tools/codegen_flags.pb.h"
#include "xls/tools/scheduling_options_flags.pb.h"

namespace xls {
namespace {

using ::absl_testing::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;

class CodegenTest : public IrTestBase {
 protected:
  absl::StatusOr<std::unique_ptr<VerifiedPackage>> CreateAddXYPackage() {
    std::unique_ptr<VerifiedPackage> p = CreatePackage();
    FunctionBuilder fb("simple", p.get());
    fb.Add(fb.Param("x", p->GetBitsType(8)), fb.Param("y", p->GetBitsType(8)));
    XLS_ASSIGN_OR_RETURN(Function * f, fb.Build());
    XLS_RETURN_IF_ERROR(p->SetTop(f));
    return p;
  }
};

TEST_F(CodegenTest, PipelineFailsEarlyWithoutPipelineStagesOrClockPeriod) {
  XLS_ASSERT_OK_AND_ASSIGN(std::unique_ptr<VerifiedPackage> p,
                           CreateAddXYPackage());
  CodegenFlagsProto codegen_flags;
  codegen_flags.set_generator(GENERATOR_KIND_PIPELINE);
  // Leave delay_model unset too so this verifies timing options are validated
  // before delay model setup.
  SchedulingOptionsFlagsProto scheduling_flags;

  EXPECT_THAT(ScheduleAndCodegen(p.get(), scheduling_flags, codegen_flags,
                                 /*with_delay_model=*/true),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("--pipeline_stages"),
                             HasSubstr("--clock_period_ps"))));
}

TEST_F(CodegenTest, PipelineRejectsNegativeTimingOptions) {
  XLS_ASSERT_OK_AND_ASSIGN(std::unique_ptr<VerifiedPackage> p,
                           CreateAddXYPackage());
  CodegenFlagsProto codegen_flags;
  codegen_flags.set_generator(GENERATOR_KIND_PIPELINE);

  SchedulingOptionsFlagsProto bad_stages;
  bad_stages.set_delay_model("unit");
  bad_stages.set_pipeline_stages(-1);
  EXPECT_THAT(ScheduleAndCodegen(p.get(), bad_stages, codegen_flags,
                                 /*with_delay_model=*/true),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("--pipeline_stages must be positive")));

  SchedulingOptionsFlagsProto bad_clock;
  bad_clock.set_delay_model("unit");
  bad_clock.set_clock_period_ps(-100);
  EXPECT_THAT(ScheduleAndCodegen(p.get(), bad_clock, codegen_flags,
                                 /*with_delay_model=*/true),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("--clock_period_ps must be positive")));
}

TEST_F(CodegenTest, CombinationalDoesNotRequireTimingOptions) {
  XLS_ASSERT_OK_AND_ASSIGN(std::unique_ptr<VerifiedPackage> p,
                           CreateAddXYPackage());
  CodegenFlagsProto codegen_flags;
  codegen_flags.set_generator(GENERATOR_KIND_COMBINATIONAL);
  SchedulingOptionsFlagsProto scheduling_flags;

  XLS_EXPECT_OK(ScheduleAndCodegen(p.get(), scheduling_flags, codegen_flags,
                                   /*with_delay_model=*/false));
}

TEST_F(CodegenTest, ResetRemovalPreservesConstantRegisterCleanup) {
  auto p = CreatePackage();
  FunctionBuilder fb("zero", p.get());
  fb.Literal(UBits(0, 8));
  XLS_ASSERT_OK_AND_ASSIGN(Function * f, fb.Build());
  XLS_ASSERT_OK(p->SetTop(f));
  CodegenFlagsProto flags;
  flags.set_generator(GENERATOR_KIND_PIPELINE);
  flags.set_codegen_version(CODEGEN_VERSION_ONE_DOT_FIVE);
  flags.set_flop_inputs(true);
  flags.set_flop_outputs(true);
  flags.set_input_valid_signal("in_valid");
  flags.set_output_valid_signal("out_valid");
  flags.set_reset("rst");
  flags.set_reset_data_path(true);
  flags.set_remove_redundant_resets(true);
  SchedulingOptionsFlagsProto scheduling;
  scheduling.set_pipeline_stages(3);
  scheduling.set_delay_model("unit");
  XLS_ASSERT_OK(ScheduleAndConvertToBlock(p.get(), scheduling, flags,
                                          /*with_delay_model=*/true)
                    .status());

  // The zero result matches its reset value, so the output data register
  // should disappear entirely. Only the valid pipeline remains.
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, p->GetTopAsBlock());
  EXPECT_FALSE(block->GetRegisters().empty());
  for (Register* reg : block->GetRegisters()) {
    EXPECT_EQ(reg->type(), p->GetBitsType(1)) << reg->name();
  }
}

TEST_F(CodegenTest, BlockToVerilogOnlyQualifiesTheNamedResult) {
  auto p = CreatePackage();
  BlockBuilder bb("example", p.get());
  bb.AddClockPort("clk");
  BValue rst = bb.ResetPort("rst", {});
  BValue en = bb.InputPort("en", p->GetBitsType(1));
  BValue data = bb.InputPort("data", p->GetBitsType(8));
  BValue a = bb.InsertRegister("a", data, rst, Value(UBits(0, 8)), en);
  BValue b =
      bb.InsertRegister("b", bb.Reverse(data), rst, Value(UBits(0, 8)), en);
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * valid,
      bb.block()->AddRegister("v", p->GetBitsType(1), Value(UBits(0, 1))));
  BValue v = bb.RegisterRead(valid);
  bb.RegisterWrite(valid, en, /*load_enable=*/std::nullopt, rst);
  bb.OutputPort("result", bb.Add(a, b));
  bb.OutputPort("valid", v);
  bb.OutputPort("debug", b);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb.Build());
  XLS_ASSERT_OK(p->SetTop(block));
  CodegenFlagsProto flags;
  flags.set_generator(GENERATOR_KIND_PIPELINE);
  flags.set_input_valid_signal("en");
  flags.set_output_valid_signal("valid");
  flags.set_output_port_name("result");
  flags.set_remove_redundant_resets(true);

  XLS_ASSERT_OK_AND_ASSIGN(auto rtl, BlockToVerilog(p.get(), flags));
  EXPECT_THAT(rtl.verilog_text, HasSubstr("===== Pipe stage 0:"));
  XLS_ASSERT_OK_AND_ASSIGN(Register * payload, block->GetRegister("a"));
  XLS_ASSERT_OK_AND_ASSIGN(Register * debug, block->GetRegister("b"));
  EXPECT_FALSE(payload->reset_value().has_value());
  EXPECT_TRUE(debug->reset_value().has_value());
  EXPECT_TRUE(valid->reset_value().has_value());
}

TEST_F(CodegenTest, ResetRemovalPreservesLayoutWhenNothingIsRemoved) {
  auto p = CreatePackage();
  BlockBuilder bb("example", p.get());
  bb.AddClockPort("clk");
  BValue rst = bb.ResetPort("rst", {});
  BValue data = bb.InputPort("data", p->GetBitsType(8));
  bb.OutputPort("out", bb.InsertRegister("q", data, rst, Value(UBits(0, 8))));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb.Build());
  XLS_ASSERT_OK(p->SetTop(block));
  CodegenFlagsProto flags;
  flags.set_generator(GENERATOR_KIND_PIPELINE);
  XLS_ASSERT_OK_AND_ASSIGN(auto before, BlockToVerilog(p.get(), flags));
  flags.set_remove_redundant_resets(true);
  XLS_ASSERT_OK_AND_ASSIGN(auto after, BlockToVerilog(p.get(), flags));
  EXPECT_EQ(before.verilog_text, after.verilog_text);
}

TEST_F(CodegenTest, CodegenOptionsFromProtoPropagatesMaxTraceVerbosity) {
  CodegenFlagsProto proto;
  proto.set_max_trace_verbosity(3);

  XLS_ASSERT_OK_AND_ASSIGN(verilog::CodegenOptions options,
                           CodegenOptionsFromProto(proto));
  EXPECT_EQ(options.max_trace_verbosity(), 3);
}

TEST_F(CodegenTest, CodegenOptionsFromProtoPropagatesPreservePorts) {
  CodegenFlagsProto default_proto;
  XLS_ASSERT_OK_AND_ASSIGN(verilog::CodegenOptions default_options,
                           CodegenOptionsFromProto(default_proto));
  EXPECT_TRUE(default_options.preserve_ports());

  CodegenFlagsProto disabled_proto;
  disabled_proto.set_preserve_ports(false);
  XLS_ASSERT_OK_AND_ASSIGN(verilog::CodegenOptions disabled_options,
                           CodegenOptionsFromProto(disabled_proto));
  EXPECT_FALSE(disabled_options.preserve_ports());
}

TEST_F(CodegenTest, CodegenOptionsFromProtoAddInvariantAssertions) {
  for (GeneratorKind kind :
       {GENERATOR_KIND_COMBINATIONAL, GENERATOR_KIND_PIPELINE}) {
    CodegenFlagsProto default_proto;
    default_proto.set_generator(kind);
    XLS_ASSERT_OK_AND_ASSIGN(verilog::CodegenOptions default_options,
                             CodegenOptionsFromProto(default_proto));
    EXPECT_TRUE(default_options.add_invariant_assertions());

    CodegenFlagsProto disabled_proto;
    disabled_proto.set_generator(kind);
    disabled_proto.set_add_invariant_assertions(false);
    XLS_ASSERT_OK_AND_ASSIGN(verilog::CodegenOptions disabled_options,
                             CodegenOptionsFromProto(disabled_proto));
    EXPECT_FALSE(disabled_options.add_invariant_assertions());
  }
}

}  // namespace
}  // namespace xls
