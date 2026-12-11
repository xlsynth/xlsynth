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

#include <cstdint>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "xls/codegen_v_1_5/register_reset_analysis.h"
#include "xls/common/status/status_macros.h"
#include "xls/data_structures/binary_decision_diagram.h"
#include "xls/ir/bits.h"
#include "xls/ir/block.h"
#include "xls/ir/node.h"
#include "xls/ir/nodes.h"
#include "xls/ir/register.h"
#include "xls/ir/type.h"
#include "xls/ir/value.h"
#include "xls/passes/bdd_query_engine.h"
#include "xls/passes/optimization_pass.h"
#include "xls/passes/query_engine.h"

namespace xls::codegen::reset_removal {
namespace {

// A RAM response, for example, may be loaded in one phase and sent in
// another. Work backwards from the send, stopping at any edge that loads
// the response. The old word is safe to forget if reset cannot reach this
// set of states.
class LoadBeforeUse {
 public:
  LoadBeforeUse(Block* block, const BddQueryEngine& engine,
                const RemovalPlan& plan)
      : block_(block),
        engine_(engine),
        bdd_(engine.bdd()),
        plan_(plan),
        reset_(Bit(*block_->GetResetPort())) {
    if (block_->GetResetBehavior()->active_low) {
      reset_ = bdd_.Not(reset_);
    }
  }

  // Track small registers such as stage valids, opcodes and phase counters.
  // The proof treats all other state as fresh input on every clock edge.
  absl::StatusOr<bool> TrackControls(bool input_registers) {
    constexpr int64_t kMaxControlWidth = 8;
    const auto original_size = state_.size();
    for (Register* reg : block_->GetRegisters()) {
      if (!reg->type()->IsBits() ||
          reg->type()->GetFlatBitCount() > kMaxControlWidth) {
        continue;
      }
      XLS_ASSIGN_OR_RETURN(absl::Span<RegisterWrite* const> writes,
                           block_->GetRegisterWrites(reg));
      if (writes.size() != 1 ||
          writes.front()->data()->Is<InputPort>() != input_registers ||
          (writes.front()->reset().has_value() &&
           writes.front()->reset() != block_->GetResetPort())) {
        continue;
      }
      XLS_ASSIGN_OR_RETURN(RegisterRead * read, block_->GetRegisterRead(reg));
      for (int64_t i = 0; i < read->BitCountOrDie(); ++i) {
        BddNodeIndex bit = Bit(read, i);
        if (bit != kUnknown && bdd_.IsVariableBaseNode(bit)) {
          BddVariable var = bdd_.GetNode(bit).variable;
          state_.emplace(var, ControlBit{bit, writes.front(), i});
          VLOG(3) << "Control bit " << block_->name() << " x" << var.value()
                  << " = " << reg->name() << "[" << i << "]";
        }
      }
    }
    return state_.size() != original_size;
  }

  bool Prove(const GuardedWrite& use) const {
    RegisterWrite* payload = use.write;
    BddNodeIndex hold =
        bdd_.And(bdd_.Not(reset_), bdd_.Not(Bit(*payload->load_enable())));

    // Conjoin the guards before projecting away inputs. A slot's mask
    // and mux selection can depend on the same pointer.
    BddNodeIndex observed = bdd_.one();
    for (auto [node, high] : use.guards) {
      BddNodeIndex bit = Bit(node);
      observed = bdd_.And(observed, high ? bit : bdd_.Not(bit));
    }
    BddNodeIndex needed = Rewrite(observed, Mode::kProject, payload);

    // The bound limits proof work. Only closure proves safety, including
    // for stalls longer than the bound.
    constexpr int64_t kMaxIterations = 8;
    for (int64_t i = 0; i < kMaxIterations; ++i) {
      // A reset edge cannot enter a state that needs the old payload.
      BddNodeIndex initial = Rewrite(needed, Mode::kReset, payload);
      if (needed == kUnknown || bdd_.And(reset_, initial) != bdd_.zero()) {
        return false;
      }
      // Only a hold can carry the old payload into the next cycle.
      BddNodeIndex next = Rewrite(needed, Mode::kNext, payload);
      BddNodeIndex previous = bdd_.And(hold, next);
      BddNodeIndex expanded =
          bdd_.Or(needed, Rewrite(previous, Mode::kProject, payload));
      if (expanded == needed) {
        VLOG(3) << "Load before use " << block_->name() << "."
                << payload->GetRegister()->name() << " required in "
                << bdd_.ToStringDnf(needed);
        return true;
      }
      needed = expanded;
    }
    return false;
  }

 private:
  static constexpr BddNodeIndex kUnknown = BinaryDecisionDiagram::kInfeasible;
  enum class Mode { kReset, kNext, kProject };

  struct ControlBit {
    BddNodeIndex read;
    RegisterWrite* write;
    int64_t index;
  };

  BddNodeIndex Bit(Node* node, int64_t index = 0) const {
    return engine_.GetBddNode(TreeBitLocation(node, index)).value_or(kUnknown);
  }

  // An unreset control samples its normal data and enable on a reset edge.
  // This includes controls whose resets we already plan to drop.
  BddNodeIndex Value(ControlBit control, Mode mode) const {
    auto [read, write, index] = control;
    if (mode == Mode::kProject) {
      return read;
    }
    if (mode == Mode::kReset && write->reset().has_value() &&
        !plan_.contains(write)) {
      const auto& reset = write->GetRegister()->reset_value();
      if (!reset.has_value()) {
        return kUnknown;
      }
      return reset->bits().Get(index) ? bdd_.one() : bdd_.zero();
    }
    BddNodeIndex data = Bit(write->data(), index);
    return write->load_enable().has_value()
               ? bdd_.IfThenElse(Bit(*write->load_enable()), data, read)
               : data;
  }

  // Substitute control values, allowing either value of every input,
  // untracked register and the payload itself on each clock edge.
  BddNodeIndex Rewrite(BddNodeIndex root, Mode mode,
                       RegisterWrite* payload) const {
    absl::flat_hash_map<BddNodeIndex, BddNodeIndex> cache;
    return RewriteRec(root, mode, payload, 0, cache);
  }

  BddNodeIndex RewriteRec(
      BddNodeIndex index, Mode mode, RegisterWrite* payload, int64_t depth,
      absl::flat_hash_map<BddNodeIndex, BddNodeIndex>& cache) const {
    if (index == kUnknown || index == bdd_.zero() || index == bdd_.one()) {
      return index;
    }
    if (auto it = cache.find(index); it != cache.end()) {
      return it->second;
    }
    constexpr int64_t kMaxDepth = 256;
    if (depth == kMaxDepth) {
      return kUnknown;
    }
    // Recursion can reallocate the BDD node vector.
    BddNode node = bdd_.GetNode(index);
    BddNodeIndex high = RewriteRec(node.high, mode, payload, depth + 1, cache);
    BddNodeIndex low = RewriteRec(node.low, mode, payload, depth + 1, cache);
    auto it = state_.find(node.variable);
    BddNodeIndex result =
        it == state_.end() || it->second.write == payload
            ? bdd_.Or(high, low)
            : bdd_.IfThenElse(Value(it->second, mode), high, low);
    cache.emplace(index, result);
    return result;
  }

  Block* block_;
  const BddQueryEngine& engine_;
  BinaryDecisionDiagram& bdd_;
  const RemovalPlan& plan_;
  BddNodeIndex reset_;
  absl::flat_hash_map<BddVariable, ControlBit> state_;
};

}  // namespace

absl::Status FindPreloadedResets(const BlockUses& uses,
                                 OptimizationContext& context,
                                 RemovalPlan& plan) {
  // This proof is only for enabled multibit payloads. Keep the one-bit
  // controls that served as valid bits in the pipeline proof.
  std::vector<const GuardedWrite*> candidates;
  for (const GuardedWrite& use : uses.guarded) {
    if (!plan.contains(use.write) && use.write->load_enable().has_value() &&
        use.write->GetRegister()->type()->GetFlatBitCount() > 1) {
      candidates.push_back(&use);
    }
  }
  if (candidates.empty()) {
    return absl::OkStatus();
  }

  // Composing several stages' enables can cost more than a single guard.
  constexpr int64_t kTransitionComplexityLimit = 16384;
  const auto* engine = context.SharedQueryEngine<BddQueryEngine>(
      uses.block, kTransitionComplexityLimit);
  LoadBeforeUse analysis(uses.block, *engine, plan);
  // First abstract registered inputs to avoid expanding unrelated traffic.
  // Retry with their timing if a proof actually needs it.
  for (bool input_registers : {false, true}) {
    XLS_ASSIGN_OR_RETURN(bool added, analysis.TrackControls(input_registers));
    if (!added) {
      continue;
    }
    for (const GuardedWrite* candidate : candidates) {
      if (!plan.contains(candidate->write) && analysis.Prove(*candidate)) {
        plan.emplace(candidate->write, "<preload>");
      }
    }
  }
  return absl::OkStatus();
}

}  // namespace xls::codegen::reset_removal
