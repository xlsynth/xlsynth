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

#include <optional>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "xls/codegen/codegen_options.h"
#include "xls/codegen_v_1_5/block_conversion_pass.h"
#include "xls/codegen_v_1_5/register_reset_analysis.h"
#include "xls/common/status/status_macros.h"
#include "xls/ir/bits.h"
#include "xls/ir/block.h"
#include "xls/ir/nodes.h"
#include "xls/ir/op.h"
#include "xls/ir/package.h"
#include "xls/ir/register.h"
#include "xls/ir/value.h"
#include "xls/passes/bdd_query_engine.h"
#include "xls/passes/optimization_pass.h"
#include "xls/passes/pass_base.h"
#include "xls/passes/query_engine.h"

namespace xls::codegen {
namespace {

using reset_removal::BlockUses;
using reset_removal::GuardedWrite;
using reset_removal::RemovalPlan;

// The shared reset clears valid. Inductively, a high valid implies the
// payload has been written since reset if every 0 -> 1 transition loads it.
// A stalled valid can stay high without reloading an initialized payload.
bool LoadsOnValidRise(RegisterWrite* payload, RegisterRead* guard,
                      RegisterWrite* valid, OptimizationContext& context) {
  if (!payload->load_enable().has_value() ||
      payload->load_enable() == valid->data() ||
      payload->load_enable() == valid->load_enable()) {
    return true;
  }
  Block* block = guard->function_base()->AsBlockOrDie();
  std::vector<std::pair<TreeBitLocation, bool>> conditions = {
      {TreeBitLocation(guard, 0), false},
      {TreeBitLocation(valid->data(), 0), true},
      {TreeBitLocation(*valid->reset(), 0),
       block->GetResetBehavior()->active_low}};
  if (valid->load_enable().has_value()) {
    conditions.emplace_back(TreeBitLocation(*valid->load_enable(), 0), true);
  }
  const QueryEngine* query_engine =
      context.SharedQueryEngine<BddQueryEngine>(block);
  return query_engine->ImpliedNodeValue(conditions, *payload->load_enable()) ==
         UBits(1, 1);
}

// Each guard is required by every use. A single clearing valid bit that
// cannot rise before a load is enough, even when there are other guards.
absl::StatusOr<Register*> FindValidBit(const GuardedWrite& use,
                                       OptimizationContext& context) {
  Register* payload = use.write->GetRegister();
  Block* block = use.write->function_base()->AsBlockOrDie();
  for (auto [node, high] : use.guards) {
    if (!high || !node->Is<RegisterRead>()) {
      continue;
    }
    RegisterRead* read = node->As<RegisterRead>();
    Register* valid = read->GetRegister();
    if (valid == payload || !valid->reset_value().has_value() ||
        !valid->reset_value()->IsAllZeros()) {
      continue;
    }
    XLS_ASSIGN_OR_RETURN(absl::Span<RegisterWrite* const> writes,
                         block->GetRegisterWrites(valid));
    if (writes.size() == 1 &&
        writes.front()->reset() == block->GetResetPort() &&
        LoadsOnValidRise(use.write, read, writes.front(), context)) {
      return valid;
    }
  }
  return nullptr;
}

// A reset is redundant if no use can see its value. Try the common pipeline
// case first. Only the remaining enabled payloads need a multi-cycle proof.
absl::StatusOr<RemovalPlan> PlanRemovals(const BlockUses& uses,
                                         OptimizationContext& context) {
  RemovalPlan plan;
  for (RegisterWrite* write : uses.unused) {
    plan.emplace(write, "<unused>");
  }

  absl::flat_hash_set<Register*> valid_bits;
  for (const GuardedWrite& use : uses.guarded) {
    XLS_ASSIGN_OR_RETURN(Register * valid, FindValidBit(use, context));
    if (valid != nullptr) {
      valid_bits.insert(valid);
      plan.emplace(use.write, valid->name());
    }
  }
  // A valid bit may itself be guarded. Keep its reset if we relied on it.
  absl::erase_if(plan, [&](const RemovalPlan::value_type& entry) {
    return valid_bits.contains(entry.first->GetRegister());
  });
  XLS_RETURN_IF_ERROR(reset_removal::FindPreloadedResets(uses, context, plan));
  return plan;
}

// Custom gate, assertion and multiplier inputs are observed explicitly.
// Other overrides may invalidate the semantics of a control expression.
bool SupportsOverrides(const verilog::CodegenOptions& options) {
  for (Op op : kAllOps) {
    if (op != Op::kGate && op != Op::kAssert && op != Op::kSMulp &&
        op != Op::kUMulp && options.GetOpOverride(op).has_value()) {
      return false;
    }
  }
  return true;
}

}  // namespace

absl::StatusOr<bool> RegisterResetRemovalPass::RunInternal(
    Package* package, const BlockConversionPassOptions& options,
    PassResults* results, BlockConversionContext& context) const {
  const auto& codegen = options.codegen_options;
  if (!codegen.remove_redundant_resets() || !SupportsOverrides(codegen)) {
    return false;
  }

  XLS_ASSIGN_OR_RETURN(
      std::vector<BlockUses> blocks,
      reset_removal::FindRegisterUses(package, codegen, context.opt_context));
  bool changed = false;
  for (const BlockUses& uses : blocks) {
    XLS_ASSIGN_OR_RETURN(RemovalPlan plan,
                         PlanRemovals(uses, context.opt_context));
    for (auto [write, reason] : plan) {
      Register* reg = write->GetRegister();
      VLOG(3) << "Removing reset from " << uses.block->name() << "."
              << reg->name() << " guarded by " << reason;
      XLS_RETURN_IF_ERROR(write->SetReset(std::nullopt));
      XLS_RETURN_IF_ERROR(reg->SetResetValue(std::nullopt));
      changed = true;
    }
  }
  return changed;
}

}  // namespace xls::codegen
