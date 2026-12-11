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

#ifndef XLS_CODEGEN_V_1_5_REGISTER_RESET_ANALYSIS_H_
#define XLS_CODEGEN_V_1_5_REGISTER_RESET_ANALYSIS_H_

#include <string_view>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "xls/codegen/codegen_options.h"
#include "xls/ir/block.h"
#include "xls/ir/node.h"
#include "xls/ir/nodes.h"
#include "xls/ir/package.h"
#include "xls/passes/optimization_pass.h"

// Private to RegisterResetRemovalPass.
namespace xls::codegen::reset_removal {

// A necessary condition for every use of a value in one clock cycle.
struct Guard {
  Node* node;
  bool high;
};

struct GuardedWrite {
  RegisterWrite* write;
  std::vector<Guard> guards;
};

// Only single writers with synchronous reset are candidates. An unguarded
// read is observable and belongs in neither list.
struct BlockUses {
  Block* block;
  std::vector<RegisterWrite*> unused;
  std::vector<GuardedWrite> guarded;
};

// Follow all uses back to their register reads, checking interface
// contracts at every instantiation.
absl::StatusOr<std::vector<BlockUses>> FindRegisterUses(
    Package* package, const verilog::CodegenOptions& options,
    OptimizationContext& context);

// Each entry names the write to change and the reason for the diagnostic.
// Register names remain valid until after the plan is applied.
using RemovalPlan =
    absl::btree_map<RegisterWrite*, std::string_view, Node::NodeIdLessThan>;

// Extend the plan for payloads that may load several cycles before a use.
// Treat previously planned removals as unreset in the transition model.
absl::Status FindPreloadedResets(const BlockUses& uses,
                                 OptimizationContext& context,
                                 RemovalPlan& plan);

}  // namespace xls::codegen::reset_removal

#endif  // XLS_CODEGEN_V_1_5_REGISTER_RESET_ANALYSIS_H_
