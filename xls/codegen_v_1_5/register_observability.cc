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

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/casts.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/types/span.h"
#include "xls/codegen/codegen_options.h"
#include "xls/codegen/module_signature.pb.h"
#include "xls/codegen_v_1_5/register_reset_analysis.h"
#include "xls/common/status/status_macros.h"
#include "xls/ir/block.h"
#include "xls/ir/call_graph.h"
#include "xls/ir/channel.h"
#include "xls/ir/function_base.h"
#include "xls/ir/instantiation.h"
#include "xls/ir/node.h"
#include "xls/ir/node_util.h"
#include "xls/ir/nodes.h"
#include "xls/ir/op.h"
#include "xls/ir/package.h"
#include "xls/ir/register.h"
#include "xls/ir/type.h"
#include "xls/passes/optimization_pass.h"

namespace xls::codegen::reset_removal {
namespace {

// No entry means no path to an observation. An empty set means a path
// without a known guard. Each guard in a nonempty set is necessary on
// every path. Keep node ID order so valid-bit choices are reproducible.
struct GuardLess {
  bool operator()(Guard a, Guard b) const {
    return a.node == b.node ? a.high < b.high : a.node->id() < b.node->id();
  }
};
using Guards = absl::btree_set<Guard, GuardLess>;
using GuardMap = absl::flat_hash_map<Node*, Guards>;

void Intersect(Guards& common, const Guards& other) {
  absl::erase_if(common, [&](Guard guard) { return !other.contains(guard); });
}

// Keep a decoded control state or bank-valid predicate intact. For
// example, or_reduce(valid & read_pointer) does not imply any one valid
// bit. The temporal proof checks the whole predicate for reachability.
bool IsStatePredicate(Guard guard) {
  Node* node = guard.node;
  // A FIFO may select its stored data only if it isn't empty, where
  // empty = (read_pointer == write_pointer) && !full. A false AND
  // (or true OR) does not imply a particular value of either operand.
  // Preserve the joint condition for projection onto control state.
  if (node->op() == Op::kAnd) {
    return !guard.high;
  }
  if (node->op() == Op::kOr) {
    return guard.high && node->operand_count() == 2;
  }
  if (node->OpIn({Op::kRegisterRead, Op::kOrReduce})) {
    return true;
  }
  if (!node->OpIn({Op::kEq, Op::kNe})) {
    return false;
  }
  Node* lhs = node->operand(0);
  Node* rhs = node->operand(1);
  return (lhs->Is<RegisterRead>() && rhs->Is<Literal>()) ||
         (rhs->Is<RegisterRead>() && lhs->Is<Literal>());
}

// Collect necessary conditions, e.g. a write gated by valid && ready requires
// valid. Stop at register reads. Implications across clock edges are proved
// separately. Unsupported predicates contribute no guards.
Guards RequiredGuards(Node* condition, bool value = true,
                      bool expand_disjunctions = true) {
  if (!IsSingleBitType(condition)) {
    return {};
  }
  Guards result;
  std::vector<std::pair<Node*, bool>> worklist = {{condition, value}};
  absl::flat_hash_set<std::pair<Node*, bool>> seen;
  while (!worklist.empty()) {
    auto [node, high] = worklist.back();
    worklist.pop_back();
    if (!seen.emplace(node, high).second) {
      continue;
    }
    if (IsStatePredicate({node, high}) ||
        (high && node->OpIn({Op::kInputPort, Op::kInstantiationOutput}))) {
      result.insert({node, high});
    }
    if (high && node->op() == Op::kOr) {
      // Alternative next-state writes often have a shared stage-valid
      // predicate. Intersect their requirements. Only split once to avoid
      // expanding a DAG of alternating ANDs and ORs into paths.
      if (expand_disjunctions && node->operand_count() > 0) {
        Guards common = RequiredGuards(node->operand(0), true, false);
        for (Node* operand : node->operands().subspan(1)) {
          if (common.empty()) {
            break;
          }
          Intersect(common, RequiredGuards(operand, true, false));
        }
        result.merge(common);
      }
    } else if (node->op() == Op::kNot) {
      worklist.emplace_back(node->operand(0), !high);
    } else if (node->op() == Op::kIdentity ||
               (high && node->op() == Op::kAnd) ||
               (!high && node->op() == Op::kOr)) {
      for (Node* operand : node->operands()) {
        worklist.emplace_back(operand, high);
      }
    }
  }
  return result;
}

// Intersect at fanout. A single unguarded use, including a second occurrence
// of the same node in another operand position, rules out every guard.
void RecordUse(GuardMap& guards, Node* node, const Guards& required) {
  auto [it, inserted] = guards.try_emplace(node, required);
  if (!inserted) {
    Intersect(it->second, required);
  }
}

// Predicated receives can use different negations of the same selector.
// Double negations need not have been simplified when this pass runs.
std::pair<Node*, bool> NormalizePredicate(Node* node, bool value) {
  while (node->op() == Op::kNot || node->op() == Op::kIdentity) {
    if (node->op() == Op::kNot) {
      value = !value;
    }
    node = node->operand(0);
  }
  return {node, value};
}

// An AND operand can be masked by a valid input or by (valid || hold).
// In the latter case selecting the input instead of held state rules out
// hold. Require one port and one register so a change to the input data
// cannot also change the selection. Do not propagate arbitrary expressions
// that may themselves depend on the data being masked.
bool CanMaskOperand(Node* predicate) {
  if (predicate->op() != Op::kOr) {
    return predicate->OpIn(
        {Op::kRegisterRead, Op::kInputPort, Op::kInstantiationOutput});
  }
  Node* a = NormalizePredicate(predicate->operand(0), true).first;
  Node* b = NormalizePredicate(predicate->operand(1), true).first;
  if (a->Is<RegisterRead>()) {
    std::swap(a, b);
  }
  return a->OpIn({Op::kInputPort, Op::kInstantiationOutput}) &&
         b->Is<RegisterRead>();
}

void RecordConditionalUse(GuardMap& guards, Node* node, Guards required,
                          Node* condition, bool value) {
  // A skid buffer sends (skid_valid ? skid : data) when either slot is
  // valid. Taking the false arm rules out skid_valid, so data is visible
  // only when its own valid bit is high.
  // Similarly, selecting the true arm rules out !selector in
  // (input_valid || !selector). Only resolve a provably false disjunct.
  const auto selected = NormalizePredicate(condition, value);
  Guards implied;
  for (auto [predicate, high] : required) {
    if (!high || predicate->op() != Op::kOr) {
      continue;
    }
    for (int64_t i = 0; i < 2; ++i) {
      if (NormalizePredicate(predicate->operand(i), false) == selected) {
        implied.merge(RequiredGuards(predicate->operand(1 - i)));
      }
    }
  }
  required.merge(implied);
  required.merge(RequiredGuards(condition, value));
  RecordUse(guards, node, required);
}

// In a one-hot or priority select, case i can affect the result only when
// selector bit i is high. Concat lists the most significant bits first.
void RecordSelectedCases(GuardMap& guards, const GenericSelect& select,
                         const Guards& required) {
  Node* selector = select.selector();
  RecordUse(guards, selector, required);
  if (select.default_value().has_value()) {
    RecordUse(guards, *select.default_value(), required);
  }
  absl::Span<Node* const> parts(&selector, 1);
  if (selector->Is<Concat>()) {
    parts = selector->operands();
  }
  int64_t first = select.cases().size();
  for (Node* part : parts) {
    int64_t width = part->BitCountOrDie();
    first -= width;
    if (width == 1) {
      RecordConditionalUse(guards, select.cases()[first], required, part, true);
    } else {
      for (Node* arm : select.cases().subspan(first, width)) {
        RecordUse(guards, arm, required);
      }
    }
  }
}

// Data masked by sign_ext(valid) and assertions of the form !valid ||
// check || rst are common. Bound the pairwise work on wide reductions.
void RecordMaskedOperands(GuardMap& guards, Node* node, const Guards& required,
                          bool is_and) {
  std::vector<Guards> masks;
  for (Node* operand : node->operands()) {
    Node* condition =
        operand->op() == Op::kSignExt ? operand->operand(0) : operand;
    Guards& mask = masks.emplace_back(RequiredGuards(condition, is_and));
    absl::erase_if(mask,
                   [](Guard guard) { return !CanMaskOperand(guard.node); });
  }
  for (int64_t i = 0; i < node->operand_count(); ++i) {
    Guards use = required;
    for (int64_t j = 0; j < node->operand_count(); ++j) {
      if (i != j) {
        use.insert(masks[j].begin(), masks[j].end());
      }
    }
    RecordUse(guards, node->operand(i), use);
  }
}

// Propagate a known use to operands of a combinational node.
absl::Status RecordOperands(GuardMap& guards, Node* node,
                            const Guards& required) {
  if (node->Is<Gate>()) {
    Gate* gate = node->As<Gate>();
    RecordUse(guards, gate->condition(), required);
    if (gate->gate_type() == GateType::kZeroGate) {
      RecordConditionalUse(guards, gate->data(), required, gate->condition(),
                           true);
    } else {
      RecordUse(guards, gate->data(), required);
    }
    return absl::OkStatus();
  }
  XLS_ASSIGN_OR_RETURN(auto mux, MatchBinarySelectLike(node));
  if (mux.has_value()) {
    RecordUse(guards, mux->selector, required);
    RecordConditionalUse(guards, mux->on_true, required, mux->selector, true);
    RecordConditionalUse(guards, mux->on_false, required, mux->selector, false);
    return absl::OkStatus();
  }
  if (node->OpIn({Op::kOneHotSel, Op::kPrioritySel})) {
    XLS_ASSIGN_OR_RETURN(GenericSelect select, GenericSelect::From(node));
    RecordSelectedCases(guards, select, required);
    return absl::OkStatus();
  }
  const bool is_and = node->OpIn({Op::kAnd, Op::kNand});
  const bool is_or = node->OpIn({Op::kOr, Op::kNor});
  constexpr int64_t kMaxMaskOperands = 16;
  if ((is_and || is_or) && node->operand_count() <= kMaxMaskOperands) {
    RecordMaskedOperands(guards, node, required, is_and);
  } else {
    for (Node* operand : node->operands()) {
      RecordUse(guards, operand, required);
    }
  }
  return absl::OkStatus();
}

// A configured gate or multiplier can observe its arguments even with no
// result users. Observable gates always emit wires, ignoring overrides.
bool HasObservableOverride(Node* node, const verilog::CodegenOptions& options) {
  return (node->OpIn({Op::kSMulp, Op::kUMulp}) ||
          (node->Is<Gate>() &&
           node->As<Gate>()->gate_type() == GateType::kZeroGate)) &&
         options.GetOpOverride(node->op()).has_value();
}

absl::StatusOr<GuardMap> ComputeGuards(Block* block, GuardMap guards,
                                       const verilog::CodegenOptions& options,
                                       OptimizationContext& context) {
  XLS_ASSIGN_OR_RETURN(std::vector<Node*> order,
                       context.ReverseTopoSort(block));
  guards.reserve(order.size());
  for (Node* node : order) {
    // A scheduled block can reference control signals outside the use graph.
    if (block->HasImplicitUse(node)) {
      RecordUse(guards, node, {});
    }
    if (node->operand_count() == 0) {
      continue;
    }
    // A token extracted from a (token, data) tuple orders side effects but
    // cannot observe any of the data bits. Keep the token path intact.
    if (node->Is<TupleIndex>() && node->GetType()->GetFlatBitCount() == 0) {
      continue;
    }
    // Writes terminate the combinational dataflow. Their data matters on
    // enabled cycles. Reset and enable themselves are always observed.
    if (node->Is<RegisterWrite>()) {
      RegisterWrite* write = node->As<RegisterWrite>();
      Guards required;
      if (write->load_enable().has_value()) {
        RecordUse(guards, *write->load_enable(), {});
        required = RequiredGuards(*write->load_enable());
      }
      if (write->reset().has_value()) {
        RecordUse(guards, *write->reset(), {});
      }
      RecordUse(guards, write->data(), required);
      continue;
    }
    if (node->Is<Trace>()) {
      Trace* trace = node->As<Trace>();
      RecordUse(guards, trace->token(), {});
      RecordUse(guards, trace->condition(), {});
      Guards enabled = RequiredGuards(trace->condition());
      for (Node* arg : trace->args()) {
        RecordUse(guards, arg, enabled);
      }
      continue;
    }
    // Effects are roots even if their result is dead. Outputs and
    // instance inputs may have a contract supplied by the caller.
    if (HasObservableOverride(node, options) || node->Is<Invoke>() ||
        (OpIsSideEffecting(node->op()) &&
         !node->OpIn({Op::kGate, Op::kOutputPort, Op::kInstantiationInput}))) {
      for (Node* operand : node->operands()) {
        RecordUse(guards, operand, {});
      }
      continue;
    }
    auto it = guards.find(node);
    if (it == guards.end() &&
        !node->OpIn({Op::kOutputPort, Op::kInstantiationInput})) {
      continue;  // Pure, with no path to an observation.
    }
    // Copy out the condition before recording operands can rehash the map.
    Guards required = it == guards.end() ? Guards{} : std::move(it->second);
    XLS_RETURN_IF_ERROR(RecordOperands(guards, node, required));
  }
  return guards;
}

struct BlockInstance {
  Block* parent;
  BlockInstantiation* instance;
};

// A channel declaration alone does not constrain the wiring in a parent.
// Check every instance, including every fanout of its data output, before
// using the streaming contract across a module boundary.
bool OnlyUsedWhenValid(absl::Span<const BlockInstance> instances,
                       std::string_view data_name, std::string_view valid_name,
                       const GuardMap& parent_ports) {
  for (auto [parent, instance] : instances) {
    auto data = parent->GetInstantiationOutput(instance, data_name);
    auto valid = parent->GetInstantiationOutput(instance, valid_name);
    if (!data.ok() || !valid.ok() || (*data)->users().empty() ||
        parent->HasImplicitUse(*data)) {
      return false;
    }
    for (Node* user : (*data)->users()) {
      auto it = parent_ports.find(user);
      if (it == parent_ports.end() || !it->second.contains({*valid, true}) ||
          parent->HasImplicitUse(user)) {
        return false;
      }
    }
  }
  return !instances.empty();
}

// A qualified output is safe to ignore while invalid only when every
// consumer honors the same contract. Track these facts separately from
// the local combinational walk, in parent-before-child order.
class PortAnalysis {
 public:
  PortAnalysis(const verilog::CodegenOptions& options,
               OptimizationContext& context)
      : options_(options), context_(context) {}

  absl::StatusOr<GuardMap> Analyze(Block* block) {
    GuardMap ports;
    const bool is_top = block->package()->IsTop(block);
    if (is_top || !instances_[block].empty()) {
      XLS_RETURN_IF_ERROR(RecordOutputs(block, is_top, ports));
    }
    for (Instantiation* inst : block->GetInstantiations()) {
      if (inst->kind() == InstantiationKind::kBlock) {
        auto* instance = absl::down_cast<BlockInstantiation*>(inst);
        instances_[instance->instantiated_block()].push_back({block, instance});
      } else if (inst->kind() == InstantiationKind::kFifo) {
        XLS_RETURN_IF_ERROR(RecordFifoUse(
            block, absl::down_cast<FifoInstantiation*>(inst), ports));
      }
    }
    parent_ports_.insert(ports.begin(), ports.end());
    return ports;
  }

 private:
  absl::Status RecordFunctionResult(Block* block, GuardMap& guards) const {
    // The function result is the one output qualified by --output_valid_signal.
    // For a standalone block the caller can explicitly supply the same
    // contract.
    bool function_interface = block->GetChannelPortMetadata().empty();
    if (block->IsScheduled()) {
      FunctionBase* source = absl::down_cast<ScheduledBlock*>(block)->source();
      function_interface = source != nullptr && source->IsFunction();
    }
    if (!function_interface) {
      return absl::OkStatus();
    }
    std::string_view data_name = options_.output_port_name();
    std::string_view valid_name;
    auto valid = options_.valid_control();
    if (valid.has_value()) {
      valid_name = valid->output_name();
    } else if (block->GetSignature().has_value()) {
      // Re-reading a generated block can recover the contract from its
      // signature. Avoid guessing which output is the result if ambiguous.
      const auto& signature = *block->GetSignature();
      valid_name =
          signature.pipeline().pipeline_control().valid().output_name();
      data_name = {};
      for (const auto& port : signature.data_ports()) {
        if (port.direction() == verilog::PORT_DIRECTION_OUTPUT) {
          if (!data_name.empty()) {
            return absl::OkStatus();
          }
          data_name = port.name();
        }
      }
    }
    // Signatures can retain zero-width results after their ports have
    // been elided. Only apply the contract when both ports still exist.
    if (block->HasOutputPort(data_name) && block->HasOutputPort(valid_name)) {
      XLS_ASSIGN_OR_RETURN(OutputPort * data, block->GetOutputPort(data_name));
      XLS_ASSIGN_OR_RETURN(OutputPort * valid_port,
                           block->GetOutputPort(valid_name));
      RecordUse(guards, valid_port, {});
      RecordUse(guards, data, RequiredGuards(valid_port->output_source()));
    }
    return absl::OkStatus();
  }

  absl::Status RecordOutputs(Block* block, bool is_top, GuardMap& guards) {
    const auto& instances = instances_[block];
    // MergePorts can share a port across roles. The idle indication, like
    // ready and valid below, is observable even if it also carries data.
    if (options_.add_idle_output() && block->HasOutputPort("idle")) {
      XLS_ASSIGN_OR_RETURN(OutputPort * idle, block->GetOutputPort("idle"));
      RecordUse(guards, idle, {});
    }
    if (is_top) {
      XLS_RETURN_IF_ERROR(RecordFunctionResult(block, guards));
    }
    for (const auto& [key, channel] : block->GetChannelPortMetadata()) {
      // Handshake outputs are always visible, including when a port is shared.
      const bool sending = channel.direction == ChannelDirection::kSend;
      const auto& control = sending ? channel.valid_port : channel.ready_port;
      Guards required;
      if (control.has_value()) {
        XLS_ASSIGN_OR_RETURN(OutputPort * port, block->GetOutputPort(*control));
        RecordUse(guards, port, {});
        if (sending && channel.channel_kind == ChannelKind::kStreaming &&
            channel.data_port.has_value() &&
            (is_top || OnlyUsedWhenValid(instances, *channel.data_port,
                                         *control, parent_ports_))) {
          required = RequiredGuards(port->output_source());
        }
      }
      if (!sending || !channel.data_port.has_value()) {
        continue;
      }
      XLS_ASSIGN_OR_RETURN(OutputPort * data,
                           block->GetOutputPort(*channel.data_port));
      RecordUse(guards, data, required);
    }
    return absl::OkStatus();
  }

  // A bypassing FIFO can forward push_data while empty even with push_valid
  // low. In that case every use of pop_data must itself require pop_valid.
  // Reuse the intrablock analysis on each receiver, assuming all its output
  // ports and instantiation inputs are observable, so there is no circular
  // dependence on the producer's contract.
  absl::StatusOr<const Guards*> ConsumerUse(Block* block, Node* port) {
    auto [it, inserted] = consumers_.try_emplace(block);
    if (inserted) {
      XLS_ASSIGN_OR_RETURN(it->second,
                           ComputeGuards(block, {}, options_, context_));
      absl::erase_if(it->second, [](const GuardMap::value_type& pair) {
        return !pair.first->OpIn({Op::kInputPort, Op::kInstantiationOutput});
      });
    }
    auto use = it->second.find(port);
    return use == it->second.end() ? nullptr : &use->second;
  }

  absl::StatusOr<bool> PopDataRequiresValid(Block* parent,
                                            FifoInstantiation* fifo) {
    auto data = parent->GetInstantiationOutput(
        fifo, FifoInstantiation::kPopDataPortName);
    auto valid = parent->GetInstantiationOutput(
        fifo, FifoInstantiation::kPopValidPortName);
    if (!data.ok() || !valid.ok() || parent->HasImplicitUse(*data)) {
      return false;
    }
    for (Node* user : (*data)->users()) {
      if (!user->Is<InstantiationInput>()) {
        // Check all local uses together, including any additional fanout.
        XLS_ASSIGN_OR_RETURN(const Guards* required,
                             ConsumerUse(parent, *data));
        return required == nullptr || required->contains({*valid, true});
      }
      auto* input = user->As<InstantiationInput>();
      Instantiation* inst = input->instantiation();
      if (inst->kind() != InstantiationKind::kBlock) {
        return false;
      }
      Block* child =
          absl::down_cast<BlockInstantiation*>(inst)->instantiated_block();
      XLS_ASSIGN_OR_RETURN(InputPort * port,
                           child->GetInputPort(input->port_name()));
      XLS_ASSIGN_OR_RETURN(const Guards* required, ConsumerUse(child, port));
      if (required == nullptr) {
        continue;  // No path to an observation.
      }
      if (std::none_of(required->begin(), required->end(), [&](Guard guard) {
            if (!guard.high || !guard.node->Is<InputPort>()) {
              return false;
            }
            auto pin = parent->GetInstantiationInput(
                inst, guard.node->As<InputPort>()->name());
            return pin.ok() && (*pin)->data() == *valid;
          })) {
        return false;
      }
    }
    return true;
  }

  // Without bypass, only a successful push samples push_data. Custom FIFO
  // implementations are not assumed to implement either contract.
  absl::Status RecordFifoUse(Block* block, FifoInstantiation* fifo,
                             GuardMap& ports) {
    const FifoConfig& config = fifo->fifo_config();
    if ((!options_.fifo_module().empty() &&
         options_.fifo_module() != "xls_fifo_wrapper") ||
        config.fifo_wrapper().has_value()) {
      return absl::OkStatus();
    }
    auto data = block->GetInstantiationInput(
        fifo, FifoInstantiation::kPushDataPortName);
    auto valid = block->GetInstantiationInput(
        fifo, FifoInstantiation::kPushValidPortName);
    if (!data.ok() || !valid.ok()) {
      return absl::OkStatus();
    }
    if (config.bypass() || config.depth() == 0) {
      XLS_ASSIGN_OR_RETURN(bool guarded, PopDataRequiresValid(block, fifo));
      if (!guarded) {
        return absl::OkStatus();
      }
    }
    RecordUse(ports, *data, RequiredGuards((*valid)->data()));
    return absl::OkStatus();
  }

  const verilog::CodegenOptions& options_;
  OptimizationContext& context_;
  absl::flat_hash_map<Block*, std::vector<BlockInstance>> instances_;
  GuardMap parent_ports_;
  // Receiver-side analysis assumes every output is observed. This prevents
  // a producer and a receiver from justifying each other's contracts.
  absl::flat_hash_map<Block*, GuardMap> consumers_;
};

// Distinguish a dead read from a live read with no useful guard. Only
// conditions on register state can prove a load on an earlier clock edge.
absl::StatusOr<BlockUses> ClassifyReads(Block* block, const GuardMap& uses) {
  BlockUses result{.block = block, .unused = {}, .guarded = {}};
  for (Register* reg : block->GetRegisters()) {
    if (!reg->reset_value().has_value()) {
      continue;
    }
    XLS_ASSIGN_OR_RETURN(absl::Span<RegisterWrite* const> writes,
                         block->GetRegisterWrites(reg));
    if (writes.size() != 1 ||
        writes.front()->reset() != block->GetResetPort()) {
      continue;
    }
    XLS_ASSIGN_OR_RETURN(RegisterRead * read, block->GetRegisterRead(reg));
    auto it = uses.find(read);
    if (it == uses.end()) {
      result.unused.push_back(writes.front());
      continue;
    }
    std::vector<Guard> guards;
    for (Guard guard : it->second) {
      if (IsStatePredicate(guard)) {
        guards.push_back(guard);
      }
    }
    if (guards.empty()) {
      continue;
    }
    // Prefer a valid bit whose own reset must stay. Otherwise using a
    // second payload as a guard could needlessly retain its reset.
    std::stable_partition(guards.begin(), guards.end(), [&](Guard guard) {
      auto it = uses.find(guard.node);
      return guard.high && guard.node->Is<RegisterRead>() && it != uses.end() &&
             it->second.empty();
    });
    result.guarded.push_back({writes.front(), std::move(guards)});
  }
  return result;
}

}  // namespace

absl::StatusOr<std::vector<BlockUses>> FindRegisterUses(
    Package* package, const verilog::CodegenOptions& options,
    OptimizationContext& context) {
  // Process every parent before its children. This also handles multiple
  // forwarding wrappers without assuming package declaration order.
  std::vector<FunctionBase*> order = FunctionsInPostOrder(package);
  std::reverse(order.begin(), order.end());
  PortAnalysis ports(options, context);
  std::vector<BlockUses> result;
  for (FunctionBase* fb : order) {
    if (!fb->IsBlock()) {
      continue;
    }
    Block* block = fb->AsBlockOrDie();
    XLS_ASSIGN_OR_RETURN(GuardMap outputs, ports.Analyze(block));
    // Even a block with no local candidates can forward a contract to
    // a child. Only the register proof requires a synchronous reset.
    if (!block->GetResetPort().has_value() ||
        block->GetResetBehavior()->asynchronous) {
      continue;
    }
    XLS_ASSIGN_OR_RETURN(GuardMap uses, ComputeGuards(block, std::move(outputs),
                                                      options, context));
    XLS_ASSIGN_OR_RETURN(BlockUses classified, ClassifyReads(block, uses));
    result.push_back(std::move(classified));
  }
  return result;
}

}  // namespace xls::codegen::reset_removal
