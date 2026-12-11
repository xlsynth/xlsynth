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

#include "xls/codegen_v_1_5/register_reset_removal_pass.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "xls/codegen/codegen_options.h"
#include "xls/codegen/module_signature.pb.h"
#include "xls/codegen/op_override.h"
#include "xls/codegen_v_1_5/block_conversion_pass.h"
#include "xls/common/status/matchers.h"
#include "xls/interpreter/block_interpreter.h"
#include "xls/ir/bits.h"
#include "xls/ir/block.h"
#include "xls/ir/channel.h"
#include "xls/ir/function_builder.h"
#include "xls/ir/instantiation.h"
#include "xls/ir/ir_test_base.h"
#include "xls/ir/nodes.h"
#include "xls/ir/op.h"
#include "xls/ir/register.h"
#include "xls/ir/scheduled_builder.h"
#include "xls/ir/value.h"
#include "xls/ir/verifier.h"
#include "xls/passes/pass_base.h"

namespace xls::codegen {
namespace {

using ::absl_testing::IsOkAndHolds;

class RegisterResetRemovalPassTest : public IrTestBase {
 protected:
  void SetUp() override { bb_.AddClockPort("clk"); }

  absl::StatusOr<bool> Run(const verilog::CodegenOptions& codegen_options =
                               verilog::CodegenOptions()) {
    BlockConversionPassOptions options;
    options.codegen_options = codegen_options;
    options.codegen_options.remove_redundant_resets(true);
    PassResults results;
    BlockConversionContext context;
    return RegisterResetRemovalPass().Run(p_.get(), options, &results, context);
  }

  void ExpectReset(Block* block, BValue read, bool expected) {
    Register* reg = read.node()->As<RegisterRead>()->GetRegister();
    EXPECT_EQ(reg->reset_value().has_value(), expected) << reg->name();
    XLS_ASSERT_OK_AND_ASSIGN(auto writes, block->GetRegisterWrites(reg));
    for (RegisterWrite* write : writes) {
      EXPECT_EQ(write->reset().has_value(), expected) << reg->name();
    }
  }

  std::unique_ptr<VerifiedPackage> p_ = CreatePackage();
  BlockBuilder bb_{"dut", p_.get()};
  BValue data_ = bb_.InputPort("data", p_->GetBitsType(8));
  BValue push_ = bb_.InputPort("push", p_->GetBitsType(1));
  BValue ready_ = bb_.InputPort("ready", p_->GetBitsType(1));
  const Value zero_ = Value(UBits(0, 8));
  const Value invalid_ = Value(UBits(0, 1));

  void CheckSelectedSlot(bool one_hot_at_reset) {
    BValue rst = bb_.ResetPort("rst", {});
    XLS_ASSERT_OK_AND_ASSIGN(
        Register * lo,
        bb_.block()->AddRegister("lo", p_->GetBitsType(1), Value(UBits(1, 1))));
    XLS_ASSERT_OK_AND_ASSIGN(
        Register * hi,
        bb_.block()->AddRegister("hi", p_->GetBitsType(1),
                                 Value(UBits(one_hot_at_reset ? 0 : 1, 1))));
    BValue a = bb_.RegisterRead(lo);
    BValue b = bb_.RegisterRead(hi);
    bb_.RegisterWrite(lo, b, /*load_enable=*/std::nullopt, rst);
    bb_.RegisterWrite(hi, a, /*load_enable=*/std::nullopt, rst);
    BValue writes = bb_.Concat({ready_, push_});
    BValue valid = bb_.InsertRegister("valid", writes, rst, Value(UBits(0, 2)));
    BValue first = bb_.InsertRegister("first", data_, rst, zero_, push_);
    // The second word loads on the wrong enable. Even a one-hot pointer
    // cannot guarantee that it is loaded before being read.
    BValue second =
        bb_.InsertRegister("second", bb_.Reverse(data_), rst, zero_, push_);
    BValue present = bb_.OrReduce(bb_.And(valid, bb_.Concat({b, a})));
    BValue word = bb_.Or(bb_.And(first, bb_.SignExtend(a, 8)),
                         bb_.And(second, bb_.SignExtend(b, 8)));
    bb_.OutputPort("out", bb_.Select(present, word, data_));
    XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
    EXPECT_THAT(Run(), IsOkAndHolds(one_hot_at_reset));
    ExpectReset(block, first, !one_hot_at_reset);
    ExpectReset(block, second, true);
    ExpectReset(block, valid, true);
    ExpectReset(block, a, true);
    ExpectReset(block, b, true);
    XLS_EXPECT_OK(VerifyBlock(block));
    EXPECT_THAT(Run(), IsOkAndHolds(false));
  }
};

TEST_F(RegisterResetRemovalPassTest, SelectedSlotMustHaveLoaded) {
  CheckSelectedSlot(/*one_hot_at_reset=*/true);
}

TEST_F(RegisterResetRemovalPassTest, QueueUsesPointersAndFullBit) {
  BValue rst = bb_.ResetPort("rst", {});
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * rd,
      bb_.block()->AddRegister("rd", p_->GetBitsType(1), invalid_));
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * wr,
      bb_.block()->AddRegister("wr", p_->GetBitsType(1), invalid_));
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * full,
      bb_.block()->AddRegister("last_was_push", p_->GetBitsType(1), invalid_));
  BValue head = bb_.RegisterRead(rd);
  BValue tail = bb_.RegisterRead(wr);
  BValue pushed = bb_.RegisterRead(full);
  BValue empty = bb_.And(bb_.Eq(head, tail), bb_.Not(pushed));
  BValue pop = bb_.And(ready_, bb_.Not(empty));
  BValue put = bb_.And(push_, bb_.Not(bb_.And(ready_, empty)));
  bb_.RegisterWrite(rd, bb_.Not(head), pop, rst);
  bb_.RegisterWrite(wr, bb_.Not(tail), put, rst);
  bb_.RegisterWrite(full, put, bb_.Ne(put, pop), rst);
  BValue load0 = bb_.And(put, bb_.Not(tail));
  BValue load1 = bb_.And(put, tail);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, load0);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, load1);
  BValue wrong = bb_.InsertRegister("wrong", data_, rst, zero_, load1);
  BValue word = bb_.Select(head, b, a);
  bb_.OutputPort("out", bb_.Select(empty, data_, word));
  BValue other_tail =
      bb_.InsertRegister("other_tail", data_, rst, zero_, load1);
  BValue available = bb_.Or(bb_.Ne(head, tail), pushed);
  bb_.OutputPort(
      "other",
      bb_.Select(available, bb_.Select(head, other_tail, wrong), data_));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, false);
  ExpectReset(block, other_tail, false);
  ExpectReset(block, wrong, true);
  ExpectReset(block, head, true);
  ExpectReset(block, tail, true);
  ExpectReset(block, pushed, true);
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, MultipleSelectedSlotsCanExposeStaleData) {
  CheckSelectedSlot(/*one_hot_at_reset=*/false);
}

TEST_F(RegisterResetRemovalPassTest, AllUsesMustBeGuarded) {
  BValue rst =
      bb_.ResetPort("rst_n", {.asynchronous = false, .active_low = true});
  BValue valid = bb_.InsertRegister("occupied", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, Value(UBits(42, 8)), push_);
  BValue b = bb_.InsertRegister("b", bb_.Reverse(data_), rst, zero_, push_);
  BValue sum = bb_.Add(a, b);
  bb_.Add(a, data_);  // A dead computation cannot observe a's reset value.
  bb_.OutputPort("out", bb_.Select(valid, sum, data_));
  bb_.OutputPort("other", bb_.Gate(bb_.And(valid, ready_), bb_.Negate(sum)));
  bb_.OutputPort("debug", bb_.BitSlice(b, 0, 1));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  PassResults results;
  BlockConversionContext context;
  BlockConversionPassOptions options;
  EXPECT_THAT(
      RegisterResetRemovalPass().Run(p_.get(), options, &results, context),
      IsOkAndHolds(false));
  ExpectReset(block, a, true);
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
  XLS_ASSERT_OK_AND_ASSIGN(auto* write,
                           block->GetUniqueRegisterWrite(
                               a.node()->As<RegisterRead>()->GetRegister()));
  EXPECT_EQ(write->load_enable(), push_.node());
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, ValidLoadMustAlsoLoadPayload) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("occupied", push_, rst, invalid_, ready_);
  BValue transfer = bb_.And(ready_, push_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, transfer);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_,
                                bb_.And(transfer, bb_.BitSlice(data_, 0, 1)));
  // On a stall the valid bit holds. The first valid item can arrive even if
  // the extra condition on b's load is false.
  bb_.OutputPort("out", bb_.Gate(valid, bb_.Add(a, b)));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  // Fill both registers, stall, then reset and accept an even input. The
  // first output after the second reset needs b's reset value even though
  // b previously held 13.
  const std::vector<absl::flat_hash_map<std::string, uint64_t>> inputs = {
      {{"rst", 1}, {"push", 0}, {"ready", 0}, {"data", 0}},
      {{"rst", 0}, {"push", 1}, {"ready", 1}, {"data", 13}},
      {{"rst", 0}, {"push", 1}, {"ready", 0}, {"data", 17}},
      {{"rst", 1}, {"push", 0}, {"ready", 0}, {"data", 0}},
      {{"rst", 0}, {"push", 1}, {"ready", 0}, {"data", 8}},
      {{"rst", 0}, {"push", 1}, {"ready", 1}, {"data", 2}},
      {{"rst", 0}, {"push", 0}, {"ready", 1}, {"data", 0}},
  };
  XLS_ASSERT_OK_AND_ASSIGN(auto before,
                           InterpretSequentialBlock(block, inputs));
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, valid, true);
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  EXPECT_THAT(InterpretSequentialBlock(block, inputs), IsOkAndHolds(before));
}

TEST_F(RegisterResetRemovalPassTest, ValidFeedbackMayHoldWithoutPayloadLoad) {
  BValue rst_n =
      bb_.ResetPort("rst_n", {.asynchronous = false, .active_low = true});
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * reg,
      bb_.block()->AddRegister("v", p_->GetBitsType(1), invalid_));
  BValue valid = bb_.RegisterRead(reg);
  // A stalled item stays valid without reloading the payload. On a rising
  // edge of valid, push must be high and reset must be inactive.
  BValue hold = bb_.And(valid, bb_.Not(ready_));
  bb_.RegisterWrite(reg, bb_.Or(push_, hold), /*load_enable=*/std::nullopt,
                    rst_n);
  BValue a =
      bb_.InsertRegister("a", data_, rst_n, zero_, bb_.And(push_, rst_n));
  BValue b =
      bb_.InsertRegister("b", data_, rst_n, zero_, bb_.And(push_, ready_));
  bb_.OutputPort("out", bb_.Gate(valid, bb_.Add(a, b)));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
}

TEST_F(RegisterResetRemovalPassTest,
       InactiveLowControlHasSynchronousDataReset) {
  BValue rst_n =
      bb_.ResetPort("rst_n", {.asynchronous = false, .active_low = true});
  BValue inactive =
      bb_.InsertRegister("inactive", bb_.Not(bb_.And(push_, rst_n)));
  BValue word = bb_.InsertRegister("word", data_, rst_n, zero_, push_);
  BValue late = bb_.InsertRegister("late", data_, rst_n, zero_, ready_);
  bb_.OutputPort("out", bb_.Select(inactive, data_, bb_.Add(word, late)));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, word, false);
  ExpectReset(block, late, true);
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, GuardMayHoldThroughReset) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue inactive =
      bb_.InsertRegister("inactive", bb_.Or(rst, bb_.Not(push_)), ready_);
  BValue word = bb_.InsertRegister("word", data_, rst, zero_, push_);
  bb_.OutputPort("out", bb_.Select(inactive, data_, word));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, word, true);
}

TEST_F(RegisterResetRemovalPassTest, OppositeUsesDoNotShareAGuard) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue word = bb_.InsertRegister("word", data_, rst, zero_, push_);
  bb_.OutputPort("out", bb_.Select(valid, word, data_));
  bb_.OutputPort("debug", bb_.Select(valid, data_, word));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, word, true);
}

TEST_F(RegisterResetRemovalPassTest, StateComparisonProtectsDelayedRead) {
  BValue rst = bb_.ResetPort("rst", {});
  XLS_ASSERT_OK_AND_ASSIGN(Register * reg,
                           bb_.block()->AddRegister("phase", p_->GetBitsType(2),
                                                    Value(UBits(0, 2))));
  BValue phase = bb_.RegisterRead(reg);
  BValue idle = bb_.Literal(UBits(0, 2));
  BValue pending = bb_.Literal(UBits(1, 2));
  BValue active = bb_.Literal(UBits(2, 2));
  BValue advance = bb_.And(bb_.Eq(phase, pending), ready_);
  BValue next = bb_.Select(push_, pending, bb_.Select(advance, active, phase));
  bb_.RegisterWrite(reg, next, /*load_enable=*/std::nullopt, rst);
  BValue saved = bb_.InsertRegister("saved", data_, rst, zero_, push_);
  BValue missed =
      bb_.InsertRegister("missed", data_, rst, zero_, bb_.And(push_, ready_));
  BValue send = bb_.And(bb_.Eq(phase, active), ready_);
  bb_.OutputPort("out", bb_.Select(send, bb_.Add(saved, missed), data_));
  BValue early = bb_.InsertRegister("early", data_, rst, zero_, push_);
  BValue copy =
      bb_.InsertRegister("copy", early, rst, zero_, bb_.Ne(idle, phase));
  bb_.OutputPort("debug", copy);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, phase, true);
  ExpectReset(block, saved, false);
  ExpectReset(block, early, false);
  ExpectReset(block, missed, true);
  ExpectReset(block, copy, true);
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, StateCanStartInTheReadPhase) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue phase = bb_.InsertRegister("phase", bb_.BitSlice(data_, 0, 2), rst,
                                    Value(UBits(2, 2)), push_);
  BValue saved = bb_.InsertRegister("saved", data_, rst, zero_, push_);
  BValue send = bb_.Eq(bb_.Literal(UBits(2, 2)), phase);
  bb_.OutputPort("out", bb_.Select(send, saved, data_));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, saved, true);
}

TEST_F(RegisterResetRemovalPassTest, ReadPhaseLoadsBeforeLaterSendPhase) {
  BValue rst =
      bb_.ResetPort("rst_n", {.asynchronous = false, .active_low = true});
  XLS_ASSERT_OK_AND_ASSIGN(Register * reg,
                           bb_.block()->AddRegister("phase", p_->GetBitsType(2),
                                                    Value(UBits(0, 2))));
  BValue phase = bb_.RegisterRead(reg);
  BValue one = bb_.Literal(UBits(1, 2));
  bb_.RegisterWrite(reg, bb_.Add(phase, one), push_, rst);
  BValue read = bb_.And(push_, bb_.Eq(phase, bb_.Literal(UBits(0, 2))));
  BValue valid =
      bb_.InsertRegister("valid", bb_.Eq(phase, one), rst, invalid_, push_);
  // The first read precedes the first send, regardless of how often the
  // counter stalls. There is no load on the cycle that sets valid.
  BValue data = bb_.InsertRegister("saved", data_, rst, zero_, read);
  BValue missed =
      bb_.InsertRegister("missed", data_, rst, zero_, bb_.And(ready_, read));
  bb_.OutputPort("out", bb_.Gate(valid, bb_.Add(data, missed)));
  bb_.OutputPort("phase_out", phase);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, data, false);
  ExpectReset(block, missed, true);
  ExpectReset(block, phase, true);
  ExpectReset(block, valid, true);
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, ReadCanStallAtEitherPipelineStage) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue forward = bb_.InputPort("forward", p_->GetBitsType(1));
  XLS_ASSERT_OK_AND_ASSIGN(Register * phase_reg,
                           bb_.block()->AddRegister("phase", p_->GetBitsType(2),
                                                    Value(UBits(0, 2))));
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * first,
      bb_.block()->AddRegister("first", p_->GetBitsType(1), invalid_));
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * second,
      bb_.block()->AddRegister("second", p_->GetBitsType(1), invalid_));
  BValue phase = bb_.RegisterRead(phase_reg);
  BValue v1 = bb_.RegisterRead(first);
  BValue v2 = bb_.RegisterRead(second);
  BValue accept2 = bb_.Or(bb_.Not(v2), ready_);
  BValue send1 = bb_.And(v1, forward);
  BValue move = bb_.And(send1, accept2);
  BValue accept1 = bb_.Or(bb_.Not(v1), move);
  BValue issue = bb_.And(push_, accept1);
  bb_.RegisterWrite(first, push_, accept1, rst);
  bb_.RegisterWrite(second, send1, accept2, rst);
  BValue one = bb_.Literal(UBits(1, 2));
  bb_.RegisterWrite(phase_reg, bb_.Add(phase, one), issue, rst);
  BValue read1 = bb_.InsertRegister(
      "read1", bb_.Eq(phase, bb_.Literal(UBits(0, 2))), rst, invalid_, issue);
  BValue out1 =
      bb_.InsertRegister("out1", bb_.Eq(phase, one), rst, invalid_, issue);
  BValue read2 = bb_.InsertRegister("read2", read1, rst, invalid_, move);
  BValue out2 = bb_.InsertRegister("out2", out1, rst, invalid_, move);

  // Only the first read can retire before the first send. The opcodes
  // themselves can have arbitrary values while their stage is empty.
  BValue load = bb_.And(bb_.And(v2, ready_), read2);
  BValue saved = bb_.InsertRegister("saved", data_, rst, zero_, load);
  BValue missed =
      bb_.InsertRegister("missed", data_, rst, zero_, bb_.And(load, push_));
  bb_.OutputPort("out", bb_.Gate(bb_.And(v2, out2), bb_.Add(saved, missed)));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  for (BValue data : {read1, read2, out1, out2, saved}) {
    ExpectReset(block, data, false);
  }
  for (BValue control : {v1, v2, phase, missed}) {
    ExpectReset(block, control, true);
  }
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, SendCanPrecedeReadAfterReset) {
  BValue rst = bb_.ResetPort("rst", {});
  XLS_ASSERT_OK_AND_ASSIGN(Register * reg,
                           bb_.block()->AddRegister("phase", p_->GetBitsType(2),
                                                    Value(UBits(1, 2))));
  BValue phase = bb_.RegisterRead(reg);
  BValue one = bb_.Literal(UBits(1, 2));
  bb_.RegisterWrite(reg, bb_.Add(phase, one), push_, rst);
  BValue read = bb_.And(push_, bb_.Eq(phase, bb_.Literal(UBits(0, 2))));
  BValue valid =
      bb_.InsertRegister("valid", bb_.Eq(phase, one), rst, invalid_, push_);
  BValue data = bb_.InsertRegister("saved", data_, rst, zero_, read);
  bb_.OutputPort("out", bb_.Gate(valid, data));
  bb_.OutputPort("phase_out", phase);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, data, true);
}

TEST_F(RegisterResetRemovalPassTest, LateOrUninitializedControlCanSendFirst) {
  BValue rst = bb_.ResetPort("rst", {});
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * late,
      bb_.block()->AddRegister("late", p_->GetBitsType(4), Value(UBits(0, 4))));
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * unknown,
      bb_.block()->AddRegister("unknown", p_->GetBitsType(4)));
  BValue phase = bb_.RegisterRead(late);
  BValue any = bb_.RegisterRead(unknown);
  BValue one = bb_.Literal(UBits(1, 4));
  bb_.RegisterWrite(late, bb_.Add(phase, one), push_, rst);
  bb_.RegisterWrite(unknown, bb_.Add(any, one), push_);
  // The first counterexample requires more than eight transitions. A
  // partial backwards traversal is insufficient to justify removal.
  BValue send = bb_.InsertRegister(
      "send", bb_.Eq(phase, bb_.Literal(UBits(12, 4))), rst, invalid_, push_);
  BValue load = bb_.And(push_, bb_.Eq(phase, bb_.Literal(UBits(13, 4))));
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, load);
  bb_.OutputPort("late_out", bb_.Gate(send, a));
  // The second counter could start at one, bypassing its first load.
  BValue valid =
      bb_.InsertRegister("valid", bb_.Eq(any, one), rst, invalid_, push_);
  BValue read = bb_.And(push_, bb_.Eq(any, bb_.Literal(UBits(0, 4))));
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, read);
  bb_.OutputPort("unknown_out", bb_.Gate(valid, b));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, a, true);
  ExpectReset(block, b, true);
}

TEST_F(RegisterResetRemovalPassTest, StandaloneBlockRequiresAnOutputContract) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("occupied", push_, rst, invalid_);
  BValue payload = bb_.InsertRegister("payload", data_, rst, zero_, push_);
  bb_.OutputPort("answer", payload);
  bb_.OutputPort("out_valid", valid);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  XLS_ASSERT_OK(p_->SetTop(block));

  // Neither the port name nor the matching enables establish a contract.
  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, payload, true);

  verilog::ModuleSignatureProto signature;
  auto* port = signature.add_data_ports();
  port->set_direction(verilog::PORT_DIRECTION_OUTPUT);
  port->set_name("answer");
  port->set_width(8);
  auto* control =
      signature.mutable_pipeline()->mutable_pipeline_control()->mutable_valid();
  control->set_input_name("push");
  control->set_output_name("out_valid");
  block->SetSignature(signature);
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, payload, false);
  ExpectReset(block, valid, true);
}

TEST_F(RegisterResetRemovalPassTest, SignatureIncludesElidedTokenOutput) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("occupied", push_, rst, invalid_);
  BValue payload = bb_.InsertRegister("payload", data_, rst, zero_, push_);
  bb_.OutputPort("debug", payload);
  bb_.OutputPort("out_valid", valid);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  XLS_ASSERT_OK(p_->SetTop(block));

  // A token result survives in the signature after the physical zero-width
  // port has been removed. No other output inherits its validity contract.
  verilog::ModuleSignatureProto signature;
  auto* port = signature.add_data_ports();
  port->set_direction(verilog::PORT_DIRECTION_OUTPUT);
  port->set_name("result");
  port->set_width(0);
  auto* control =
      signature.mutable_pipeline()->mutable_pipeline_control()->mutable_valid();
  control->set_input_name("push");
  control->set_output_name("out_valid");
  block->SetSignature(signature);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, payload, true);
  ExpectReset(block, valid, true);
}

TEST_F(RegisterResetRemovalPassTest, ChannelPayloadAndEnabledWrites) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue first = bb_.InsertRegister("first", data_, rst, zero_, push_);
  BValue valid = bb_.InsertRegister("v", push_, rst, invalid_);
  BValue advance = bb_.And(valid, ready_);
  BValue second =
      bb_.InsertRegister("second", bb_.Negate(first), rst, zero_, advance);
  BValue out_valid = bb_.InsertRegister("v2", advance, rst, invalid_);
  BValue shared = bb_.InsertRegister("shared", ready_, rst, invalid_, advance);
  bb_.OutputPort("result", second);
  bb_.OutputPort("has_item", out_valid);
  bb_.OutputPort("response", shared);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  XLS_ASSERT_OK(p_->SetTop(block));
  XLS_ASSERT_OK(block->AddChannelPortMetadata(ChannelPortMetadata{
      .channel_name = "channel",
      .type = p_->GetBitsType(8),
      .direction = ChannelDirection::kSend,
      .channel_kind = ChannelKind::kStreaming,
      .flop_kind = FlopKind::kFlop,
      .data_port = "result",
      .valid_port = "has_item",
      .ready_port = "ready",
  }));
  // A shared port may carry data on one channel and ready on another.
  XLS_ASSERT_OK(block->AddChannelPortMetadata(ChannelPortMetadata{
      .channel_name = "response",
      .type = p_->GetBitsType(1),
      .direction = ChannelDirection::kSend,
      .channel_kind = ChannelKind::kStreaming,
      .flop_kind = FlopKind::kFlop,
      .data_port = "response",
      .valid_port = "has_item",
      .ready_port = "ready",
  }));
  XLS_ASSERT_OK(block->AddChannelPortMetadata(ChannelPortMetadata{
      .channel_name = "request",
      .type = p_->GetBitsType(8),
      .direction = ChannelDirection::kReceive,
      .channel_kind = ChannelKind::kStreaming,
      .flop_kind = FlopKind::kFlop,
      .data_port = "data",
      .valid_port = "push",
      .ready_port = "response",
  }));

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, first, false);
  ExpectReset(block, second, false);
  ExpectReset(block, shared, true);
  ExpectReset(block, valid, true);
  ExpectReset(block, out_valid, true);
}

TEST_F(RegisterResetRemovalPassTest, AlternativeWritesRequireTheSameValidBit) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  BValue first = bb_.And(valid, ready_);
  BValue second = bb_.And(valid, push_);
  BValue good =
      bb_.InsertRegister("good", a, rst, zero_, bb_.Or(first, second));
  BValue bad = bb_.InsertRegister("bad", b, rst, zero_, bb_.Or(first, push_));
  bb_.OutputPort("out", bb_.Add(good, bad));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
  ExpectReset(block, good, true);
  ExpectReset(block, bad, true);
}

TEST_F(RegisterResetRemovalPassTest, SkidBufferSelectsOneValidEntry) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue data = bb_.InsertRegister("word", data_, rst, zero_, push_);
  BValue spill = bb_.And(valid, bb_.Not(ready_));
  BValue skid_valid = bb_.InsertRegister("skid_valid", spill, rst, invalid_);
  BValue skid = bb_.InsertRegister("skid", data, rst, zero_, spill);
  bb_.OutputPort("out", bb_.Select(skid_valid, skid, data));
  bb_.OutputPort("has_item", bb_.Or(valid, skid_valid));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  XLS_ASSERT_OK(p_->SetTop(block));
  XLS_ASSERT_OK(block->AddChannelPortMetadata(ChannelPortMetadata{
      .channel_name = "response",
      .type = p_->GetBitsType(8),
      .direction = ChannelDirection::kSend,
      .channel_kind = ChannelKind::kStreaming,
      .flop_kind = FlopKind::kSkid,
      .data_port = "out",
      .valid_port = "has_item",
      .ready_port = "ready",
  }));

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, data, false);
  ExpectReset(block, skid, false);
  ExpectReset(block, valid, true);
  ExpectReset(block, skid_valid, true);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, OnlySelectedInputMustBeValid) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue select = bb_.InputPort("select", p_->GetBitsType(1));
  BValue valid0 = bb_.InsertRegister("valid0", push_, rst, invalid_);
  BValue valid1 = bb_.InsertRegister("valid1", ready_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, ready_);
  // A predicated receive requires its input only when selected. This is
  // the shape produced by a proc that muxes two streaming inputs.
  BValue enabled =
      bb_.And(bb_.Or(valid0, select), bb_.Or(valid1, bb_.Not(select)));
  BValue sink =
      bb_.InsertRegister("sink", bb_.Select(select, b, a), rst, zero_, enabled);
  bb_.OutputPort("out", sink);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, false);
  ExpectReset(block, valid0, true);
  ExpectReset(block, valid1, true);
  ExpectReset(block, sink, true);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, OneHotAndPriorityCasesUseLowBitFirst) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid0 = bb_.InsertRegister("valid0", push_, rst, invalid_);
  BValue valid1 = bb_.InsertRegister("valid1", ready_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, ready_);
  BValue crossed = bb_.InsertRegister("crossed", data_, rst, zero_, ready_);
  BValue fallback = bb_.InsertRegister("fallback", data_, rst, zero_, push_);
  BValue select = bb_.Concat({valid1, bb_.And(valid0, ready_)});
  bb_.OutputPort("one_hot", bb_.OneHotSelect(select, {a, b}));
  bb_.OutputPort("priority", bb_.PrioritySelect(select, {a, b}, fallback));
  bb_.OutputPort("other", bb_.OneHotSelect(select, {crossed, data_}));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, false);
  ExpectReset(block, valid0, true);
  ExpectReset(block, valid1, true);
  ExpectReset(block, crossed, true);
  ExpectReset(block, fallback, true);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, UnrelatedSelectCannotResolveValidOr) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue other = bb_.InsertRegister("other", ready_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  BValue c = bb_.InsertRegister("c", data_, rst, zero_, push_);
  // Both outputs may expose data when valid is low.
  bb_.OutputPort("wrong_select",
                 bb_.Gate(bb_.Or(valid, other), bb_.Select(ready_, data_, a)));
  bb_.OutputPort("extra_term", bb_.Gate(bb_.Or({valid, other, ready_}),
                                        bb_.Select(other, data_, b)));
  bb_.OutputPort("wrong_arm",
                 bb_.Gate(bb_.Or(valid, other), bb_.Select(other, c, data_)));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, a, true);
  ExpectReset(block, b, true);
  ExpectReset(block, c, true);
}

TEST_F(RegisterResetRemovalPassTest, ObservableGateDoesNotClampTheOutput) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  bb_.OutputPort("clamped", bb_.Gate(valid, a, GateType::kZeroGate));
  bb_.OutputPort("wire", bb_.Gate(valid, b, GateType::kObservableGate));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
}

TEST_F(RegisterResetRemovalPassTest, CustomGateMayForwardInvalidData) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  BValue tapped = bb_.InsertRegister("tapped", data_, rst, zero_, push_);
  bb_.Gate(valid, tapped);
  bb_.OutputPort("gated", bb_.Gate(valid, a));
  bb_.OutputPort("selected", bb_.Select(valid, b, data_));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  verilog::CodegenOptions options;
  options.SetOpOverride(Op::kGate, verilog::OpOverrideGateAssignment(
                                       "assign {output} = {input}"));
  EXPECT_THAT(Run(options), IsOkAndHolds(true));
  ExpectReset(block, a, true);
  ExpectReset(block, b, false);
  ExpectReset(block, tapped, true);
  ExpectReset(block, valid, true);
  XLS_EXPECT_OK(VerifyBlock(block));
}

TEST_F(RegisterResetRemovalPassTest, CustomMultiplierCanObserveBothInputs) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  BValue product = bb_.UMulp(a, b);
  bb_.OutputPort("result", bb_.Gate(valid, bb_.TupleIndex(product, 0)));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  verilog::CodegenOptions options;
  options.SetOpOverride(Op::kUMulp, verilog::OpOverrideInstantiation(
                                        "mul u({input0}, {input1}, {output})"));
  EXPECT_THAT(Run(options), IsOkAndHolds(false));
  ExpectReset(block, a, true);
  ExpectReset(block, b, true);
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, false);
}

TEST_F(RegisterResetRemovalPassTest, OverriddenSelectorMayIgnoreTheGuard) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  bb_.OutputPort("result", bb_.Select(valid, a, data_));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  verilog::CodegenOptions options;
  options.SetOpOverride(
      Op::kSel, verilog::OpOverrideAssignment("assign {output} = {input2}"));
  EXPECT_THAT(Run(options), IsOkAndHolds(false));
  ExpectReset(block, a, true);
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
}

TEST_F(RegisterResetRemovalPassTest, ValidQualifiedAssertionsAndTraces) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue activated =
      bb_.InsertRegister("activated", ready_, rst, invalid_, push_);
  BValue traced = bb_.InsertRegister("traced", data_, rst, zero_, push_);
  BValue checked = bb_.InsertRegister("checked", data_, rst, zero_, push_);
  BValue debug = bb_.InsertRegister("debug", data_, rst, zero_, push_);
  BValue token = bb_.AfterAll({});
  bb_.Trace(token, bb_.And({valid, activated, bb_.Not(rst)}), {traced}, "x={}");
  bb_.Assert(token, bb_.Or({bb_.Not(valid), bb_.OrReduce(checked), rst}),
             "nonzero");
  bb_.Trace(token, bb_.Or(valid, ready_), {debug}, "debug={}");
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, checked, false);
  ExpectReset(block, traced, false);
  ExpectReset(block, activated, false);
  ExpectReset(block, debug, true);
  ExpectReset(block, valid, true);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest,
       InputAndUninitializedValidityAreInsufficient) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("v", push_, rst, invalid_);
  BValue starts_high = bb_.InsertRegister("v1", push_, rst, Value(UBits(1, 1)));
  BValue uninitialized = bb_.InsertRegister("v2", push_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_);
  BValue c = bb_.InsertRegister("c", data_, rst, zero_);
  BValue d = bb_.InsertRegister("d", data_, rst, zero_);
  BValue e = bb_.InsertRegister("e", data_, bb_.Or(rst, ready_), zero_);
  bb_.OutputPort("out", bb_.Gate(valid, a));
  bb_.OutputPort("raw_input_valid", bb_.Gate(push_, b));
  bb_.OutputPort("reset_high", bb_.Gate(starts_high, c));
  bb_.OutputPort("unknown_valid", bb_.Gate(uninitialized, d));
  bb_.OutputPort("independent_reset", bb_.Gate(valid, e));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, c, true);
  ExpectReset(block, d, true);
  ExpectReset(block, e, true);
}

TEST_F(RegisterResetRemovalPassTest, MasksAndBinaryPrioritySelects) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("occupied", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  BValue c = bb_.InsertRegister("c", data_, rst, zero_, push_);
  bb_.OutputPort("mask", bb_.And(a, bb_.SignExtend(bb_.And(valid, ready_), 8)));
  bb_.OutputPort("priority", bb_.PrioritySelect(valid, {b}, c));
  BValue d = bb_.InsertRegister("d", data_, rst, zero_, push_);
  bb_.OutputPort("either", bb_.Gate(bb_.Or(valid, ready_), d));

  // Two bits that qualify one another must not both lose their reset.
  BValue x = bb_.InsertRegister("x", ready_, rst, invalid_);
  BValue y = bb_.InsertRegister("y", push_, rst, invalid_);
  bb_.OutputPort("mutual", bb_.And(x, y));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, false);
  ExpectReset(block, c, true);
  ExpectReset(block, d, true);
  ExpectReset(block, valid, true);
  ExpectReset(block, x, true);
  ExpectReset(block, y, true);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, UnobservedRegisterWithNoValidBit) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue unused = bb_.InsertRegister("unused", data_, rst, zero_, ready_);
  BValue dead = bb_.InsertRegister("dead", data_, rst, zero_, ready_);
  BValue live = bb_.InsertRegister("live", data_, rst, zero_, ready_);
  bb_.Negate(dead);
  bb_.OutputPort("debug", live);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, unused, false);
  ExpectReset(block, dead, false);
  ExpectReset(block, live, true);
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, TokenProjectionDoesNotObserveTupleData) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue bundle = bb_.Tuple({bb_.AfterAll({}), data_});
  Value initial = Value::Tuple({Value::Token(), zero_});
  BValue a = bb_.InsertRegister("a", bundle, rst, initial, push_);
  BValue b = bb_.InsertRegister("b", bundle, rst, initial, push_);
  // Both tokens participate in unconditional assertions. Only the second
  // assertion actually depends on a payload bit.
  bb_.Assert(bb_.TupleIndex(a, 0), ready_, "ready");
  bb_.Assert(bb_.TupleIndex(b, 0), bb_.OrReduce(bb_.TupleIndex(b, 1)),
             "nonzero");
  bb_.OutputPort("out", bb_.Gate(valid, bb_.Add(bb_.TupleIndex(a, 1),
                                                bb_.TupleIndex(b, 1))));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
  XLS_EXPECT_OK(VerifyBlock(block));
}

TEST_F(RegisterResetRemovalPassTest, FifoBypassMayExposeAnInvalidPush) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  for (bool bypass : {false, true}) {
    XLS_ASSERT_OK_AND_ASSIGN(
        FifoInstantiation * fifo,
        bb_.block()->AddFifoInstantiation(
            bypass ? "forwarding" : "buffered",
            FifoConfig(/*depth=*/2, bypass, /*register_push_outputs=*/false,
                       /*register_pop_outputs=*/false),
            p_->GetBitsType(8)));
    bb_.InstantiationInput(fifo, FifoInstantiation::kResetPortName, rst);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPushDataPortName,
                           bypass ? b : a);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPushValidPortName, valid);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPopReadyPortName, ready_);
    // Observe pop_data even when pop_valid is low.
    bb_.OutputPort(
        bypass ? "forwarded" : "buffered_data",
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPopDataPortName));
    bb_.OutputPort(
        bypass ? "forwarded_valid" : "buffered_valid",
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPopValidPortName));
    bb_.OutputPort(
        bypass ? "forwarded_ready" : "buffered_ready",
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPushReadyPortName));
  }
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  const std::vector<absl::flat_hash_map<std::string, uint64_t>> inputs = {
      {{"rst", 1}, {"push", 0}, {"ready", 0}, {"data", 0}},
      {{"rst", 0}, {"push", 1}, {"ready", 1}, {"data", 13}},
      {{"rst", 0}, {"push", 0}, {"ready", 0}, {"data", 4}},
      {{"rst", 0}, {"push", 0}, {"ready", 1}, {"data", 0}},
      {{"rst", 1}, {"push", 0}, {"ready", 0}, {"data", 0}},
      {{"rst", 0}, {"push", 0}, {"ready", 1}, {"data", 0}},
  };
  XLS_ASSERT_OK_AND_ASSIGN(auto before,
                           InterpretSequentialBlock(block, inputs));
  EXPECT_THAT(Run(verilog::CodegenOptions().set_fifo_module("custom_fifo")),
              IsOkAndHolds(false));
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
  EXPECT_THAT(InterpretSequentialBlock(block, inputs), IsOkAndHolds(before));
}

TEST_F(RegisterResetRemovalPassTest, BypassToAValidQualifiedLocalUse) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  for (bool paired : {false, true}) {
    std::string name = paired ? "paired" : "unrelated";
    XLS_ASSERT_OK_AND_ASSIGN(FifoInstantiation * fifo,
                             bb_.block()->AddFifoInstantiation(
                                 name,
                                 FifoConfig(/*depth=*/0, /*bypass=*/true,
                                            /*register_push_outputs=*/false,
                                            /*register_pop_outputs=*/false),
                                 p_->GetBitsType(8)));
    bb_.InstantiationInput(fifo, FifoInstantiation::kResetPortName, rst);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPushDataPortName,
                           paired ? a : b);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPushValidPortName, valid);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPopReadyPortName, ready_);
    BValue data =
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPopDataPortName);
    BValue pop =
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPopValidPortName);
    bb_.OutputPort(
        name + "_ready",
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPushReadyPortName));
    bb_.OutputPort(name + "_valid", pop);
    bb_.OutputPort(name + "_word",
                   bb_.InsertRegister(name + "_sample", data, rst, zero_,
                                      bb_.And(paired ? pop : push_, ready_)));
  }
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, valid, true);
  XLS_EXPECT_OK(VerifyBlock(block));
}

TEST_F(RegisterResetRemovalPassTest, CheckEveryConsumerOfBypassedData) {
  BlockBuilder sink("sink", p_.get());
  sink.AddClockPort("clk");
  BValue word = sink.InputPort("word", p_->GetBitsType(8));
  BValue en = sink.InputPort("en", p_->GetBitsType(1));
  BValue accept = sink.InputPort("accept", p_->GetBitsType(1));
  BValue clear = sink.ResetPort("clear", {});
  // Every use needs the enable input. A predicated receive can proceed
  // without en when holding state, but then selects a constant. This also
  // applies to a data-dependent write enable, which is always observed.
  sink.OutputPort("sample", sink.InsertRegister("payload", word, clear, zero_,
                                                sink.And(en, accept)));
  sink.OutputPort("live", sink.Select(en, word, sink.Literal(zero_)));
  sink.OutputPort("gated", sink.Gate(en, word));
  BValue hold = sink.InsertRegister("hold", accept, clear, invalid_);
  BValue input = sink.Select(hold, sink.Literal(zero_), word);
  BValue enabled = sink.And(sink.Or(en, hold), sink.BitSlice(input, 0, 1));
  sink.OutputPort("flag", sink.InsertRegister("flag_reg", accept, clear,
                                              invalid_, enabled));
  XLS_ASSERT_OK_AND_ASSIGN(Block * consumer, sink.Build());

  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  BValue c = bb_.InsertRegister("c", data_, rst, zero_, push_);
  for (const std::string name : {"paired", "unrelated", "tapped"}) {
    XLS_ASSERT_OK_AND_ASSIGN(FifoInstantiation * fifo,
                             bb_.block()->AddFifoInstantiation(
                                 name + "_fifo",
                                 FifoConfig(/*depth=*/2, /*bypass=*/true,
                                            /*register_push_outputs=*/true,
                                            /*register_pop_outputs=*/false),
                                 p_->GetBitsType(8)));
    bb_.InstantiationInput(fifo, FifoInstantiation::kResetPortName, rst);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPushDataPortName,
                           name == "paired"      ? a
                           : name == "unrelated" ? b
                                                 : c);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPushValidPortName, valid);
    bb_.InstantiationInput(fifo, FifoInstantiation::kPopReadyPortName, ready_);
    BValue data =
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPopDataPortName);
    BValue pop =
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPopValidPortName);
    bb_.OutputPort(
        name + "_ready",
        bb_.InstantiationOutput(fifo, FifoInstantiation::kPushReadyPortName));
    bb_.OutputPort(name + "_valid", pop);
    XLS_ASSERT_OK_AND_ASSIGN(
        BlockInstantiation * inst,
        bb_.block()->AddBlockInstantiation(name, consumer));
    bb_.InstantiationInput(inst, "word", data);
    bb_.InstantiationInput(inst, "en", name == "unrelated" ? ready_ : pop);
    bb_.InstantiationInput(inst, "accept", ready_);
    bb_.InstantiationInput(inst, "clear", rst);
    for (const std::string port : {"sample", "live", "flag", "gated"}) {
      bb_.OutputPort(name + "_" + port, bb_.InstantiationOutput(inst, port));
    }
    if (name == "tapped") {
      bb_.OutputPort("debug", data);
    }
  }
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  XLS_ASSERT_OK(p_->SetTop(block));
  verilog::CodegenOptions options;
  options.SetOpOverride(Op::kGate, verilog::OpOverrideGateAssignment(
                                       "assign {output} = {input}"));
  EXPECT_THAT(Run(options), IsOkAndHolds(false));
  ExpectReset(block, a, true);
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, c, true);
  ExpectReset(block, valid, true);
  XLS_EXPECT_OK(VerifyBlock(block));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, ImplicitStageControlsAreObserved) {
  ScheduledBlockBuilder sb("scheduled", p_.get());
  sb.AddClockPort("clk");
  BValue rst = sb.ResetPort("rst", {});
  BValue load = sb.InputPort("load", p_->GetBitsType(1));
  BValue one = sb.Literal(UBits(1, 1));
  BValue valid = sb.InsertRegister("valid", load, rst, invalid_);
  BValue flag = sb.InsertRegister("flag", sb.Not(load), rst, invalid_);
  sb.StartStage(one, one);
  BValue gated = sb.Gate(valid, flag);
  // The normal fanout is gated, but this use has no operand edge.
  sb.EndStage(one, one, flag);
  sb.OutputPort("out", gated);
  XLS_ASSERT_OK_AND_ASSIGN(ScheduledBlock * block, sb.Build());
  ASSERT_TRUE(block->HasImplicitUse(flag.node()));
  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, flag, true);
}

TEST_F(RegisterResetRemovalPassTest, CheckEveryInstanceOfAStreamingProducer) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("valid_reg", push_, rst, invalid_);
  BValue data = bb_.InsertRegister("payload", data_, rst, zero_, push_);
  BValue debug = bb_.InsertRegister("debug", data_, rst, zero_, push_);
  BValue crossed = bb_.InsertRegister("crossed", data_, rst, zero_, push_);
  BValue forwarded = bb_.InsertRegister("forwarded", data_, rst, zero_, push_);
  bb_.OutputPort("valid", valid);
  bb_.OutputPort("word", data);
  bb_.OutputPort("tap", debug);
  bb_.OutputPort("other", crossed);
  bb_.OutputPort("relay", forwarded);
  XLS_ASSERT_OK_AND_ASSIGN(Block * child, bb_.Build());
  // The second instance is behind another wrapper. A debug tap or
  // mismatched qualifier there must still protect the child register.
  BlockBuilder wrap("wrapper", p_.get());
  wrap.AddClockPort("clk");
  XLS_ASSERT_OK_AND_ASSIGN(BlockInstantiation * inner,
                           wrap.block()->AddBlockInstantiation("inner", child));
  wrap.InstantiationInput(inner, "rst", wrap.ResetPort("rst", {}));
  for (const std::string name : {"ready", "data", "push"}) {
    wrap.InstantiationInput(
        inner, name,
        wrap.InputPort(name, p_->GetBitsType(name == "data" ? 8 : 1)));
  }
  for (const std::string name : {"valid", "word", "tap", "other", "relay"}) {
    wrap.OutputPort(name, wrap.InstantiationOutput(inner, name));
  }
  XLS_ASSERT_OK_AND_ASSIGN(Block * wrapper, wrap.Build());
  for (Block* block : {child, wrapper}) {
    for (const std::string name : {"word", "tap", "other", "relay"}) {
      XLS_ASSERT_OK(block->AddChannelPortMetadata(ChannelPortMetadata{
          .channel_name = name,
          .type = p_->GetBitsType(8),
          .direction = ChannelDirection::kSend,
          .channel_kind = ChannelKind::kStreaming,
          .flop_kind = FlopKind::kFlop,
          .data_port = name,
          .valid_port = "valid",
          .ready_port = "ready",
      }));
    }
  }

  BlockBuilder top("parent", p_.get());
  top.AddClockPort("clk");
  BValue reset = top.ResetPort("rst", {});
  BValue ready = top.InputPort("ready", p_->GetBitsType(1));
  BValue first_valid;
  for (bool first : {true, false}) {
    std::string prefix = first ? "first_" : "second_";
    XLS_ASSERT_OK_AND_ASSIGN(BlockInstantiation * inst,
                             top.block()->AddBlockInstantiation(
                                 prefix + "producer", first ? child : wrapper));
    top.InstantiationInput(inst, "rst", reset);
    top.InstantiationInput(inst, "ready", ready);
    top.InstantiationInput(inst, "data",
                           top.InputPort(prefix + "data", p_->GetBitsType(8)));
    top.InstantiationInput(inst, "push",
                           top.InputPort(prefix + "push", p_->GetBitsType(1)));
    BValue v = top.InstantiationOutput(inst, "valid");
    if (first) {
      first_valid = v;
    }
    top.OutputPort(prefix + "valid", v);
    for (const std::string name : {"word", "tap", "other", "relay"}) {
      BValue payload = top.InstantiationOutput(inst, name);
      if (name == "word" || name == "relay") {
        // The FIFO and the external port must both use this producer's
        // valid signal. The second relay is paired with the wrong one.
        top.OutputPort(prefix + name, payload);
      }
      XLS_ASSERT_OK_AND_ASSIGN(FifoInstantiation * fifo,
                               top.block()->AddFifoInstantiation(
                                   prefix + name,
                                   FifoConfig(/*depth=*/2, /*bypass=*/false,
                                              /*register_push_outputs=*/false,
                                              /*register_pop_outputs=*/false),
                                   p_->GetBitsType(8)));
      top.InstantiationInput(fifo, FifoInstantiation::kResetPortName, reset);
      top.InstantiationInput(fifo, FifoInstantiation::kPushDataPortName,
                             payload);
      // One FIFO has the correct port name but the wrong producer instance.
      top.InstantiationInput(fifo, FifoInstantiation::kPushValidPortName,
                             name == "other" ? first_valid : v);
      top.InstantiationInput(fifo, FifoInstantiation::kPopReadyPortName, ready);
      top.InstantiationOutput(fifo, FifoInstantiation::kPushReadyPortName);
      top.InstantiationOutput(fifo, FifoInstantiation::kPopValidPortName);
      top.OutputPort(
          prefix + name + "_pop",
          top.InstantiationOutput(fifo, FifoInstantiation::kPopDataPortName));
      if (!first && name == "tap") {
        top.OutputPort("debug", payload);
      }
    }
  }
  XLS_ASSERT_OK_AND_ASSIGN(Block * parent, top.Build());
  XLS_ASSERT_OK(p_->SetTop(parent));
  for (const std::string prefix : {"first_", "second_"}) {
    for (const std::string name : {"word", "relay"}) {
      XLS_ASSERT_OK(parent->AddChannelPortMetadata(ChannelPortMetadata{
          .channel_name = prefix + name,
          .type = p_->GetBitsType(8),
          .direction = ChannelDirection::kSend,
          .channel_kind = ChannelKind::kStreaming,
          .flop_kind = FlopKind::kFlop,
          .data_port = prefix + name,
          .valid_port = name == "word" ? prefix + "valid" : "first_valid",
          .ready_port = "ready",
      }));
    }
  }
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(child, data, false);
  ExpectReset(child, debug, true);
  ExpectReset(child, crossed, true);
  ExpectReset(child, forwarded, true);
  ExpectReset(child, valid, true);
  XLS_EXPECT_OK(VerifyBlock(parent));
  XLS_EXPECT_OK(VerifyBlock(wrapper));
  XLS_EXPECT_OK(VerifyBlock(child));
}

TEST_F(RegisterResetRemovalPassTest, PreferAnAlwaysObservedGuard) {
  BValue rst = bb_.ResetPort("rst", {});
  // Build the payload bit first so it has a lower ID than the valid bit.
  BValue enabled = bb_.InsertRegister("enabled", ready_, rst, invalid_, push_);
  BValue data = bb_.InsertRegister("word", data_, rst, zero_, push_);
  BValue valid = bb_.InsertRegister("valid", push_, rst, invalid_);
  bb_.OutputPort("out", bb_.Gate(valid, bb_.Gate(enabled, data)));
  bb_.OutputPort("has_item", valid);
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());
  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, data, false);
  ExpectReset(block, enabled, false);
  ExpectReset(block, valid, true);
  EXPECT_THAT(Run(), IsOkAndHolds(false));
}

TEST_F(RegisterResetRemovalPassTest, ControlSideEffectsAndFeedbackAreUses) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("v", push_, rst, invalid_);
  BValue payload = bb_.InsertRegister("payload", data_, rst, zero_, push_);
  BValue control = bb_.InsertRegister("control", ready_, rst, invalid_, push_);
  BValue checked = bb_.InsertRegister("checked", data_, rst, zero_, push_);
  BValue captured =
      bb_.InsertRegister("captured", control, rst, invalid_, control);
  bb_.OutputPort("capture", captured);
  bb_.Assert(bb_.AfterAll({}), bb_.OrReduce(checked), "nonzero");
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * reg,
      bb_.block()->AddRegister("acc", p_->GetBitsType(8), zero_));
  BValue acc = bb_.RegisterRead(reg);
  bb_.RegisterWrite(reg, bb_.Add(acc, data_), push_, rst);
  bb_.OutputPort("out",
                 bb_.Gate(valid, bb_.Tuple({payload, control, checked, acc})));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, payload, false);
  ExpectReset(block, control, true);
  ExpectReset(block, checked, true);
  ExpectReset(block, acc, true);
}

TEST_F(RegisterResetRemovalPassTest, MultipleWritesAndDuplicatedSelectArms) {
  BValue rst = bb_.ResetPort("rst", {});
  BValue valid = bb_.InsertRegister("v", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  BValue b = bb_.InsertRegister("b", data_, rst, zero_, push_);
  XLS_ASSERT_OK_AND_ASSIGN(
      Register * reg,
      bb_.block()->AddRegister("multi", p_->GetBitsType(8), zero_));
  bb_.RegisterWrite(reg, data_, ready_, rst);
  bb_.RegisterWrite(reg, bb_.Negate(data_), bb_.Not(ready_), rst);
  BValue multi = bb_.RegisterRead(reg);
  bb_.OutputPort("out", bb_.Select(bb_.Not(valid), data_, bb_.Add(a, multi)));
  bb_.OutputPort("both", bb_.Select(valid, b, b));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(true));
  ExpectReset(block, a, false);
  ExpectReset(block, b, true);
  ExpectReset(block, multi, true);
}

TEST_F(RegisterResetRemovalPassTest, AsynchronousResetIsPreserved) {
  BValue rst =
      bb_.ResetPort("rst", {.asynchronous = true, .active_low = false});
  BValue valid = bb_.InsertRegister("v", push_, rst, invalid_);
  BValue a = bb_.InsertRegister("a", data_, rst, zero_, push_);
  bb_.OutputPort("out", bb_.Gate(valid, a));
  XLS_ASSERT_OK_AND_ASSIGN(Block * block, bb_.Build());

  EXPECT_THAT(Run(), IsOkAndHolds(false));
  ExpectReset(block, a, true);
  ExpectReset(block, valid, true);
}

}  // namespace
}  // namespace xls::codegen
