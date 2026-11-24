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

#include "velox/optimizer/CaseWhenRules.h"
#include "velox/optimizer/EGraph.h"
#include "velox/type/Variant.h"
#include "velox/vector/ComplexVector.h"
#include "velox/vector/DecodedVector.h"

#include <algorithm>
#include <optional>
#include <unordered_set>
#include <utility>

#include <gflags/gflags.h>

// The session setting enables this rule by default. The process gflag
// can additionally force it on (an enable-only override).
DECLARE_bool(velox_optimizer_switch_to_in);

namespace facebook::velox::optimizer {

namespace {

ENode makeIf(
    TypePtr type,
    uint32_t cond,
    uint32_t thenBranch,
    uint32_t elseBranch) {
  return ENode(
      ENode::Kind::If,
      std::move(type),
      "if",
      std::vector<uint32_t>{cond, thenBranch, elseBranch});
}

constexpr size_t kMinSwitchToInBranches = 8;

/// Cap on the literals one rule is willing to collect into a synthesized
/// constant container.
constexpr size_t kMaxSwitchToInLiterals = 4096;

const ENode* classScalarConstantNode(uint32_t classId, const EGraph& graph) {
  const auto& cls = graph.getClass(graph.find(classId));
  for (const auto& node : cls.nodes()) {
    if (node.kind != ENode::Kind::Constant || !node.constantValue.has_value()) {
      continue;
    }
    if (node.constantValue.value().isNull()) {
      continue;
    }
    const TypeKind kind =
        node.type ? node.type->kind() : node.constantValue->kind();
    if (kind == TypeKind::ARRAY || kind == TypeKind::MAP ||
        kind == TypeKind::ROW) {
      continue;
    }
    return &node;
  }
  return nullptr;
}

/// True for "x = y" / "equalto(x, y)" call e-nodes.
bool isEqualityNode(const ENode& node) {
  return node.kind == ENode::Kind::Call && node.children.size() == 2 &&
      (node.name == "=" || node.name == "equalto");
}

/// The (key, value) VARCHAR pair of a vector-backed constant MAP holding
/// exactly one non-NULL entry — the Gluten/Substrait form of a scalar map
/// literal like map('event', 'publish'). Returns nullopt for anything else
/// (scalar constants, multi-entry or NULL-bearing maps, non-VARCHAR
/// key/value types). When typeOut is given, receives the MAP TypePtr of the
/// matched constant node (safe to hold: TypePtr is a shared_ptr copy).
std::optional<std::pair<variant, variant>> constantMapSingleEntry(
    const ENode& node,
    TypePtr* typeOut = nullptr) {
  if (node.kind != ENode::Kind::Constant || node.constantValue.has_value() ||
      !node.originalExpr) {
    return std::nullopt;
  }
  const auto* original =
      dynamic_cast<const core::ConstantTypedExpr*>(node.originalExpr.get());
  if (!original || !original->hasValueVector()) {
    return std::nullopt;
  }
  const auto& mapType = original->type();
  if (!mapType || mapType->kind() != TypeKind::MAP ||
      mapType->asMap().keyType()->kind() != TypeKind::VARCHAR ||
      mapType->asMap().valueType()->kind() != TypeKind::VARCHAR) {
    return std::nullopt;
  }
  const auto& vector = original->valueVector();
  // A NULL complex ConstantVector need not have a backing value vector.
  if (vector->isNullAt(0)) {
    return std::nullopt;
  }
  const auto* mapVector = vector->wrappedVector()->as<MapVector>();
  const auto index = vector->wrappedIndex(0);
  if (!mapVector || mapVector->sizeAt(index) != 1) {
    return std::nullopt;
  }
  const auto offset = mapVector->offsetAt(index);
  // Map children may themselves be dictionary-encoded.
  DecodedVector keys(*mapVector->mapKeys());
  DecodedVector values(*mapVector->mapValues());
  if (keys.isNullAt(offset) || values.isNullAt(offset)) {
    return std::nullopt;
  }
  if (typeOut) {
    *typeOut = mapType;
  }
  return std::make_pair(
      variant(keys.valueAt<StringView>(offset)),
      variant(values.valueAt<StringView>(offset)));
}

/// constantMapSingleEntry() applied to any constant e-node of the class.
std::optional<std::pair<variant, variant>> classConstantMapSingleEntry(
    uint32_t classId,
    const EGraph& graph,
    TypePtr* typeOut = nullptr) {
  const auto& cls = graph.getClass(graph.find(classId));
  for (const auto& node : cls.nodes()) {
    auto entry = constantMapSingleEntry(node, typeOut);
    if (entry) {
      return entry;
    }
  }
  return std::nullopt;
}

/// One matched branch of an equality-chain switch.
struct ChainBranch {
  variant literal; ///< Non-NULL VARCHAR literal of the condition.
  uint32_t literalClass; ///< E-class of that literal constant.
};

/// The matched equality chain of a switch: every condition is
/// = (X, <non-NULL VARCHAR constant>) on the SAME direct input column X.
struct EqualChainMatch {
  uint32_t subjectClass = 0;
  TypePtr subjectType;
  std::vector<ChainBranch> branches;
};

/// Match the equality chain of a switch/if e-node. Returns nullopt when any
/// branch breaks the chain (non-equality condition, different subject,
/// NULL/non-VARCHAR literal) or the branch count is outside
/// [minBranches, maxLiterals].
std::optional<EqualChainMatch> matchEqualChain(
    const ENode& node,
    const EGraph& graph,
    size_t minBranches,
    size_t maxLiterals) {
  const size_t numCases = node.children.size() / 2;
  if (numCases < minBranches || numCases > maxLiterals) {
    return std::nullopt;
  }
  EqualChainMatch match;
  for (size_t i = 0; i < numCases; ++i) {
    const uint32_t condClass = graph.find(node.children[2 * i]);
    bool matched = false;
    for (const auto& condNode : graph.getClass(condClass).nodes()) {
      if (!isEqualityNode(condNode)) {
        continue;
      }
      const ENode* leftConst =
          classScalarConstantNode(condNode.children[0], graph);
      const ENode* rightConst =
          classScalarConstantNode(condNode.children[1], graph);
      // Exactly one constant side: c1 = c2 has no subject, x = y has no
      // literal.
      if ((leftConst != nullptr) == (rightConst != nullptr)) {
        continue;
      }
      const bool constOnLeft = (leftConst != nullptr);
      const ENode* lit = constOnLeft ? leftConst : rightConst;
      const uint32_t subject =
          graph.find(constOnLeft ? condNode.children[1] : condNode.children[0]);
      const TypeKind litKind =
          lit->type ? lit->type->kind() : lit->constantValue->kind();
      if (litKind != TypeKind::VARCHAR ||
          (lit->type && lit->type->providesCustomComparison())) {
        continue;
      }
      // Reusing X changes its number of evaluations. Accept only a direct
      // input column; matching e-class IDs alone is not a determinism proof.
      const auto& subjects = graph.getClass(subject).nodes();
      if (subjects.empty() ||
          !std::all_of(
              subjects.begin(), subjects.end(), [&graph](const ENode& n) {
                if (n.kind != ENode::Kind::FieldAccess) {
                  return false;
                }
                if (n.children.empty()) {
                  return true;
                }
                if (n.children.size() != 1) {
                  return false;
                }
                const auto& inputs =
                    graph.getClass(graph.find(n.children[0])).nodes();
                return !inputs.empty() &&
                    std::all_of(
                        inputs.begin(), inputs.end(), [](const ENode& input) {
                          return input.kind == ENode::Kind::Input &&
                              input.children.empty();
                        });
              })) {
        continue;
      }
      if (match.subjectType == nullptr) {
        const auto& subjectClassRef = graph.getClass(subject);
        if (!subjectClassRef.type() ||
            subjectClassRef.type()->kind() != TypeKind::VARCHAR ||
            subjectClassRef.type()->providesCustomComparison()) {
          continue;
        }
        match.subjectClass = subject;
        match.subjectType = subjectClassRef.type();
      } else if (subject != match.subjectClass) {
        continue;
      }
      match.branches.push_back(
          ChainBranch{
              lit->constantValue.value(),
              graph.find(
                  constOnLeft ? condNode.children[0] : condNode.children[1])});
      matched = true;
      break;
    }
    if (!matched) {
      return std::nullopt;
    }
  }
  return match;
}

/// True when the e-class already holds a node the EqualChainSwitchToIn
/// rewrite produces — a Kind::If node. Input plans never carry Kind::If
/// (both "switch" and "if" spellings arrive as Kind::Switch, see
/// ENode::fromTypedExpr), so an If node in a >= 8-branch switch class means
/// this rule already fired there. Keeps re-application idempotent across
/// saturation iterations.
bool classHasSynthesizedIf(uint32_t classId, const EGraph& graph) {
  const auto& cls = graph.getClass(graph.find(classId));
  for (const auto& node : cls.nodes()) {
    if (node.kind == ENode::Kind::If) {
      return true;
    }
  }
  return false;
}

/// Canonicalize a scalar constant e-node (hash-consing dedups equal
/// values automatically).
uint32_t canonicalizeScalarConstant(
    EGraph& graph,
    const variant& value,
    const TypePtr& type) {
  ENode node(ENode::Kind::Constant, type, "", {});
  node.constantValue = value;
  return graph.canonicalize(node);
}

} // namespace

// ---- EqualChainSwitchToInRule ----

size_t EqualChainSwitchToInRule::apply(EGraph& graph) {
  // On by default: EGraphConfig::switchToInEnabled / session
  // `optimizer.switch_to_in_enabled` default to true. Disable per query via
  // `SET
  // spark.gluten.sql.columnar.backend.velox.optimizer.switch_to_in_enabled=false`
  // or together with every other rule via --velox_optimizer_enabled=false;
  // --velox_optimizer_switch_to_in stays an enable-only override.
  if (!graph.config().switchToInEnabled &&
      !FLAGS_velox_optimizer_switch_to_in) {
    return 0;
  }
  if (graph.overflowed()) {
    return 0;
  }
  // The registered "in" only binds the 2-argument array form, which only
  // the injected factory can synthesize. Require signature-level resolution
  // rather than a name-only witness from an unrelated overload.
  const auto& arrayFactory = graph.config().constantArrayFactory;
  if (!arrayFactory || !graph.config().callSignatureCheck ||
      !graph.config().callSignatureCheck("in", {VARCHAR(), ARRAY(VARCHAR())})) {
    return 0;
  }

  // Phase 1: snapshot candidates (read-only — canonicalize() in phase 2
  // reallocates classes_ and merge() moves nodes between classes).
  struct Candidate {
    uint32_t eclassId;
    ENode node; ///< Switch node copy.
    EqualChainMatch chain;
    bool mapTemplate; ///< kSingleEntryMap vs kIdentity.
    variant mapKey; ///< kSingleEntryMap: shared key constant.
    TypePtr thenType; ///< kSingleEntryMap: MAP type of the THEN arms.
  };
  std::vector<Candidate> candidates;

  for (size_t i = 0; i < graph.numClasses(); ++i) {
    uint32_t rootId = graph.find(i);
    if (rootId != i) {
      continue;
    }
    const auto& eclass = graph.getClass(rootId);
    if (classHasSynthesizedIf(rootId, graph)) {
      continue; // Membership form already synthesized in this class.
    }
    for (const auto& node : eclass.nodes()) {
      if (node.kind != ENode::Kind::Switch) {
        continue;
      }
      auto chain = matchEqualChain(
          node, graph, kMinSwitchToInBranches, kMaxSwitchToInLiterals);
      if (!chain) {
        continue;
      }

      // Determine the single-hole THEN template from branch 0, then verify
      // it holds for every branch: kSingleEntryMap (THEN_i = MAP{k → lit_i})
      // or kIdentity (THEN_i = lit_i). A switch mixing templates must stay
      // untouched — first-match semantics would change.
      const uint32_t thenClass0 = graph.find(node.children[1]);
      bool mapTemplate = false;
      variant mapKey;
      TypePtr thenType;
      auto entry0 = classConstantMapSingleEntry(thenClass0, graph, &thenType);
      if (entry0 && entry0->second == chain->branches[0].literal) {
        mapTemplate = true;
        mapKey = entry0->first;
      } else {
        const ENode* scalar = classScalarConstantNode(thenClass0, graph);
        if (!scalar ||
            !(scalar->constantValue.value() == chain->branches[0].literal)) {
          continue;
        }
      }
      bool templateOk = true;
      for (size_t b = 1; b < chain->branches.size(); ++b) {
        const uint32_t thenClass = graph.find(node.children[2 * b + 1]);
        if (mapTemplate) {
          auto entry = classConstantMapSingleEntry(thenClass, graph);
          if (!entry || !(entry->first == mapKey) ||
              !(entry->second == chain->branches[b].literal)) {
            templateOk = false;
            break;
          }
        } else {
          const ENode* scalar = classScalarConstantNode(thenClass, graph);
          if (!scalar ||
              !(scalar->constantValue.value() == chain->branches[b].literal)) {
            templateOk = false;
            break;
          }
        }
      }
      if (!templateOk) {
        continue;
      }
      // The synthesized map(k, X) must actually bind: the sparksql registry
      // resolves the 2-argument map(K, V) while prestosql only binds
      // map(array(K), array(V)) — a name-level check cannot tell them apart.
      if (mapTemplate &&
          (!graph.config().callSignatureCheck ||
           !graph.config().callSignatureCheck(
               "map", {VARCHAR(), chain->subjectType}))) {
        continue;
      }

      candidates.push_back(
          Candidate{
              rootId,
              node,
              std::move(*chain),
              mapTemplate,
              std::move(mapKey),
              thenType});
      break; // One rewrite per e-class is enough.
    }
  }

  // Phase 2: materialize if(in(X, <ARRAY constant>), T[X], else).
  size_t added = 0;
  for (const auto& cand : candidates) {
    if (graph.find(cand.eclassId) != cand.eclassId) {
      continue; // Absorbed by an earlier merge in this loop.
    }
    const ENode& node = cand.node;
    const bool hasElse = (node.children.size() % 2 == 1);

    // Deduplicate by value (not e-class identity), preserving first-seen order.
    std::vector<variant> values;
    std::unordered_set<std::string> literals;
    for (const auto& b : cand.chain.branches) {
      if (literals.insert(b.literal.value<StringView>()).second) {
        values.push_back(b.literal);
      }
    }

    const auto constantArray = arrayFactory(cand.chain.subjectType, values);
    if (!constantArray) {
      continue;
    }
    ENode arrayNode(ENode::Kind::Constant, constantArray->type(), "", {});
    arrayNode.originalExpr = constantArray;
    const uint32_t arrayId = graph.canonicalize(arrayNode);

    const uint32_t inId = graph.canonicalize(ENode(
        ENode::Kind::Call,
        BOOLEAN(),
        "in",
        {cand.chain.subjectClass, arrayId}));

    // T[X]: the identity template returns the subject itself; the map
    // template rebuilds the constant literal per matched row.
    uint32_t thenId = cand.chain.subjectClass;
    if (cand.mapTemplate) {
      const uint32_t keyId =
          canonicalizeScalarConstant(graph, cand.mapKey, VARCHAR());
      thenId = graph.canonicalize(ENode(
          ENode::Kind::Call,
          cand.thenType, // TypePtr copied by value from the THEN constant.
          "map",
          {keyId, cand.chain.subjectClass}));
    }

    uint32_t elseId;
    if (hasElse) {
      elseId = graph.find(node.children.back());
    } else {
      ENode nullNode(ENode::Kind::Constant, node.type, "", {});
      nullNode.constantValue = variant::null(node.type->kind());
      elseId = graph.canonicalize(nullNode);
    }

    const uint32_t newId =
        graph.canonicalize(makeIf(node.type, inId, thenId, elseId));
    // Phase 1 excludes classes containing a synthesized If. A node-limit
    // fallback is not an equivalent expression and must never be merged.
    if (graph.overflowed()) {
      return added;
    }
    if (graph.find(cand.eclassId) != graph.find(newId)) {
      graph.merge(cand.eclassId, newId);
      if (graph.overflowed()) {
        return added;
      }
      ++added;
    }
  }

  return added;
}
} // namespace facebook::velox::optimizer
