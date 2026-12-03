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
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>

#include <gflags/gflags.h>
#include <gtest/gtest.h>

#include "velox/common/base/Exceptions.h"
#include "velox/common/memory/Memory.h"
#include "velox/optimizer/CaseWhenRules.h"
#include "velox/optimizer/ExpressionOptimizer.h"
#include "velox/optimizer/RewriteRule.h"
#include "velox/optimizer/tests/OptimizerTestConfig.h"
#include "velox/vector/VariantToVector.h"

DECLARE_bool(velox_optimizer_enabled);

using namespace facebook::velox;
using namespace facebook::velox::core;
using namespace facebook::velox::optimizer;

namespace {
TypedExprPtr equalityCase(
    TypedExprPtr subject =
        std::make_shared<FieldAccessTypedExpr>(VARCHAR(), "x"),
    TypedExprPtr fallback =
        std::make_shared<ConstantTypedExpr>(VARCHAR(), variant("other"))) {
  std::vector<TypedExprPtr> inputs;
  for (int i = 0; i < 8; ++i) {
    auto literal = std::make_shared<ConstantTypedExpr>(
        VARCHAR(), variant("key_" + std::to_string(i)));
    inputs.push_back(
        std::make_shared<CallTypedExpr>(
            BOOLEAN(), std::vector<TypedExprPtr>{subject, literal}, "equalto"));
    inputs.push_back(literal);
  }
  inputs.push_back(std::move(fallback));
  return std::make_shared<CallTypedExpr>(
      VARCHAR(), std::move(inputs), "switch");
}

class CountingRule : public RewriteRule {
 public:
  explicit CountingRule(size_t& calls) : calls_(calls) {}
  std::string name() const override {
    return "TestCountingRule";
  }
  size_t apply(EGraph&) override {
    ++calls_;
    return 0;
  }

 private:
  size_t& calls_;
};

class ActionRule : public RewriteRule {
 public:
  explicit ActionRule(std::function<size_t(EGraph&)> action)
      : action_(std::move(action)) {}
  std::string name() const override {
    return "TestActionRule";
  }
  size_t apply(EGraph& graph) override {
    return action_(graph);
  }

 private:
  std::function<size_t(EGraph&)> action_;
};

std::unique_ptr<RewriteRule>
replacementRule(ENode::Kind kind, std::string name, ENode replacement) {
  return std::make_unique<ActionRule>(
      [kind,
       name = std::move(name),
       replacement = std::move(replacement),
       applied = false](EGraph& graph) mutable -> size_t {
        if (applied) {
          return 0;
        }
        for (uint32_t id = 0; id < graph.numClasses(); ++id) {
          for (const auto& node : graph.getClass(id).nodes()) {
            if (node.kind == kind && node.name == name) {
              applied = true;
              const auto alternative = graph.canonicalize(replacement);
              graph.merge(id, alternative);
              return 1;
            }
          }
        }
        return 0;
      });
}

template <typename Error>
void expectRuleFailure(std::function<size_t(EGraph&)> action) {
  ExpressionOptimizer optimizer(testGraphConfig());
  optimizer.registerRule(std::make_unique<ActionRule>(std::move(action)));
  EXPECT_THROW(optimizer.optimize(equalityCase()), Error);
}

TEST(ExpressionOptimizerTest, emptyPassPreservesCaseLambdaAndUnknownCall) {
  const auto expression = equalityCase();
  const auto lambda =
      std::make_shared<LambdaTypedExpr>(ROW({"x"}, {VARCHAR()}), expression);
  const auto unknown = std::make_shared<CallTypedExpr>(
      VARCHAR(), std::vector<TypedExprPtr>{}, "unknown_udf");
  ExpressionOptimizer optimizer;
  EXPECT_FALSE(optimizer.hasActiveRules());
  EXPECT_EQ(optimizer.optimize(expression), expression);
  EXPECT_EQ(optimizer.optimize(lambda), lambda);
  EXPECT_EQ(optimizer.optimize(unknown), unknown);
  EXPECT_EQ(optimizer.optimize(nullptr), nullptr);
}

TEST(ExpressionOptimizerTest, batchPreservesSharedPointersAndNullEntries) {
  const auto expression = equalityCase();
  const std::vector<TypedExprPtr> inputs{expression, expression, nullptr};
  ExpressionOptimizer optimizer;
  EXPECT_EQ(optimizer.optimize(inputs), inputs);
}

TEST(ExpressionOptimizerTest, masterSwitchBypassesRegisteredRules) {
  gflags::FlagSaver flags;
  FLAGS_velox_optimizer_enabled = false;
  size_t calls = 0;
  EGraphConfig config;
  config.functionDeterminismCheck = [](const auto&, const auto&, const auto&) {
    return true;
  };
  ExpressionOptimizer optimizer(config);
  optimizer.registerRule(std::make_unique<CountingRule>(calls));
  EXPECT_FALSE(optimizer.hasActiveRules());
  const auto expression = equalityCase();
  EXPECT_EQ(optimizer.optimize(expression), expression);
  EXPECT_EQ(calls, 0);
}

TEST(
    ExpressionOptimizerTest,
    registeredRuleIsAppliedAndCheaperResultExtracted) {
  gflags::FlagSaver flags;
  FLAGS_velox_optimizer_enabled = true;
  const auto expression = std::make_shared<CallTypedExpr>(
      BIGINT(),
      std::vector<TypedExprPtr>{
          std::make_shared<ConstantTypedExpr>(BIGINT(), variant(int64_t{1})),
          std::make_shared<ConstantTypedExpr>(BIGINT(), variant(int64_t{2}))},
      "add");
  ENode folded(ENode::Kind::Constant, BIGINT(), "", {});
  folded.constantValue = variant(int64_t{3});
  ExpressionOptimizer optimizer(testGraphConfig());
  optimizer.registerRule(replacementRule(ENode::Kind::Call, "add", folded));
  ASSERT_TRUE(optimizer.hasActiveRules());
  const auto result = optimizer.optimize(expression);
  ASSERT_NE(result, expression);
  const auto* constant = dynamic_cast<const ConstantTypedExpr*>(result.get());
  ASSERT_NE(constant, nullptr);
  EXPECT_EQ(constant->type(), BIGINT());
  EXPECT_EQ(constant->value().value<int64_t>(), 3);
}

TEST(ExpressionOptimizerTest, mergeOnlyRuleExtractsCheaperExistingExpression) {
  gflags::FlagSaver flags;
  FLAGS_velox_optimizer_enabled = true;
  const auto value = std::make_shared<FieldAccessTypedExpr>(BIGINT(), "x");
  const auto expression = std::make_shared<CallTypedExpr>(
      BIGINT(), std::vector<TypedExprPtr>{value, value}, "coalesce");
  size_t calls = 0;
  ExpressionOptimizer optimizer(testGraphConfig());
  optimizer.registerRule(
      std::make_unique<ActionRule>(
          [&calls, applied = false](EGraph& graph) mutable -> size_t {
            ++calls;
            if (!applied) {
              for (uint32_t id = 0; id < graph.numClasses(); ++id) {
                for (const auto& node : graph.getClass(id).nodes()) {
                  if (node.kind == ENode::Kind::Call &&
                      node.name == "coalesce") {
                    const auto child = node.children[0];
                    applied = true;
                    graph.merge(id, child);
                    return 0; // Existing classes only; no new e-nodes.
                  }
                }
              }
            }
            return 0;
          }));
  const auto result = optimizer.optimize(expression);
  const auto* field = dynamic_cast<const FieldAccessTypedExpr*>(result.get());
  ASSERT_NE(field, nullptr);
  EXPECT_EQ(field->name(), "x");
  EXPECT_EQ(calls, 2); // The merge must permit a follow-up saturation pass.
}

TEST(ExpressionOptimizerTest, vectorConstantsWithoutOriginalRetainValues) {
  memory::MemoryManager::testingSetInstance({});
  auto pool = memory::memoryManager()->addLeafPool("enodeOwnedVectorConst");
  const auto check = [&](const auto& vectorFor) {
    auto first = std::make_shared<ConstantTypedExpr>(vectorFor(1));
    auto second = std::make_shared<ConstantTypedExpr>(vectorFor(2));
    const std::weak_ptr<const ITypedExpr> firstOwner = first;
    const std::weak_ptr<const ITypedExpr> secondOwner = second;
    const auto firstNode = ENode::fromTypedExpr(*first, {});
    const auto secondNode = ENode::fromTypedExpr(*second, {});
    ASSERT_NE(firstNode.originalExpr, nullptr);
    ASSERT_NE(secondNode.originalExpr, nullptr);
    EXPECT_FALSE(firstNode == secondNode);
    EGraph graph;
    const auto firstId = graph.canonicalize(firstNode);
    const auto secondId = graph.canonicalize(secondNode);
    EXPECT_NE(firstId, secondId);
    first.reset();
    second.reset();
    EXPECT_TRUE(firstOwner.expired());
    EXPECT_TRUE(secondOwner.expired());
    for (const auto& [id, value] : std::vector<std::pair<uint32_t, int64_t>>{
             {firstId, 1}, {secondId, 2}}) {
      const auto result = graph.extractBest(id, CostModel{});
      const auto* constant =
          dynamic_cast<const ConstantTypedExpr*>(result.get());
      ASSERT_NE(constant, nullptr);
      ASSERT_TRUE(constant->hasValueVector());
      EXPECT_FALSE(constant->valueVector()->isNullAt(0));
      const auto expected = vectorFor(value);
      EXPECT_TRUE(constant->valueVector()->equalValueAt(expected.get(), 0, 0));
    }
  };
  const auto arrayFor = [&](int64_t value) {
    return variantArrayToVector(ARRAY(BIGINT()), {variant(value)}, pool.get());
  };
  check(arrayFor);
  check([&](int64_t value) {
    const auto keys = arrayFor(1);
    const auto values = arrayFor(value);
    return std::make_shared<MapVector>(
        pool.get(),
        MAP(BIGINT(), BIGINT()),
        nullptr,
        1,
        keys->offsets(),
        keys->sizes(),
        keys->elements(),
        values->elements());
  });
}

TEST(
    ExpressionOptimizerTest,
    unselectedUnsupportedAlternativeIsNotReconstructed) {
  gflags::FlagSaver flags;
  FLAGS_velox_optimizer_enabled = true;
  ExpressionOptimizer optimizer(testGraphConfig());
  optimizer.registerRule(replacementRule(
      ENode::Kind::Switch,
      "switch",
      ENode(ENode::Kind::Lambda, VARCHAR(), "test_unsupported", {})));
  ENode cheaper(ENode::Kind::Constant, VARCHAR(), "", {});
  cheaper.constantValue = variant("selected");
  optimizer.registerRule(
      replacementRule(ENode::Kind::Switch, "switch", cheaper));
  const auto result = optimizer.optimize(equalityCase());
  const auto* constant = dynamic_cast<const ConstantTypedExpr*>(result.get());
  ASSERT_NE(constant, nullptr);
  EXPECT_EQ(constant->value(), variant("selected"));
}

TEST(ExpressionOptimizerTest, unsupportedReconstructionReturnsOriginal) {
  gflags::FlagSaver flags;
  FLAGS_velox_optimizer_enabled = true;
  ExpressionOptimizer optimizer(testGraphConfig());
  // Force the extractor's explicitly unsupported Lambda path with a cheaper
  // test-only alternative; the input itself remains a supported CASE tree.
  optimizer.registerRule(replacementRule(
      ENode::Kind::Switch,
      "switch",
      ENode(ENode::Kind::Lambda, VARCHAR(), "test_unsupported", {})));
  const auto expression = equalityCase();
  EXPECT_EQ(optimizer.optimize(expression), expression);
}

TEST(ExpressionOptimizerTest, callbackAndResourceErrorsPropagate) {
  gflags::FlagSaver flags;
  FLAGS_velox_optimizer_enabled = true;
  auto config = testGraphConfig();
  config.functionDeterminismCheck =
      [](const auto&, const auto&, const auto&) -> bool {
    throw std::runtime_error("metadata failed");
  };
  size_t calls = 0;
  ExpressionOptimizer optimizer(config);
  optimizer.registerRule(std::make_unique<CountingRule>(calls));
  EXPECT_THROW(optimizer.optimize(equalityCase()), std::runtime_error);
  EXPECT_EQ(calls, 0);
  expectRuleFailure<std::runtime_error>([](EGraph&) -> size_t {
    throw std::runtime_error("rule callback failed");
  });
  expectRuleFailure<std::bad_alloc>(
      [](EGraph&) -> size_t { throw std::bad_alloc(); });
  expectRuleFailure<VeloxRuntimeError>(
      [](EGraph&) -> size_t { VELOX_FAIL("rule invariant failed"); });
  // Even an UNSUPPORTED exception from a callback is outside the narrow
  // reconstruction fallback boundary.
  expectRuleFailure<VeloxUserError>(
      [](EGraph&) -> size_t { VELOX_UNSUPPORTED("rule callback declined"); });
  // A malformed, cheap test-only Input wins extraction, then fails its
  // childless-node invariant inside the reconstruction fallback boundary.
  ExpressionOptimizer invalidInputOptimizer(testGraphConfig());
  invalidInputOptimizer.registerRule(replacementRule(
      ENode::Kind::Switch,
      "switch",
      ENode(ENode::Kind::Input, VARCHAR(), "", {0})));
  EXPECT_THROW(
      invalidInputOptimizer.optimize(equalityCase()), VeloxRuntimeError);
}

TypedExprPtr column(const std::string& name) {
  return std::make_shared<FieldAccessTypedExpr>(VARCHAR(), name);
}
TypedExprPtr call(
    const std::string& name,
    std::vector<TypedExprPtr> children,
    const TypePtr& type = VARCHAR()) {
  return std::make_shared<CallTypedExpr>(type, std::move(children), name);
}
TypedExprPtr lookupCase(
    TypedExprPtr fallback = column("fallback"),
    TypedExprPtr subject = column("x")) {
  return equalityCase(std::move(subject), std::move(fallback));
}

bool containsCall(const TypedExprPtr& expression, const std::string& name) {
  if (const auto* node = dynamic_cast<const CallTypedExpr*>(expression.get())) {
    if (node->name() == name) {
      return true;
    }
  }
  for (const auto& child : expression->inputs()) {
    if (containsCall(child, name)) {
      return true;
    }
  }
  return false;
}

class SwitchToInOptimizerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    FLAGS_velox_optimizer_enabled = true;
    memory::MemoryManager::testingSetInstance({});
    pool_ = memory::memoryManager()->addLeafPool("equalChainPipeline");
    config_ = testGraphConfig();
    config_.callSignatureCheck = [](const auto&, const auto&) { return true; };
    config_.constantArrayFactory =
        [this](const TypePtr& type, const std::vector<variant>& values) {
          return std::make_shared<ConstantTypedExpr>(
              variantArrayToVector(ARRAY(type), values, pool_.get()));
        };
  }
  ExpressionOptimizer makeOptimizer() const {
    ExpressionOptimizer optimizer(config_);
    optimizer.registerRule(std::make_unique<EqualChainSwitchToInRule>());
    return optimizer;
  }

  gflags::FlagSaver flags_;
  std::shared_ptr<memory::MemoryPool> pool_;
  EGraphConfig config_;
};

TEST_F(SwitchToInOptimizerTest, identityChainIsSelectedThroughPipeline) {
  const auto expression = lookupCase();
  auto optimizer = makeOptimizer();
  const auto result = optimizer.optimize(expression);
  ASSERT_NE(result, nullptr);
  EXPECT_TRUE(containsCall(result, "in"));
  EXPECT_FALSE(containsCall(result, "switch"));
  EXPECT_EQ(result->type(), expression->type());
}

TEST_F(SwitchToInOptimizerTest, explicitInputColumnsKeepTheirBinding) {
  const auto schema = ROW({"x", "fallback"}, {VARCHAR(), VARCHAR()});
  const auto input = std::make_shared<InputTypedExpr>(schema);
  const auto subject =
      std::make_shared<FieldAccessTypedExpr>(VARCHAR(), input, "x");
  const auto fallback =
      std::make_shared<FieldAccessTypedExpr>(VARCHAR(), input, "fallback");
  const auto result = makeOptimizer().optimize(lookupCase(fallback, subject));
  ASSERT_TRUE(containsCall(result, "in"));
  const auto* rewritten = dynamic_cast<const CallTypedExpr*>(result.get());
  ASSERT_NE(rewritten, nullptr);
  ASSERT_EQ(rewritten->inputs().size(), 3);
  const auto* field =
      dynamic_cast<const FieldAccessTypedExpr*>(rewritten->inputs()[1].get());
  ASSERT_NE(field, nullptr);
  EXPECT_TRUE(field->isInputColumn());
  ASSERT_EQ(field->inputs().size(), 1);
  EXPECT_NE(
      dynamic_cast<const InputTypedExpr*>(field->inputs()[0].get()), nullptr);
  EXPECT_EQ(field->inputs()[0]->type(), schema);
}

TEST_F(SwitchToInOptimizerTest, ruleAndGlobalSwitchDisableRewriting) {
  const auto expression = lookupCase();
  config_.switchToInEnabled = false;
  EXPECT_EQ(makeOptimizer().optimize(expression), expression);
  config_.switchToInEnabled = true;
  FLAGS_velox_optimizer_enabled = false;
  EXPECT_EQ(makeOptimizer().optimize(expression), expression);
}

TEST_F(SwitchToInOptimizerTest, ordinaryExpressionsAndNullRootsPassThrough) {
  const auto expression = call("lower", {column("x")});
  auto optimizer = makeOptimizer();
  EXPECT_EQ(optimizer.optimize(expression), expression);
  EXPECT_EQ(optimizer.optimize(nullptr), nullptr);
  const auto results =
      optimizer.optimize(std::vector<TypedExprPtr>{expression, nullptr});
  ASSERT_EQ(results.size(), 2);
  EXPECT_EQ(results[0], expression);
  EXPECT_EQ(results[1], nullptr);
}

TEST_F(SwitchToInOptimizerTest, lambdaAndUnknownMetadataStayOpaque) {
  const auto expression = lookupCase();
  const auto lambda = std::make_shared<LambdaTypedExpr>(
      ROW(std::vector<std::string>{"x"}, std::vector<TypePtr>{VARCHAR()}),
      expression);
  EXPECT_EQ(makeOptimizer().optimize(lambda), lambda);
  config_.functionDeterminismCheck = [](const std::string& name,
                                        const std::vector<TypePtr>& inputs,
                                        const TypePtr& result) {
    return name != "unresolved_udf" &&
        testFunctionIsDeterministic(name, inputs, result);
  };
  const auto unknown = lookupCase(call("unresolved_udf", {}));
  EXPECT_EQ(makeOptimizer().optimize(unknown), unknown);
  const auto volatileFallback = lookupCase(call("uuid", {}));
  EXPECT_EQ(makeOptimizer().optimize(volatileFallback), volatileFallback);
}

TEST_F(SwitchToInOptimizerTest, nodeOverflowReturnsOriginalExpression) {
  config_.maxTotalNodes = 3;
  const auto expression = lookupCase();
  EXPECT_EQ(makeOptimizer().optimize(expression), expression);
}

TEST_F(SwitchToInOptimizerTest, missingArrayFactoryCannotProduceInvalidIn) {
  config_.constantArrayFactory = nullptr;
  const auto expression = lookupCase();
  const auto result = makeOptimizer().optimize(expression);
  ASSERT_NE(result, nullptr);
  EXPECT_FALSE(containsCall(result, "in"));
  EXPECT_EQ(result->toString(), expression->toString());
}
} // namespace
