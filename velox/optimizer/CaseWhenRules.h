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
#pragma once

#include "velox/optimizer/RewriteRule.h"

namespace facebook::velox::optimizer {

/// Rule: collapse an equality-chain switch into one membership test.
///
/// Transformation:
///   switch(= (X, lit1), T[lit1], = (X, lit2), T[lit2], ..., else?)
///     →  if(in(X, <ARRAY[lit1, lit2, ...] constant>), T[X], else?)
///
/// Fires when EVERY condition is an equality (both "=" and "equalto"
/// spellings, either operand orientation) between the SAME direct VARCHAR input
/// column X and a non-NULL VARCHAR constant, and every THEN arm matches ONE
/// common single-hole template T[●] over the branch literal:
///   - kIdentity: THEN_i is a scalar constant equal to lit_i (T[X] = X);
///   - kSingleEntryMap: THEN_i is a constant MAP{k → lit_i} with the same
///     key k in every branch (T[X] = map(k, X))
///
/// The native SwitchExpr evaluates conditions linearly (≈ n/2 string
/// comparisons per row for n branches); the in() form compiles to
/// InPredicate, one hash-set probe per row, and the THEN template is built
/// once for the matched rows only.
///
/// Soundness notes:
///  - NULL subject: = (NULL, lit) is NULL (branch never fires) and
///    in(NULL, ARRAY) is NULL — the if takes the else arm. Equivalent.
///  - First-match: all branches share one template, so which literal
///    matches does not matter — the THEN value is T[that literal] either
///    way. Duplicate literals with the same template are harmless.
///  - VARCHAR only: exact byte-wise string equality has no NaN/decimal
///    representation pitfalls.
///
/// Requires constantArrayFactory and callSignatureCheck for the synthesized
/// in(VARCHAR, ARRAY(VARCHAR)) call. The map template
/// additionally requires callSignatureCheck("map", {k-type, X-type}) — the
/// sparksql registry binds the 2-argument map(K, V) while prestosql only
/// binds map(array(K), array(V)).
///
/// Thresholds: at least kMinSwitchToInBranches branches (below it the
/// linear switch is cheap enough), at most kMaxSwitchToInLiterals literals.
///
/// NOTE: on by default (EGraphConfig::switchToInEnabled / session
/// `optimizer.switch_to_in_enabled`); disable per query with
/// `SET
/// spark.gluten.sql.columnar.backend.velox.optimizer.switch_to_in_enabled=false;`
/// (Gluten forwards only the prefixed form, stripping the prefix).
/// In ExprSet, --velox_optimizer_switch_to_in=true overrides the rule setting
/// only when a QueryCtx is present and optimizer.enabled is true.
class EqualChainSwitchToInRule : public RewriteRule {
 public:
  std::string name() const override {
    return "EqualChainSwitchToIn";
  }

  size_t apply(EGraph& graph) override;
};

} // namespace facebook::velox::optimizer
