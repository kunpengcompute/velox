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

#include <gtest/gtest.h>
#include "velox/optimizer/tests/OptimizerTestConfig.h"

#include "velox/common/memory/Memory.h"
#include "velox/core/Expressions.h"
#include "velox/optimizer/CaseWhenRules.h"
#include "velox/optimizer/CostModel.h"
#include "velox/optimizer/EGraph.h"
#include "velox/type/Variant.h"
#include "velox/vector/ComplexVector.h"
#include "velox/vector/ConstantVector.h"
#include "velox/vector/FlatVector.h"
#include "velox/vector/SimpleVector.h"
#include "velox/vector/VariantToVector.h"

#include <map>
#include <optional>
#include <vector>

using namespace facebook::velox;
using namespace facebook::velox::core;
using namespace facebook::velox::optimizer;

// Helper functions.
static TypedExprPtr makeCol(const std::string& name, TypePtr type = BIGINT()) {
  return std::make_shared<FieldAccessTypedExpr>(type, name);
}

static TypedExprPtr makeConst(int64_t value) {
  return std::make_shared<ConstantTypedExpr>(BIGINT(), variant(value));
}

static TypedExprPtr makeCall(
    const std::string& name,
    std::vector<TypedExprPtr> inputs,
    TypePtr type = BIGINT()) {
  return std::make_shared<CallTypedExpr>(type, std::move(inputs), name);
}

static TypedExprPtr makeSwitch(
    std::vector<TypedExprPtr> inputs,
    TypePtr type = BIGINT()) {
  return std::make_shared<CallTypedExpr>(type, std::move(inputs), "switch");
}

namespace {

// Evaluate the synthesized identity-template IF for the four SQL truth cases.
// The map template is checked with the real Spark evaluator in the execution
// test.
using Assignment = std::map<std::string, std::optional<variant>>;

std::optional<variant>
evalNode(const ENode& node, const EGraph& graph, const Assignment& env);

std::optional<variant>
evalClass(const EGraph& graph, uint32_t id, const Assignment& env) {
  const auto& cls = graph.getClass(graph.find(id));
  EXPECT_EQ(cls.nodes().size(), 1);
  if (cls.nodes().empty()) {
    ADD_FAILURE() << "Empty e-class";
    return std::nullopt;
  }
  return evalNode(cls.nodes()[0], graph, env);
}

std::optional<variant>
evalNode(const ENode& node, const EGraph& graph, const Assignment& env) {
  if (node.kind == ENode::Kind::Constant) {
    return node.constantValue;
  }
  if (node.kind == ENode::Kind::FieldAccess) {
    auto it = env.find(node.name);
    EXPECT_NE(it, env.end());
    return it == env.end() ? std::nullopt : it->second;
  }
  if (node.kind == ENode::Kind::If) {
    const auto condition = evalClass(graph, node.children[0], env);
    const bool match =
        condition && !condition->isNull() && condition->value<bool>();
    return evalClass(graph, node.children[match ? 1 : 2], env);
  }
  if (node.kind == ENode::Kind::Call && node.name == "in") {
    const auto subject = evalClass(graph, node.children[0], env);
    if (!subject || subject->isNull()) {
      return std::nullopt;
    }
    const auto& cls = graph.getClass(graph.find(node.children[1]));
    for (const auto& candidate : cls.nodes()) {
      const auto* constant =
          dynamic_cast<const ConstantTypedExpr*>(candidate.originalExpr.get());
      if (!constant || !constant->hasValueVector()) {
        continue;
      }
      const auto* wrapper =
          constant->valueVector()->as<ConstantVector<ComplexType>>();
      if (!wrapper) {
        continue;
      }
      const auto* array = wrapper->valueVector()->as<ArrayVector>();
      if (!array) {
        continue;
      }
      const auto* values = array->elements()->as<SimpleVector<StringView>>();
      if (!values) {
        continue;
      }
      const auto offset = array->offsetAt(wrapper->index());
      for (vector_size_t i = 0; i < array->sizeAt(wrapper->index()); ++i) {
        if (!values->isNullAt(offset + i) &&
            subject->value<StringView>() == values->valueAt(offset + i)) {
          return variant(true);
        }
      }
      return variant(false);
    }
  }
  ADD_FAILURE() << "Unexpected identity-template node: " << node.toString();
  return std::nullopt;
}

} // namespace

class CaseWhenRulesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.maxIterations = 3;
    // Production default for switchToInEnabled is ON (EGraph.h); tests pin
    // it OFF and opt in per test so expectations stay local to each case.
    config_.switchToInEnabled = false;
  }

  EGraphConfig config_ = testGraphConfig();
};

// ---- EqualChainSwitchToInRule ----

namespace {

TypedExprPtr makeStrCol(const std::string& name) {
  return std::make_shared<FieldAccessTypedExpr>(VARCHAR(), name);
}

variant strVariant(const std::string& s) {
  return variant(StringView(s));
}

TypedExprPtr makeStrConst(const std::string& value) {
  return std::make_shared<ConstantTypedExpr>(VARCHAR(), strVariant(value));
}

/// One-row constant MAP(VARCHAR, VARCHAR) of the given entries — the
/// Gluten/Substrait form of a map literal.
TypedExprPtr makeMapConst(
    memory::MemoryPool* pool,
    const std::vector<std::pair<variant, variant>>& entries) {
  const auto size = static_cast<vector_size_t>(entries.size());
  auto keys = BaseVector::create<FlatVector<StringView>>(VARCHAR(), size, pool);
  auto values =
      BaseVector::create<FlatVector<StringView>>(VARCHAR(), size, pool);
  for (vector_size_t i = 0; i < size; ++i) {
    keys->set(i, StringView(entries[i].first.value<StringView>()));
    values->set(i, StringView(entries[i].second.value<StringView>()));
  }
  BufferPtr offsets = allocateOffsets(1, pool);
  BufferPtr sizes = allocateSizes(1, pool);
  sizes->asMutable<vector_size_t>()[0] = size;
  return std::make_shared<ConstantTypedExpr>(std::make_shared<MapVector>(
      pool,
      MAP(VARCHAR(), VARCHAR()),
      nullptr,
      1,
      offsets,
      sizes,
      keys,
      values));
}

/// Find the node with the given kind (and call name, when non-empty) in an
/// e-class.
const ENode* findNodeInClass(
    const EGraph& graph,
    uint32_t classId,
    ENode::Kind kind,
    const std::string& name = "") {
  const auto& cls = graph.getClass(graph.find(classId));
  for (const auto& node : cls.nodes()) {
    if (node.kind == kind && (name.empty() || node.name == name)) {
      return &node;
    }
  }
  return nullptr;
}

} // namespace

TEST_F(CaseWhenRulesTest, equalChainSwitchToInIdentityTemplate) {
  // CASE WHEN x = 'k0' THEN 'k0' ... (8 branches) ELSE fallback
  //   → if(in(x, <ARRAY{'k0'..'k7'}>), x, fallback)
  // One branch flips the operand orientation (lit = x) — the rule accepts
  // either side.
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchToIn");

  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](
          const TypePtr& elementType,
          const std::vector<variant>& values) -> TypedExprPtr {
    return std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(elementType), values, pool.get()));
  };

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = makeStrConst("k" + std::to_string(i));
    inputs.push_back(
        i == 3 ? makeCall("=", {lit, makeStrCol("x")}, BOOLEAN())
               : makeCall("=", {makeStrCol("x"), lit}, BOOLEAN()));
    inputs.push_back(lit);
  }
  inputs.push_back(makeStrCol("fallback"));
  auto expr = makeSwitch(inputs, VARCHAR());

  EGraph graph(config_);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_GT(rule.apply(graph), 0u);

  // Structure: an If node whose condition is in(x, <ARRAY>), whose THEN is
  // the subject class itself and whose ELSE is the fallback column.
  const ENode* ifNode = findNodeInClass(graph, rootId, ENode::Kind::If);
  ASSERT_NE(ifNode, nullptr);
  const ENode* inNode =
      findNodeInClass(graph, ifNode->children[0], ENode::Kind::Call, "in");
  ASSERT_NE(inNode, nullptr);
  EXPECT_EQ(inNode->children.size(), 2u);
  EXPECT_NE(
      findNodeInClass(graph, inNode->children[0], ENode::Kind::FieldAccess),
      nullptr);
  const auto& arrayClass = graph.getClass(graph.find(inNode->children[1]));
  ASSERT_NE(arrayClass.type().get(), nullptr);
  EXPECT_EQ(arrayClass.type()->kind(), TypeKind::ARRAY);
  EXPECT_NE(
      findNodeInClass(graph, ifNode->children[1], ENode::Kind::FieldAccess),
      nullptr);
  EXPECT_NE(
      findNodeInClass(graph, ifNode->children[2], ENode::Kind::FieldAccess),
      nullptr);

  // Semantics: a matched key returns the key itself, an unmatched or NULL
  // subject falls to the else arm (in(NULL, ...) is NULL and the if treats
  // NULL as false — exactly the switch's NULL-never-matches contract).
  ENode ifCopy = *ifNode;
  Assignment env;
  env["fallback"] = strVariant("FB");
  env["x"] = strVariant("k0");
  EXPECT_EQ(
      evalNode(ifCopy, graph, env)->value<StringView>(), std::string("k0"));
  env["x"] = strVariant("k7");
  EXPECT_EQ(
      evalNode(ifCopy, graph, env)->value<StringView>(), std::string("k7"));
  env["x"] = strVariant("zzz");
  EXPECT_EQ(
      evalNode(ifCopy, graph, env)->value<StringView>(), std::string("FB"));
  env["x"] = std::nullopt;
  EXPECT_EQ(
      evalNode(ifCopy, graph, env)->value<StringView>(), std::string("FB"));
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInSingleEntryMapTemplate) {
  // CASE WHEN x = 'k_i' THEN map('event', 'k_i') ... ELSE params
  //   → if(in(x, <ARRAY>), map('event', x), params)
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchToInMap");

  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](
          const TypePtr& elementType,
          const std::vector<variant>& values) -> TypedExprPtr {
    return std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(elementType), values, pool.get()));
  };
  config_.callSignatureCheck = [](const std::string& name,
                                  const std::vector<TypePtr>&) {
    return name == "map" || name == "in";
  };

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = "k" + std::to_string(i);
    inputs.push_back(
        makeCall("=", {makeStrCol("x"), makeStrConst(lit)}, BOOLEAN()));
    inputs.push_back(
        makeMapConst(pool.get(), {{strVariant("event"), strVariant(lit)}}));
  }
  inputs.push_back(
      std::make_shared<FieldAccessTypedExpr>(
          MAP(VARCHAR(), VARCHAR()), "params"));
  auto expr = makeSwitch(inputs, MAP(VARCHAR(), VARCHAR()));

  EGraph graph(config_);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_GT(rule.apply(graph), 0u);

  const ENode* ifNode = findNodeInClass(graph, rootId, ENode::Kind::If);
  ASSERT_NE(ifNode, nullptr);
  // THEN is map('event', x): a 2-argument map call whose second child is
  // the subject and whose first child is the shared key constant.
  const ENode* mapNode =
      findNodeInClass(graph, ifNode->children[1], ENode::Kind::Call, "map");
  ASSERT_NE(mapNode, nullptr);
  EXPECT_EQ(mapNode->children.size(), 2u);
  const auto& keyClass = graph.getClass(graph.find(mapNode->children[0]));
  bool hasEventKey = false;
  for (const auto& n : keyClass.nodes()) {
    if (n.kind == ENode::Kind::Constant && n.constantValue.has_value() &&
        !n.constantValue->isNull() &&
        n.constantValue->value<StringView>() == std::string("event")) {
      hasEventKey = true;
    }
  }
  EXPECT_TRUE(hasEventKey);
  EXPECT_NE(
      findNodeInClass(graph, mapNode->children[1], ENode::Kind::FieldAccess),
      nullptr);
  // ELSE stays the params column.
  EXPECT_NE(
      findNodeInClass(graph, ifNode->children[2], ENode::Kind::FieldAccess),
      nullptr);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInBelowThresholdKept) {
  // 7 branches < kMinSwitchToInBranches (8): the linear switch is cheap
  // enough, the rule must not fire.
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchToInSmall");

  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](
          const TypePtr& elementType,
          const std::vector<variant>& values) -> TypedExprPtr {
    return std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(elementType), values, pool.get()));
  };

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 7; ++i) {
    auto lit = makeStrConst("k" + std::to_string(i));
    inputs.push_back(makeCall("=", {makeStrCol("x"), lit}, BOOLEAN()));
    inputs.push_back(lit);
  }
  inputs.push_back(makeStrCol("fallback"));
  auto expr = makeSwitch(inputs, VARCHAR());

  EGraph graph(config_);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_EQ(rule.apply(graph), 0u);
  EXPECT_EQ(graph.getClass(graph.find(rootId)).nodes().size(), 1u);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInDisabledDoesNotFire) {
  // The rule ships ON (EGraphConfig::switchToInEnabled defaults to true);
  // an explicit config off and no --velox_optimizer_switch_to_in gflag
  // must leave the switch untouched.
  config_.switchToInEnabled = false;
  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = makeStrConst("k" + std::to_string(i));
    inputs.push_back(makeCall("=", {makeStrCol("x"), lit}, BOOLEAN()));
    inputs.push_back(lit);
  }
  inputs.push_back(makeStrCol("fallback"));
  auto expr = makeSwitch(inputs, VARCHAR());

  EGraph graph(config_);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_EQ(rule.apply(graph), 0u);
  EXPECT_EQ(graph.getClass(graph.find(rootId)).nodes().size(), 1u);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInOnByDefaultFires) {
  // The rule ships ON: a default-constructed EGraphConfig (no explicit
  // switchToInEnabled) must rewrite the equality chain.
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchToInDefault");

  EGraphConfig defaultConfig = testGraphConfig();
  ASSERT_TRUE(defaultConfig.switchToInEnabled);
  defaultConfig.callSignatureCheck = [](const auto&, const auto&) {
    return true;
  };
  defaultConfig.constantArrayFactory =
      [&pool](
          const TypePtr& elementType,
          const std::vector<variant>& values) -> TypedExprPtr {
    return std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(elementType), values, pool.get()));
  };

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = makeStrConst("k" + std::to_string(i));
    inputs.push_back(makeCall("=", {makeStrCol("x"), lit}, BOOLEAN()));
    inputs.push_back(lit);
  }
  inputs.push_back(makeStrCol("fallback"));
  auto expr = makeSwitch(inputs, VARCHAR());

  EGraph graph(defaultConfig);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_GT(rule.apply(graph), 0u);
  EXPECT_NE(findNodeInClass(graph, rootId, ENode::Kind::If), nullptr);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInMixedTemplatesDoesNotFire) {
  // One THEN map carries a different key ('other'): mixing templates would
  // break first-match semantics, the rule must leave the switch alone.
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchToInMix");

  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](
          const TypePtr& elementType,
          const std::vector<variant>& values) -> TypedExprPtr {
    return std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(elementType), values, pool.get()));
  };
  config_.callSignatureCheck = [](const std::string& name,
                                  const std::vector<TypePtr>&) {
    return name == "map" || name == "in";
  };

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = "k" + std::to_string(i);
    inputs.push_back(
        makeCall("=", {makeStrCol("x"), makeStrConst(lit)}, BOOLEAN()));
    inputs.push_back(makeMapConst(
        pool.get(),
        {{strVariant(i == 5 ? "other" : "event"), strVariant(lit)}}));
  }
  inputs.push_back(
      std::make_shared<FieldAccessTypedExpr>(
          MAP(VARCHAR(), VARCHAR()), "params"));
  auto expr = makeSwitch(inputs, MAP(VARCHAR(), VARCHAR()));

  EGraph graph(config_);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_EQ(rule.apply(graph), 0u);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInDifferentSubjectsDoesNotFire) {
  // Branch 4 tests a different column: not one equality chain.
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchToInSubj");

  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](
          const TypePtr& elementType,
          const std::vector<variant>& values) -> TypedExprPtr {
    return std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(elementType), values, pool.get()));
  };

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = makeStrConst("k" + std::to_string(i));
    inputs.push_back(
        makeCall("=", {makeStrCol(i == 4 ? "y" : "x"), lit}, BOOLEAN()));
    inputs.push_back(lit);
  }
  inputs.push_back(makeStrCol("fallback"));
  auto expr = makeSwitch(inputs, VARCHAR());

  EGraph graph(config_);
  uint32_t rootId = graph.addExpression(expr);

  EqualChainSwitchToInRule rule;
  EXPECT_EQ(rule.apply(graph), 0u);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchToInNoFactoryDoesNotFire) {
  // Without the constant-array factory the synthesized in(x, <ARRAY>)
  // cannot be materialized — the rule no-ops.
  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  config_.switchToInEnabled = true;

  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto lit = makeStrConst("k" + std::to_string(i));
    inputs.push_back(makeCall("=", {makeStrCol("x"), lit}, BOOLEAN()));
    inputs.push_back(lit);
  }
  inputs.push_back(makeStrCol("fallback"));
  auto expr = makeSwitch(inputs, VARCHAR());

  EGraph graph(config_);
  graph.addExpression(expr);
  EqualChainSwitchToInRule rule;
  EXPECT_EQ(rule.apply(graph), 0u);
}

TEST_F(CaseWhenRulesTest, equalChainSwitchRejectsNullMapAndComputedSubject) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("switchSafety");
  config_.switchToInEnabled = true;
  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  config_.constantArrayFactory =
      [&pool](const TypePtr& type, const std::vector<variant>& values) {
        return std::make_shared<ConstantTypedExpr>(
            variantArrayToVector(ARRAY(type), values, pool.get()));
      };
  for (bool nullMap : {false, true}) {
    std::vector<TypedExprPtr> inputs;
    for (int i = 0; i < 8; ++i) {
      const auto key = "k" + std::to_string(i);
      auto subject =
          nullMap ? makeStrCol("x") : makeCall("uuid", {}, VARCHAR());
      inputs.push_back(
          makeCall("equalto", {subject, makeStrConst(key)}, BOOLEAN()));
      inputs.push_back(
          nullMap ? std::make_shared<ConstantTypedExpr>(
                        BaseVector::createNullConstant(
                            MAP(VARCHAR(), VARCHAR()), 1, pool.get()))
                  : makeStrConst(key));
    }
    EGraph graph(config_);
    graph.addExpression(makeSwitch(
        inputs,
        nullMap ? TypePtr(MAP(VARCHAR(), VARCHAR())) : TypePtr(VARCHAR())));
    EqualChainSwitchToInRule rule;
    EXPECT_EQ(rule.apply(graph), 0u);
  }
}

TEST_F(
    CaseWhenRulesTest,
    equalityChainRejectsUnsupportedPredicatesAndTemplates) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("chainRejection");
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](const TypePtr& type, const std::vector<variant>& values) {
        return std::make_shared<ConstantTypedExpr>(
            variantArrayToVector(ARRAY(type), values, pool.get()));
      };
  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  for (int mode = 0; mode < 7; ++mode) {
    SCOPED_TRACE(mode);
    std::vector<TypedExprPtr> inputs;
    for (int i = 0; i < 8; ++i) {
      auto literal = makeStrConst("k" + std::to_string(i));
      TypedExprPtr subject = mode == 5 ? makeCol("number") : makeStrCol("x");
      TypedExprPtr key = literal, thenArm = literal;
      if (i == 3) {
        if (mode == 1)
          subject = makeStrConst("constant");
        if (mode == 2)
          key = makeStrCol("other");
        if (mode == 3)
          key = std::make_shared<ConstantTypedExpr>(
              VARCHAR(), variant::null(TypeKind::VARCHAR));
        if (mode == 4)
          key = makeConst(3);
        if (mode == 5)
          subject = makeCol("number");
        if (mode == 6)
          thenArm = makeStrConst("wrong");
      }
      inputs.push_back(
          mode == 0 && i == 3 ? makeCol("condition", BOOLEAN())
                              : makeCall("equalto", {subject, key}, BOOLEAN()));
      inputs.push_back(thenArm);
    }
    inputs.push_back(makeStrCol("fallback"));
    EGraph graph(config_);
    graph.addExpression(makeSwitch(inputs, VARCHAR()));
    EqualChainSwitchToInRule rule;
    EXPECT_EQ(rule.apply(graph), 0u);
  }
}

TEST_F(CaseWhenRulesTest, equalityChainRejectsNonmatchingConstantContainers) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("mapRejection");
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](const TypePtr& type, const std::vector<variant>& values) {
        return std::make_shared<ConstantTypedExpr>(
            variantArrayToVector(ARRAY(type), values, pool.get()));
      };
  for (int mode = 0; mode < 7; ++mode) {
    SCOPED_TRACE(mode);
    config_.callSignatureCheck = [mode](const std::string& name, const auto&) {
      return name == "in" || mode != 6;
    };
    std::vector<TypedExprPtr> inputs;
    TypePtr resultType;
    for (int i = 0; i < 8; ++i) {
      const auto key = "k" + std::to_string(i);
      TypedExprPtr thenArm;
      if (mode == 0) {
        thenArm = std::make_shared<ConstantTypedExpr>(variantArrayToVector(
            ARRAY(VARCHAR()), {strVariant(key)}, pool.get()));
      } else if (mode == 1) {
        auto keys =
            BaseVector::create<FlatVector<int64_t>>(BIGINT(), 1, pool.get());
        keys->set(0, i);
        auto values = BaseVector::create<FlatVector<StringView>>(
            VARCHAR(), 1, pool.get());
        values->set(0, StringView(key));
        auto offsets = allocateOffsets(1, pool.get());
        auto sizes = allocateSizes(1, pool.get());
        sizes->asMutable<vector_size_t>()[0] = 1;
        thenArm =
            std::make_shared<ConstantTypedExpr>(std::make_shared<MapVector>(
                pool.get(),
                MAP(BIGINT(), VARCHAR()),
                nullptr,
                1,
                offsets,
                sizes,
                keys,
                values));
      } else {
        std::vector<std::pair<variant, variant>> entries;
        if (mode != 2)
          entries.emplace_back(strVariant("event"), strVariant(key));
        if (mode == 3)
          entries.emplace_back(strVariant("extra"), strVariant(key));
        thenArm = makeMapConst(pool.get(), entries);
        if (mode == 4 || mode == 5) {
          const auto* constant =
              dynamic_cast<const ConstantTypedExpr*>(thenArm.get());
          const auto* map =
              constant->valueVector()->wrappedVector()->as<MapVector>();
          (mode == 4 ? map->mapKeys() : map->mapValues())->setNull(0, true);
        }
      }
      resultType = thenArm->type();
      inputs.push_back(
          makeCall("equalto", {makeStrCol("x"), makeStrConst(key)}, BOOLEAN()));
      inputs.push_back(thenArm);
    }
    inputs.push_back(
        std::make_shared<ConstantTypedExpr>(
            resultType, variant::null(resultType->kind())));
    EGraph graph(config_);
    graph.addExpression(makeSwitch(inputs, resultType));
    EqualChainSwitchToInRule rule;
    EXPECT_EQ(rule.apply(graph), 0u);
  }
}

TEST_F(CaseWhenRulesTest, equalityChainRejectsIncompleteScalarAndMapNodes) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("incompleteChain");
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](const TypePtr& type, const std::vector<variant>& values) {
        return std::make_shared<ConstantTypedExpr>(
            variantArrayToVector(ARRAY(type), values, pool.get()));
      };
  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  for (int mode = 0; mode < 2; ++mode) {
    EGraph graph(config_);
    auto subject = graph.addExpression(makeStrCol("x"));
    std::vector<uint32_t> children;
    for (int i = 0; i < 8; ++i) {
      auto key = graph.addExpression(makeStrConst("k" + std::to_string(i)));
      if (mode == 0 && i == 3) {
        auto arrayType = ARRAY(VARCHAR());
        graph.getClassMutable(key) = EClass(key, arrayType);
        ENode unsupportedKey(ENode::Kind::Constant, arrayType, "", {});
        unsupportedKey.constantValue = variant::array({strVariant("k3")});
        graph.getClassMutable(key).addNode(unsupportedKey);
      }
      auto condition = graph.canonicalize(
          ENode(ENode::Kind::Call, BOOLEAN(), "equalto", {subject, key}));
      children.push_back(condition);
      if (mode == 1 && i == 0) {
        ENode incomplete(
            ENode::Kind::Constant, MAP(VARCHAR(), VARCHAR()), "", {});
        incomplete.originalExpr = makeStrCol("not_a_constant");
        children.push_back(graph.canonicalize(incomplete));
      } else
        children.push_back(key);
    }
    graph.canonicalize(
        ENode(ENode::Kind::Switch, VARCHAR(), "switch", children));
    EqualChainSwitchToInRule rule;
    EXPECT_EQ(rule.apply(graph), 0u);
  }
}

TEST_F(
    CaseWhenRulesTest,
    equalityChainHandlesPendingCongruenceAndNodeOverflow) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("chainCongruence");
  config_.switchToInEnabled = true;
  config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
  std::map<std::string, TypedExprPtr> arrays;
  config_.constantArrayFactory =
      [&pool, &arrays](
          const TypePtr& type,
          const std::vector<variant>& values) -> TypedExprPtr {
    std::string key;
    for (const auto& value : values)
      key += value.value<StringView>() + ";";
    auto it = arrays.find(key);
    if (it != arrays.end())
      return it->second;
    auto array = std::make_shared<ConstantTypedExpr>(
        variantArrayToVector(ARRAY(type), values, pool.get()));
    arrays.emplace(key, array);
    return array;
  };
  auto chain = [](const std::string& subject,
                  const std::string& prefix,
                  TypedExprPtr fallback) {
    std::vector<TypedExprPtr> inputs;
    for (int i = 0; i < 8; ++i) {
      auto literal = makeStrConst(prefix + std::to_string(i));
      inputs.push_back(
          makeCall("equalto", {makeStrCol(subject), literal}, BOOLEAN()));
      inputs.push_back(literal);
    }
    inputs.push_back(std::move(fallback));
    return makeSwitch(inputs, VARCHAR());
  };
  auto inner = chain("y", "inner", makeStrCol("fallback"));
  auto outer = chain("x", "outer", inner);
  EGraph graph(config_);
  auto first = graph.addExpression(outer);
  std::vector<variant> values;
  for (int i = 0; i < 8; ++i)
    values.push_back(strVariant("inner" + std::to_string(i)));
  auto array = config_.constantArrayFactory(VARCHAR(), values);
  auto arrayId = graph.addExpression(array);
  auto subjectId = graph.addExpression(makeStrCol("y"));
  auto predicateId = graph.canonicalize(
      ENode(ENode::Kind::Call, BOOLEAN(), "in", {subjectId, arrayId}));
  auto fallbackId = graph.addExpression(makeStrCol("fallback"));
  auto innerIf = graph.canonicalize(ENode(
      ENode::Kind::If, VARCHAR(), "if", {predicateId, subjectId, fallbackId}));
  ENode sibling = graph.getClass(first).nodes()[0];
  sibling.children.back() = innerIf;
  auto second = graph.canonicalize(sibling);
  EqualChainSwitchToInRule rule;
  EXPECT_GT(rule.apply(graph), 0u);
  EXPECT_EQ(graph.find(first), graph.find(second));

  config_.maxTotalNodes = 18;
  EGraph limited(config_);
  auto root = limited.addExpression(chain("x", "limit", makeStrCol("x")));
  auto subject = limited.addExpression(makeStrCol("x"));
  ASSERT_EQ(limited.numNodes(), 18u);
  EXPECT_EQ(rule.apply(limited), 0u);
  EXPECT_TRUE(limited.overflowed());
  EXPECT_NE(limited.find(root), limited.find(subject));
}

TEST_F(CaseWhenRulesTest, equalityChainPropagatesSignatureCallbackErrors) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("signatureError");
  config_.switchToInEnabled = true;
  config_.constantArrayFactory =
      [&pool](const TypePtr& type, const std::vector<variant>& values) {
        return std::make_shared<ConstantTypedExpr>(
            variantArrayToVector(ARRAY(type), values, pool.get()));
      };
  config_.callSignatureCheck = [](const std::string& name, const auto&) {
    if (name == "map")
      throw std::runtime_error("signature resolver failed");
    return true;
  };
  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto key = "k" + std::to_string(i);
    inputs.push_back(
        makeCall("equalto", {makeStrCol("x"), makeStrConst(key)}, BOOLEAN()));
    inputs.push_back(
        makeMapConst(pool.get(), {{strVariant("event"), strVariant(key)}}));
  }
  EGraph graph(config_);
  auto root =
      graph.addExpression(makeSwitch(inputs, MAP(VARCHAR(), VARCHAR())));
  EqualChainSwitchToInRule rule;
  EXPECT_THROW(rule.apply(graph), std::runtime_error);
  EXPECT_EQ(graph.getClass(graph.find(root)).nodes().size(), 1u);
}
