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

#include "xls/passes/select_to_bitwise_ops_pass.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "xls/common/status/status_macros.h"
#include "xls/ir/bits.h"
#include "xls/ir/bits_ops.h"
#include "xls/ir/function_base.h"
#include "xls/ir/node.h"
#include "xls/ir/node_util.h"
#include "xls/ir/nodes.h"
#include "xls/ir/op.h"
#include "xls/ir/type.h"
#include "xls/ir/value.h"
#include "xls/passes/lazy_ternary_query_engine.h"
#include "xls/passes/optimization_pass.h"
#include "xls/passes/pass_base.h"
#include "xls/passes/query_engine.h"
#include "xls/passes/stateless_query_engine.h"
#include "xls/passes/union_query_engine.h"

namespace xls {
namespace {

// Bound recursion even when every pair of nodes is distinct.
constexpr int64_t kMaxXorFoldDepth = 1000;

// Flattens `node` into its non-concat pieces, most-significant first: the same
// order in which `concat` lists its operands and `bits_ops::Concat`
// reassembles them.
void FlattenConcats(Node* node, std::vector<Node*>& pieces) {
  std::vector<Node*> stack;
  stack.push_back(node);
  while (!stack.empty()) {
    Node* current = stack.back();
    stack.pop_back();
    if (current->Is<Concat>()) {
      for (int64_t i = static_cast<int64_t>(current->operands().size()) - 1;
           i >= 0; --i) {
        stack.push_back(current->operand(i));
      }
    } else {
      pieces.push_back(current);
    }
  }
}

// Returns the fully-known constant `a ^ b` when the two equal-width bits-typed
// nodes differ only in bits whose values are known, and std::nullopt otherwise.
//
// The two inputs do not need to literally form `xor(other, c)`: earlier passes
// (most notably `concat_simp`) routinely split a wide xor limb apart, e.g.
//
//   sel(p, [concat(x, c1), concat(xor(x, c2), xor(c1, c3))])
//
// where the individual pieces of one arm are the corresponding pieces of the
// other arm xor'd with known constants. The fold walks the structure of the
// two arms (concatenations, xors against fully-known operands, nots), consults
// the query engine for fully-known pieces, and pieces together the full-width
// difference.
//
// Memoize each pair of nodes so shared subexpressions are folded only once.
std::optional<Bits> TryFoldXorDelta(
    Node* a, Node* b, const QueryEngine& query_engine,
    absl::flat_hash_map<std::pair<Node*, Node*>, std::optional<Bits>>& memo,
    int64_t depth) {
  if (!a->GetType()->IsBits() || !b->GetType()->IsBits() ||
      a->BitCountOrDie() != b->BitCountOrDie()) {
    return std::nullopt;
  }
  if (depth > kMaxXorFoldDepth) {
    return std::nullopt;
  }
  if (auto it = memo.find({a, b}); it != memo.end()) {
    return it->second;
  }

  auto result = [&]() -> std::optional<Bits> {
    // Identical arms fold to zero.
    if (a == b) {
      return Bits(a->BitCountOrDie());
    }
    // Fully-known arms fold to their xor.
    if (query_engine.IsFullyKnown(a) && query_engine.IsFullyKnown(b)) {
      return bits_ops::Xor(*query_engine.KnownValueAsBits(a),
                           *query_engine.KnownValueAsBits(b));
    }
    // `(u ^ c) ^ v == (u ^ v) ^ c`: pull a fully-known operand out of an xor
    // arm and keep folding the remaining operand.
    if (a->op() == Op::kXor && a->operands().size() == 2) {
      for (Node* operand : a->operands()) {
        std::optional<Bits> known = query_engine.KnownValueAsBits(operand);
        if (known.has_value()) {
          Node* rest = a->operand(0) == operand ? a->operand(1) : a->operand(0);
          std::optional<Bits> rest_delta =
              TryFoldXorDelta(rest, b, query_engine, memo, depth + 1);
          if (!rest_delta.has_value()) {
            return std::nullopt;
          }
          return bits_ops::Xor(*rest_delta, *known);
        }
      }
    }
    // Xor is symmetric, so treat `b` the same way.
    if (b->op() == Op::kXor && b->operands().size() == 2) {
      for (Node* operand : b->operands()) {
        std::optional<Bits> known = query_engine.KnownValueAsBits(operand);
        if (known.has_value()) {
          Node* rest = b->operand(0) == operand ? b->operand(1) : b->operand(0);
          std::optional<Bits> rest_delta =
              TryFoldXorDelta(a, rest, query_engine, memo, depth + 1);
          if (!rest_delta.has_value()) {
            return std::nullopt;
          }
          return bits_ops::Xor(*rest_delta, *known);
        }
      }
    }
    // `not` inverts the delta:
    // `(~u) ^ v == ~(u ^ v)` and `(~u) ^ (~v) == u ^ v`.
    if (a->op() == Op::kNot && b->op() == Op::kNot) {
      return TryFoldXorDelta(a->operand(0), b->operand(0), query_engine, memo,
                             depth + 1);
    }
    if (a->op() == Op::kNot && a->operand(0) == b) {
      return Bits::AllOnes(a->BitCountOrDie());
    }
    if (b->op() == Op::kNot && b->operand(0) == a) {
      return Bits::AllOnes(b->BitCountOrDie());
    }
    // Decompose a concatenation on either side piece by piece so that a
    // per-piece xor-with-constant difference is recognized even when the pieces
    // themselves are not fully known. The pieces of both arms must line up
    // one-to-one; otherwise the difference is conservatively deemed too
    // complex.
    if (a->Is<Concat>() || b->Is<Concat>()) {
      std::vector<Node*> pieces_a;
      std::vector<Node*> pieces_b;
      FlattenConcats(a, pieces_a);
      FlattenConcats(b, pieces_b);
      if (pieces_a.size() != pieces_b.size()) {
        return std::nullopt;
      }
      std::vector<Bits> deltas;
      deltas.reserve(pieces_a.size());
      for (int64_t i = 0; i < static_cast<int64_t>(pieces_a.size()); ++i) {
        std::optional<Bits> piece_delta = TryFoldXorDelta(
            pieces_a[i], pieces_b[i], query_engine, memo, depth + 1);
        if (!piece_delta.has_value()) {
          return std::nullopt;
        }
        deltas.push_back(*piece_delta);
      }
      return bits_ops::Concat(deltas);
    }
    // The two arms share no foldable structure and at least one is not fully
    // known, so the delta cannot be proven constant.
    return std::nullopt;
  }();
  memo[{a, b}] = result;
  return result;
}

// A binary select arm that literally is `xor(other_arm, c)`.
struct XorCasePattern {
  Node* base;                // The non-xor arm.
  Node* constant;            // The xor operand that is not the base arm.
  bool xor_arm_is_case_one;  // Xor arm is selected on selector == 1.
};

// Matches `xor_arm` against `other_arm` for the literal `xor(other_arm, c)`
// pattern. Xor is symmetric, so `c` may be either operand.
std::optional<XorCasePattern> MatchXorCase(Node* xor_arm, Node* other_arm,
                                           bool xor_arm_is_case_one) {
  if (xor_arm->op() != Op::kXor || xor_arm->operands().size() != 2) {
    return std::nullopt;
  }
  if (xor_arm->operand(0) != other_arm && xor_arm->operand(1) != other_arm) {
    return std::nullopt;
  }
  return XorCasePattern{
      .base = other_arm,
      .constant = xor_arm->operand(1) == other_arm ? xor_arm->operand(0)
                                                   : xor_arm->operand(1),
      .xor_arm_is_case_one = xor_arm_is_case_one,
  };
}

// Converts a binary select whose two arms differ by a single XOR with a fully
// known constant into an and-masked xor:
//
//   sel(p, cases=[x, xor(x, c)]) => xor(x, and(sign_ext(p, W), c))
//   sel(p, cases=[xor(x, c), x]) => xor(x, and(sign_ext(not(p), W), c))
//
// The constant term `c` must be fully known (e.g., a literal) for the rewrite
// to apply, in which case it is materialized as a fresh literal. If the two
// arms do not literally form `xor(base, c)` (e.g. because the xor limb was
// already split into per-slice pieces by `concat_simp`), the rewrite still
// applies as long as they provably differ by a fully-known constant; see
// TryFoldXorDelta above.
//
absl::StatusOr<bool> MaybeConvertXorSelect(Node* node,
                                           const BinarySelectView& mux,
                                           const QueryEngine& query_engine) {
  auto [selector, on_false, on_true] = mux;

  // Find a pair (base, c) such that one arm is `xor(base, c)` and the other
  // arm is `base`. `xor_arm_is_case_one` records whether the xor arm is
  // selected when the 1-bit selector is 1, which decides whether the mask
  // condition is the selector itself or its complement.
  std::optional<XorCasePattern> pattern =
      MatchXorCase(on_true, on_false, /*xor_arm_is_case_one=*/true);
  if (!pattern.has_value()) {
    pattern = MatchXorCase(on_false, on_true, /*xor_arm_is_case_one=*/false);
  }

  Node* base = nullptr;
  bool xor_arm_is_case_one = false;
  std::optional<Bits> delta;
  if (pattern.has_value()) {
    if (!query_engine.IsFullyKnown(pattern->constant)) {
      return false;
    }
    base = pattern->base;
    xor_arm_is_case_one = pattern->xor_arm_is_case_one;
    delta = query_engine.KnownValueAsBits(pattern->constant);
  } else {
    // The xor limb may no longer be a literal `xor(base, c)` because an
    // earlier pass (e.g. concat_simp) split it into per-slice pieces. The
    // masked-xor rewrite still applies as long as the two arms provably differ
    // by a fully-known constant; the delta is then `on_false ^ on_true`.
    absl::flat_hash_map<std::pair<Node*, Node*>, std::optional<Bits>> memo;
    delta = TryFoldXorDelta(on_false, on_true, query_engine, memo,
                            /*depth=*/0);
    if (!delta.has_value()) {
      return false;
    }
    // `sel = on_false ^ (sign_ext(p, W) & delta)` yields `on_false` for
    // p == 0 and `on_false ^ delta == on_true` for p == 1, so the mask
    // condition is the selector itself, with `on_false` as the base.
    base = on_false;
    xor_arm_is_case_one = true;
    VLOG(2) << absl::StrFormat(
        "Select with split xor case rewritten as masked xor: %s",
        node->ToString());
  }

  // Identical cases in a select are handled by a different simplification.
  if (delta->IsZero()) {
    return false;
  }

  FunctionBase* f = node->function_base();

  // The mask condition is the selector itself when the xor arm is selected on
  // p == 1, and its complement when the xor arm is the on-false case.
  Node* condition = selector;
  if (!xor_arm_is_case_one) {
    XLS_ASSIGN_OR_RETURN(condition,
                         f->MakeNode<UnOp>(node->loc(), selector, Op::kNot));
  }

  Node* mask = condition;
  if (node->BitCountOrDie() != 1) {
    XLS_ASSIGN_OR_RETURN(
        mask, f->MakeNode<ExtendOp>(node->loc(), condition,
                                    /*new_bit_count=*/node->BitCountOrDie(),
                                    Op::kSignExt));
  }

  // Only create an and-mask if the known delta is not all ones.
  Node* masked_delta = mask;
  if (!delta->IsAllOnes()) {
    XLS_ASSIGN_OR_RETURN(Node * delta_literal,
                         f->MakeNode<Literal>(node->loc(), Value(*delta)));
    XLS_ASSIGN_OR_RETURN(
        masked_delta,
        f->MakeNode<NaryOp>(node->loc(),
                            std::vector<Node*>{mask, delta_literal}, Op::kAnd));
  }
  VLOG(2) << absl::StrFormat(
      "Select with xor-with-constant case rewritten as xor: %s",
      node->ToString());
  XLS_RETURN_IF_ERROR(node->ReplaceUsesWithNew<NaryOp>(
                              std::vector<Node*>{base, masked_delta}, Op::kXor)
                          .status());
  return true;
}

// A binary test may use either polarity. Avoid creating a second NOT when
// the original predicate is already inverted.
absl::StatusOr<Node*> PredicateForValue(Node* bit, bool value) {
  if (value) {
    return bit;
  }
  if (bit->op() == Op::kNot) {
    return bit->operand(0);
  }
  return bit->function_base()->MakeNode<UnOp>(bit->loc(), bit, Op::kNot);
}

absl::StatusOr<Node*> MaskValue(Node* value, Node* enable) {
  if (value->BitCountOrDie() == 0) {
    return value;
  }
  FunctionBase* f = value->function_base();
  Node* mask = enable;
  if (value->BitCountOrDie() > 1) {
    XLS_ASSIGN_OR_RETURN(
        mask, f->MakeNode<ExtendOp>(value->loc(), enable,
                                    value->BitCountOrDie(), Op::kSignExt));
  }
  return f->MakeNode<NaryOp>(value->loc(), std::vector<Node*>{value, mask},
                             Op::kAnd);
}

// Follow the data operand through operations that copy bits or insert zeros.
// For shifts and dynamic slices, only the data needs to be zero. The amount
// can be arbitrary. If the tested word is a concat, each operand is zero
// when the word is zero.
bool IsZeroWhenWordIsZero(Node* value, Node* word) {
  while (true) {
    if (value == word || (word->Is<Concat>() && value->HasUser(word))) {
      return true;
    }
    if (!value->OpIn({Op::kBitSlice, Op::kDynamicBitSlice, Op::kReverse,
                      Op::kSignExt, Op::kZeroExt, Op::kShll, Op::kShrl,
                      Op::kShra})) {
      return false;
    }
    value = value->operand(0);
  }
}

// Keep the nonzero mask on unrelated pieces. If no mask can be removed,
// leave the select intact.
absl::StatusOr<std::optional<Node*>> SimplifyNonzeroArm(
    Node* arm, Node* x, Node* selector, bool nonzero_when_true) {
  auto from_x = [x](Node* n) { return IsZeroWhenWordIsZero(n, x); };
  if (from_x(arm)) {
    return arm;
  }
  if (!arm->Is<Concat>() ||
      std::none_of(arm->operands().begin(), arm->operands().end(), from_x)) {
    return std::nullopt;
  }
  Node* enabled = nullptr;
  std::vector<Node*> pieces(arm->operands().begin(), arm->operands().end());
  for (Node*& piece : pieces) {
    if (from_x(piece)) {
      continue;
    }
    if (enabled == nullptr) {
      XLS_ASSIGN_OR_RETURN(enabled,
                           PredicateForValue(selector, nonzero_when_true));
    }
    XLS_ASSIGN_OR_RETURN(piece, MaskValue(piece, enabled));
  }
  if (enabled == nullptr) {
    return arm;
  }
  return arm->function_base()->MakeNode<Concat>(arm->loc(), pieces);
}

// (x != 0) ? x : fallback = x | (fallback & sign_ext(x == 0)).
// Drop redundant masks even inside a concat so overlapping selects can
// share the bits they have in common.
absl::StatusOr<bool> MaybeFactorZeroTest(
    Node* node, const std::optional<BinarySelectView>& mux,
    absl::flat_hash_map<std::pair<Node*, Node*>, Node*>& masked_fallbacks) {
  // New nodes would need stage assignments in scheduled IR.
  if (node->function_base()->IsScheduled()) {
    return false;
  }

  Node* x;
  Node* fallback;
  Node* nonzero;
  bool zero_when_true = false;
  if (mux.has_value()) {
    if (mux->on_false == mux->on_true) {
      return false;
    }
    const bool inverted = mux->selector->op() == Op::kNot;
    Node* test = inverted ? mux->selector->operand(0) : mux->selector;
    if (test->op() == Op::kOrReduce) {
      x = test->operand(0);
    } else if (test->OpIn({Op::kEq, Op::kNe}) &&
               IsLiteralZero(test->operand(1))) {
      x = test->operand(0);
    } else if (test->OpIn({Op::kEq, Op::kNe}) &&
               IsLiteralZero(test->operand(0))) {
      x = test->operand(1);
    } else {
      return false;
    }
    zero_when_true = (test->op() == Op::kEq) != inverted;
    fallback = zero_when_true ? mux->on_true : mux->on_false;
    Node* arm = zero_when_true ? mux->on_false : mux->on_true;
    XLS_ASSIGN_OR_RETURN(
        std::optional<Node*> simplified,
        SimplifyNonzeroArm(arm, x, mux->selector, !zero_when_true));
    if (!simplified.has_value()) {
      return false;
    }
    nonzero = *simplified;
  } else {
    // An indexed select can express the same test by returning its index
    // for every nonzero case.
    Select* sel = node->As<Select>();
    x = sel->selector();
    if (sel->cases().empty() || x->GetType() != sel->GetType() ||
        sel->get_case(0) == x || sel->default_value().value_or(x) != x) {
      return false;
    }
    for (Node* arm : sel->cases().subspan(1)) {
      if (arm != x) {
        return false;
      }
    }
    fallback = sel->get_case(0);
    nonzero = x;
  }

  // This pass runs after CSE. Share the masked fallback across selects.
  Node*& masked = masked_fallbacks[{x, fallback}];
  if (masked == nullptr) {
    XLS_ASSIGN_OR_RETURN(Node * zero,
                         mux.has_value()
                             ? PredicateForValue(mux->selector, zero_when_true)
                             : CompareLiteral(x, 0, Op::kEq));
    XLS_ASSIGN_OR_RETURN(masked, MaskValue(fallback, zero));
  }
  XLS_RETURN_IF_ERROR(node->ReplaceUsesWithNew<NaryOp>(
                              std::vector<Node*>{nonzero, masked}, Op::kOr)
                          .status());
  return true;
}

}  // namespace

absl::StatusOr<bool> SelectToBitwiseOpsPass::RunOnFunctionBaseInternal(
    FunctionBase* func, const OptimizationPassOptions& options,
    PassResults* results, OptimizationContext& context) const {
  if (!SplitsEnabled(options.opt_level)) {
    return false;
  }

  // Ternary analysis suffices to find known XOR deltas.
  auto query_engine = UnionQueryEngine::Of(
      StatelessQueryEngine(),
      context.SharedQueryEngine<LazyTernaryQueryEngine>(func));
  XLS_RETURN_IF_ERROR(query_engine.Populate(func).status());

  absl::flat_hash_map<std::pair<Node*, Node*>, Node*> masked_fallbacks;
  XLS_ASSIGN_OR_RETURN(std::vector<Node*> topo_sort_nodes,
                       context.TopoSort(func));
  bool changed = false;
  for (Node* node : topo_sort_nodes) {
    if (!node->GetType()->IsBits()) {
      continue;
    }
    XLS_ASSIGN_OR_RETURN(std::optional<BinarySelectView> mux,
                         MatchBinarySelectLike(node));
    bool node_changed = false;
    if (mux.has_value()) {
      XLS_ASSIGN_OR_RETURN(node_changed,
                           MaybeConvertXorSelect(node, *mux, query_engine));
    }
    if (!node_changed && (mux.has_value() || node->Is<Select>())) {
      XLS_ASSIGN_OR_RETURN(node_changed,
                           MaybeFactorZeroTest(node, mux, masked_fallbacks));
    }
    changed |= node_changed;
  }
  return changed;
}

}  // namespace xls
