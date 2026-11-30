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
/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */

#include <gtest/gtest.h>

#include "adapters/velox/TaperHashTable.h"
#include "velox/common/memory/Memory.h"
#include "velox/vector/FlatVector.h"

namespace facebook::velox::exec {
namespace {

class SubOpTaperHashJoinTest : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    memory::MemoryManager::testingSetInstance({});
  }

  RowVectorPtr data(const std::vector<std::optional<int64_t>>& keys) {
    // A complex key forces kHash, independently of value-ID cardinality.
    auto batch = BaseVector::create<RowVector>(
        ROW({"key", "payload"}, {ROW({"value"}, {BIGINT()}), BIGINT()}),
        keys.size(),
        pool_.get());
    auto* nested = batch->childAt(0)->as<RowVector>();
    auto* values = nested->childAt(0)->as<FlatVector<int64_t>>();
    auto* payload = batch->childAt(1)->as<FlatVector<int64_t>>();
    for (vector_size_t i = 0; i < keys.size(); ++i) {
      nested->setNull(i, !keys[i].has_value());
      values->set(i, keys[i].value_or(0));
      payload->set(i, i);
    }
    return batch;
  }

  template <bool ignoreNullKeys>
  std::unique_ptr<HashTable<ignoreNullKeys>> table(
      const RowVectorPtr& batch,
      bool enabled = true,
      bool duplicates = true) {
    std::vector<std::unique_ptr<VectorHasher>> hashers;
    hashers.push_back(
        std::make_unique<VectorHasher>(batch->childAt(0)->type(), 0));
    auto result =
        omni::subop::velox::TaperJoinHashTable<ignoreNullKeys>::createForJoin(
            std::move(hashers),
            {BIGINT()},
            duplicates,
            true,
            1000,
            pool_.get());
    result->setTaperEnabled(enabled);
    SelectivityVector selected(batch->size());
    auto& hasher = result->hashers()[0];
    hasher->decode(*batch->childAt(0), selected);
    if (result->hashMode() != BaseHashTable::HashMode::kHash) {
      raw_vector<uint64_t> hashes(batch->size());
      hasher->computeValueIds(selected, hashes);
    }
    DecodedVector key(*batch->childAt(0));
    DecodedVector payload(*batch->childAt(1));
    for (vector_size_t i = 0; i < batch->size(); ++i) {
      if (ignoreNullKeys && key.isNullAt(i)) {
        continue;
      }
      auto* row = result->rows()->newRow();
      result->rows()->store(key, i, row, 0);
      result->rows()->store(payload, i, row, 1);
    }
    return result;
  }

  // Use tiny result batches to exercise continuation inside duplicate vectors.
  std::vector<int32_t> probe(
      BaseHashTable& table,
      const RowVectorPtr& batch,
      const std::vector<vector_size_t>& selected,
      bool includeMisses = false) {
    SelectivityVector rows(batch->size(), false);
    for (auto row : selected) {
      rows.setValid(row, true);
    }
    rows.updateBounds();
    HashLookup lookup(table.hashers());
    table.prepareForJoinProbe(lookup, batch, rows, true);
    table.joinProbe(lookup);
    BaseHashTable::JoinResultIterator iterator(
        {}, sizeof(int64_t), sizeof(int64_t));
    iterator.reset(lookup);
    std::vector<int32_t> counts(batch->size());
    vector_size_t input[2];
    char* hits[2];
    while (!iterator.atEnd()) {
      const auto count = table.listJoinResults(
          iterator,
          includeMisses,
          folly::Range(input, 2),
          folly::Range(hits, 2),
          1024);
      for (int32_t i = 0; i < count; ++i) {
        if (hits[i]) {
          ++counts[input[i]];
          table.rows()->setProbedFlag(&hits[i], 1);
        } else {
          counts[input[i]] = -1;
        }
      }
    }
    return counts;
  }

  std::shared_ptr<memory::MemoryPool> pool_ =
      memory::memoryManager()->addLeafPool();
};

TEST_F(SubOpTaperHashJoinTest, duplicateKeysMergedContainersAndSparseProbe) {
  for (bool enabled : {false, true}) {
    auto first = data({7, 7, 9, std::nullopt});
    auto second = data({7, 11, std::nullopt});
    auto main = table<false>(first, enabled);
    std::vector<std::unique_ptr<BaseHashTable>> others;
    others.push_back(table<false>(second, enabled));
    main->prepareJoinTable(
        std::move(others), BaseHashTable::kNoSpillInputStartPartitionBit);
    ASSERT_EQ(main->hashMode(), BaseHashTable::HashMode::kHash);
    EXPECT_EQ(main->allRows().size(), 2);
    EXPECT_EQ(main->numDistinct(), 7);
    EXPECT_EQ(
        main->toString().find("SubOp Taper HashJoin") != std::string::npos,
        enabled);
    auto input = data({9, 7, 99, 11, 7, std::nullopt});
    const std::vector<int32_t> expected{0, 3, -1, 1, 3, 0};
    EXPECT_EQ(probe(*main, input, {1, 2, 3, 4, 5}, true), expected);
    // Right/full output must retain the unmatched 9 and both null-key rows.
    BaseHashTable::RowsIterator iterator;
    char* unmatched[10];
    int32_t unmatchedCount = 0;
    while (auto count =
               main->listNotProbedRows(&iterator, 10, 1 << 20, unmatched)) {
      unmatchedCount += count;
    }
    EXPECT_EQ(unmatchedCount, 3);
    if (enabled) {
      // Rebuild must not append already-linked duplicates a second time.
      main->forceGenericHashMode(BaseHashTable::kNoSpillInputStartPartitionBit);
      EXPECT_EQ(probe(*main, input, {1, 2, 3, 4, 5}, true), expected);
    }
    main->clear(true);
    EXPECT_EQ(main->numDistinct(), 0);
  }
}

TEST_F(SubOpTaperHashJoinTest, largeBuildNullFilteringAndExistenceJoin) {
  std::vector<std::optional<int64_t>> keys;
  for (int32_t i = 0; i < 5000; ++i) {
    keys.push_back(i % 1301);
  }
  keys.push_back(std::nullopt);
  auto build = data(keys);
  auto input = data({1300, 0, 99999, std::nullopt});
  for (bool duplicates : {false, true}) {
    auto main = table<true>(build, true, duplicates);
    main->prepareJoinTable({}, BaseHashTable::kNoSpillInputStartPartitionBit);
    EXPECT_EQ(
        probe(*main, input, {0, 1, 2, 3}),
        (duplicates ? std::vector<int32_t>{3, 4, 0, 0}
                    : std::vector<int32_t>{1, 1, 0, 0}));
  }
}

TEST_F(SubOpTaperHashJoinTest, fullKeyComparisonAfterHashCandidate) {
  auto build = data({7, 9});
  auto main = table<true>(build);
  main->prepareJoinTable({}, BaseHashTable::kNoSpillInputStartPartitionBit);
  auto input = data({7, 99});
  SelectivityVector rows(2);
  HashLookup lookup(main->hashers());
  main->prepareForJoinProbe(lookup, input, rows, true);
  // Simulate a complete-hash collision without relying on a hash algorithm's
  // accidental collisions. The unequal full key must still miss.
  lookup.hashes[1] = lookup.hashes[0];
  main->joinProbe(lookup);
  EXPECT_NE(lookup.hits[0], nullptr);
  EXPECT_EQ(lookup.hits[1], nullptr);
}

TEST_F(SubOpTaperHashJoinTest, nativeArrayAndTransitionToGenericIndex) {
  auto input = BaseVector::create<RowVector>(
      ROW({"key", "payload"}, {BIGINT(), BIGINT()}), 6, pool_.get());
  for (vector_size_t i = 0; i < input->size(); ++i) {
    input->childAt(0)->as<FlatVector<int64_t>>()->set(i, i % 3);
    input->childAt(1)->as<FlatVector<int64_t>>()->set(i, i);
  }
  auto main = table<true>(input);
  main->prepareJoinTable({}, BaseHashTable::kNoSpillInputStartPartitionBit);
  ASSERT_EQ(main->hashMode(), BaseHashTable::HashMode::kArray);
  const std::vector<int32_t> expected{2, 0, 2, 0, 2, 0};
  EXPECT_EQ(probe(*main, input, {0, 2, 4}), expected);
  main->forceGenericHashMode(BaseHashTable::kNoSpillInputStartPartitionBit);
  ASSERT_EQ(main->hashMode(), BaseHashTable::HashMode::kHash);
  EXPECT_EQ(probe(*main, input, {0, 2, 4}), expected);
}

} // namespace
} // namespace facebook::velox::exec
