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

#ifndef XLS_PASSES_SELECT_TO_BITWISE_OPS_PASS_H_
#define XLS_PASSES_SELECT_TO_BITWISE_OPS_PASS_H_

#include <string_view>

#include "absl/status/statusor.h"
#include "xls/ir/function_base.h"
#include "xls/passes/optimization_pass.h"
#include "xls/passes/pass_base.h"

namespace xls {

// Rewrites bit-vector selects as bitwise operations when `SplitsEnabled` is
// true (optimization level 3 or higher). For binary `sel` and `priority_sel`
// nodes, the pass tries the XOR rewrite first. In the examples below,
// `sign_ext` replicates a predicate across the result width.
//
// **Constant XOR differences**
//
// If the two arms differ by a known XOR constant `c`, the pass can toggle just
// those bits. For example, a step of an unrolled CRC can select between `x` and
// `x ^ c`.
//
// ```text
// p ? (x ^ c) : x    ->    x ^ (sign_ext(p) & c)
// ```
//
// A bounded, memoized walk can also prove a constant difference across matching
// pieces of concatenations produced by `concat_simp`. The pass complements the
// predicate when the XOR is on the false arm and omits the AND when every bit
// of `c` is set.
//
// **Zero tests**
//
// When `x` is zero, every slice of `x` is zero too. The nonzero arm can
// therefore contribute those bits unconditionally. Only the fallback needs a
// mask in the first example. In the second, the unrelated bit `t` still needs
// the nonzero predicate `p`.
//
// ```text
// p = (x != 0)
// m = y & sign_ext(!p)
// p ? x           : y    ->    x | m
// p ? {t, x[6:0]} : y    ->    {t & p, x[6:0]} | m
// ```
//
// The pass recognizes comparisons with zero and `or_reduce` in either polarity.
// Slicing, shifting, reversing, and extending a zero word all produce zero. If
// the tested word is a concatenation, each operand is zero when the word is
// zero. The pass uses these facts on the whole nonzero arm or on individual
// pieces of a concatenation. Selects that use the same IR nodes for the tested
// word and fallback share `m`.
//
// A wider indexed `sel` also matches if every nonzero case, including any
// default, returns the index itself. The zero-test rewrite skips scheduled IR
// because new nodes would need stage assignments.
//
// The default pipeline runs this pass after fixed-point simplification. This
// keeps the XOR rewrite from interacting repeatedly with `concat_simp` and lets
// conditional specialization use the select predicate first. For example, in
// `x != 0 ? x : x + y`, it can simplify the fallback to `y`. Custom pipelines
// should simplify and specialize selects first. Otherwise, lowering just one of
// two overlapping selects can lose shared logic.
class SelectToBitwiseOpsPass : public OptimizationFunctionBasePass {
 public:
  static constexpr std::string_view kName = "select_to_bitwise_ops";
  SelectToBitwiseOpsPass()
      : OptimizationFunctionBasePass(kName, "Select to Bitwise Ops") {}
  ~SelectToBitwiseOpsPass() override = default;

 protected:
  absl::StatusOr<bool> RunOnFunctionBaseInternal(
      FunctionBase* f, const OptimizationPassOptions& options,
      PassResults* results, OptimizationContext& context) const override;
};

}  // namespace xls

#endif  // XLS_PASSES_SELECT_TO_BITWISE_OPS_PASS_H_
