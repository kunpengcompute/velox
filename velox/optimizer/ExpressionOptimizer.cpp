/*
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "velox/optimizer/ExpressionOptimizer.h"

#include "velox/common/base/Exceptions.h"
#include "velox/core/QueryCtx.h"
#include "velox/optimizer/CaseWhenRules.h"

#include <iostream>
#include <unordered_set>
#include <utility>

#include <gflags/gflags.h>

DEFINE_bool(
    velox_optimizer_enabled,
    true,
    "Enable explicitly registered E-Graph expression rewrites.");
DEFINE_bool(
    velox_optimizer_dump_changes,
    false,
    "Print before/after trees when the expression optimizer changes them.");

DEFINE_bool(
    velox_optimizer_switch_to_in,
    false,
    "Enable EqualChainSwitchToIn in addition to the per-query setting "
    "spark.gluten.sql.columnar.backend.velox.optimizer.switch_to_in_enabled.");

namespace facebook::velox::optimizer {
namespace {

// A prefilter for SwitchToIn. The rule validates the complete
// template, signatures and node budget before modifying the graph.
constexpr size_t kMinSwitchToInBranches = 8;

size_t equalChainBranchCount(const core::CallTypedExpr& call) {
  const auto& inputs = call.inputs();
  if (inputs.size() / 2 < kMinSwitchToInBranches) {
    return 0;
  }
  core::TypedExprPtr subject;
  size_t chain = 0;
  for (size_t idx = 0; idx + 1 < inputs.size(); idx += 2) {
    const auto* eq =
        dynamic_cast<const core::CallTypedExpr*>(inputs[idx].get());
    if (!eq || eq->inputs().size() != 2 ||
        (eq->name() != "=" && eq->name() != "equalto")) {
      return 0;
    }
    const auto* left =
        dynamic_cast<const core::ConstantTypedExpr*>(eq->inputs()[0].get());
    const auto* right =
        dynamic_cast<const core::ConstantTypedExpr*>(eq->inputs()[1].get());
    if ((left != nullptr) == (right != nullptr)) {
      return 0;
    }
    const auto* literal = left ? left : right;
    const auto& field = left ? eq->inputs()[1] : eq->inputs()[0];
    const auto* column =
        dynamic_cast<const core::FieldAccessTypedExpr*>(field.get());
    if (literal->hasValueVector() || literal->value().isNull() ||
        literal->type()->kind() != TypeKind::VARCHAR ||
        !dynamic_cast<const core::ConstantTypedExpr*>(inputs[idx + 1].get()) ||
        !column || !column->isInputColumn() ||
        field->type()->kind() != TypeKind::VARCHAR) {
      return 0;
    }
    if (!subject) {
      subject = field;
    } else if (!(*subject == *field)) {
      return 0;
    }
    ++chain;
  }
  return chain;
}

// Extraction does not reconstruct LambdaTypedExpr. Reject the entire tree
// even when a supported CASE occurs outside its lambda subtree.
bool hasCandidateWithoutLambda(const core::TypedExprPtr& expr) {
  bool candidate = false;
  std::unordered_set<const core::ITypedExpr*> visited;
  std::vector<core::TypedExprPtr> work{expr};
  while (!work.empty()) {
    auto current = work.back();
    work.pop_back();
    if (!current || !visited.insert(current.get()).second) {
      continue;
    }
    if (dynamic_cast<const core::LambdaTypedExpr*>(current.get())) {
      return false;
    }
    if (const auto* call =
            dynamic_cast<const core::CallTypedExpr*>(current.get())) {
      if ((call->name() == "if" || call->name() == "switch") &&
          equalChainBranchCount(*call) >= kMinSwitchToInBranches) {
        candidate = true;
      }
    }
    work.insert(work.end(), current->inputs().begin(), current->inputs().end());
  }
  return candidate;
}

} // namespace

ExpressionOptimizer::ExpressionOptimizer(
    const EGraphConfig& config,
    const core::QueryCtx* queryCtx)
    : config_(config), queryCtx_(queryCtx) {}

bool ExpressionOptimizer::hasActiveRules() const {
  return FLAGS_velox_optimizer_enabled && !rules_.empty() &&
      (!onlySwitchToInRule() || config_.switchToInEnabled ||
       FLAGS_velox_optimizer_switch_to_in);
}

bool ExpressionOptimizer::onlySwitchToInRule() const {
  return rules_.size() == 1 &&
      dynamic_cast<const EqualChainSwitchToInRule*>(rules_.front().get());
}

void ExpressionOptimizer::registerRule(std::unique_ptr<RewriteRule> rule) {
  rules_.push_back(std::move(rule));
}

core::TypedExprPtr ExpressionOptimizer::optimize(
    const core::TypedExprPtr& expr) {
  if (!expr || !hasActiveRules() ||
      (onlySwitchToInRule() && !hasCandidateWithoutLambda(expr))) {
    return expr;
  }
  // Unknown functions and lambdas, including their parents, stay opaque.
  if (!isExpressionDeterministic(expr, config_.functionDeterminismCheck)) {
    return expr;
  }

  EGraph graph(config_);
  const auto root = graph.addExpression(expr);
  const auto revision = graph.revision();
  const auto added = graph.applyRules(rules_);
  // A node-budget fallback is not an equivalence proof.
  if (graph.overflowed() || graph.revision() == revision) {
    return expr;
  }
  core::TypedExprPtr result;
  try {
    result = graph.extractBest(root, costModel_);
  } catch (const VeloxUserError& error) {
    // An unimplemented reconstruction may decline an optional rewrite.
    // Rule/metadata callbacks execute outside this catch; resource errors,
    // cancellation and invariant failures must keep their original meaning.
    if (error.errorCode() != error_code::kUnsupported.c_str()) {
      throw;
    }
    return expr;
  }
  if (!result) {
    return expr;
  }
  if (FLAGS_velox_optimizer_dump_changes || config_.debugLog ||
      (queryCtx_ && queryCtx_->queryConfig().optimizerDumpChanges())) {
    const auto before = expr->toString();
    const auto after = result->toString();
    if (before != after) {
      std::cerr << "[Velox Optimizer] Expression optimized (" << added
                << " new nodes):\n  BEFORE: " << before
                << "\n  AFTER: " << after << std::endl;
    }
  }
  return result;
}

std::vector<core::TypedExprPtr> ExpressionOptimizer::optimize(
    const std::vector<core::TypedExprPtr>& exprs) {
  std::vector<core::TypedExprPtr> result;
  result.reserve(exprs.size());
  for (const auto& expr : exprs) {
    result.push_back(optimize(expr));
  }
  return result;
}

} // namespace facebook::velox::optimizer
