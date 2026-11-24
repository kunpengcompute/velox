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

#include "velox/functions/sparksql/tests/SparkFunctionBaseTest.h"
#include "velox/optimizer/ExpressionOptimizer.h"

namespace facebook::velox::functions::sparksql::test {
namespace {

class SwitchLookupExecutionTest : public SparkFunctionBaseTest {
 protected:
  static core::TypedExprPtr literal(const std::string& value) {
    return std::make_shared<core::ConstantTypedExpr>(VARCHAR(), variant(value));
  }

  core::TypedExprPtr expression(bool withElse) {
    const auto type = TypePtr(MAP(VARCHAR(), VARCHAR()));
    auto subject =
        std::make_shared<core::FieldAccessTypedExpr>(VARCHAR(), "c0");
    std::vector<core::TypedExprPtr> inputs;
    // The real plan has 319 branches. Include long strings, the empty key,
    // and a duplicate matching the same result template.
    for (int i = 0; i < 320; ++i) {
      const auto key = i == 0
          ? std::string("")
          : "long_event_name_" + std::to_string(i == 319 ? 1 : i);
      inputs.push_back(
          std::make_shared<core::CallTypedExpr>(
              BOOLEAN(),
              std::vector<core::TypedExprPtr>{subject, literal(key)},
              "equalto"));
      inputs.push_back(
          std::make_shared<core::ConstantTypedExpr>(
              makeMapVector<std::string, std::string>({{{"event", key}}})));
    }
    if (withElse) {
      inputs.push_back(
          std::make_shared<core::FieldAccessTypedExpr>(type, "c1"));
    }
    return std::make_shared<core::CallTypedExpr>(
        type, std::move(inputs), "switch");
  }

  static bool contains(
      const std::shared_ptr<exec::Expr>& expr,
      const std::string& name) {
    if (expr->name() == name) {
      return true;
    }
    for (const auto& child : expr->inputs()) {
      if (contains(child, name)) {
        return true;
      }
    }
    return false;
  }

  void check(bool withElse, bool cacheEnabled) {
    const auto expr = expression(withElse);
    auto subject = makeNullableFlatVector<std::string>(
        {"",
         "long_event_name_1",
         "long_event_name_318",
         "missing",
         std::nullopt});
    VectorPtr fallback = makeMapVector<std::string, std::string>(
        {{{"fallback", "0"}},
         {{"fallback", "1"}},
         {{"fallback", "2"}},
         {{"fallback", "3"}},
         {{"fallback", "4"}}});
    auto data = makeRowVector({subject, fallback});
    queryCtx_->testingOverrideConfigUnsafe(
        {{core::QueryConfig::kOptimizerEnabled, "false"},
         {core::QueryConfig::kEnableExpressionEvaluationCache,
          cacheEnabled ? "true" : "false"}});
    exec::ExprSet baseline({expr}, &execCtx_);
    queryCtx_->testingOverrideConfigUnsafe(
        {{core::QueryConfig::kOptimizerEnabled, "true"},
         {core::QueryConfig::kOptimizerSwitchToInEnabled, "true"},
         {core::QueryConfig::kEnableExpressionEvaluationCache,
          cacheEnabled ? "true" : "false"}});
    exec::ExprSet optimized({expr}, &execCtx_);
    ASSERT_TRUE(contains(optimized.exprs()[0], "in"));
    // Reuse ExprSets so the lookup test also exercises the warmed map cache.
    for (int batch = 0; batch < 3; ++batch) {
      auto expected = evaluate(baseline, data);
      auto actual = evaluate(optimized, data);
      ::facebook::velox::test::assertEqualVectors(expected, actual);
    }
    // Selected rows and dictionary-encoded input, including a NULL key.
    auto indices = allocateIndices(5, pool());
    for (int i = 0; i < 5; ++i) {
      indices->asMutable<vector_size_t>()[i] = 4 - i;
    }
    auto dictionaryData = makeRowVector(
        {BaseVector::wrapInDictionary(nullptr, indices, 5, subject), fallback});
    SelectivityVector selected(5, true);
    selected.setValid(1, false);
    selected.updateBounds();
    auto expected = evaluate(baseline, dictionaryData, selected);
    auto actual = evaluate(optimized, dictionaryData, selected);
    selected.applyToSelected([&](vector_size_t row) {
      EXPECT_TRUE(expected->equalValueAt(actual.get(), row, row));
    });
    // A constant NULL subject and NULL fallbacks must retain CASE semantics.
    fallback = BaseVector::createNullConstant(fallback->type(), 5, pool());
    auto nullData = makeRowVector(
        {BaseVector::createNullConstant(VARCHAR(), 5, pool()), fallback});
    ::facebook::velox::test::assertEqualVectors(
        evaluate(baseline, nullData), evaluate(optimized, nullData));
  }
};

TEST_F(SwitchLookupExecutionTest, customerMapTemplate) {
  for (bool withElse : {false, true}) {
    for (bool cacheEnabled : {false, true}) {
      check(withElse, cacheEnabled);
    }
  }
}

} // namespace
} // namespace facebook::velox::functions::sparksql::test
