# Copyright (c) Facebook, Inc. and its affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Graph invariants, cost extraction and optimizer rewrites.
add_executable(
    velox_optimizer_tests
    EGraphTest.cpp
    CaseWhenRulesTest.cpp
    CostModelGuardWalkTest.cpp
    ExpressionOptimizerTest.cpp
)

target_link_libraries(
    velox_optimizer_tests
    PRIVATE
        velox_optimizer
        velox_core
        velox_common_base
        velox_type
        Folly::folly
        GTest::gtest
        GTest::gtest_main
        GTest::gmock
)

if(VELOX_ENABLE_SPARK_FUNCTIONS)
    target_sources(velox_optimizer_tests PRIVATE SwitchLookupExecutionTest.cpp)
    target_link_libraries(
        velox_optimizer_tests
        PRIVATE
            velox_functions_spark
            velox_functions_test_lib
            velox_exec_test_lib
    )
endif()

add_test(NAME velox_optimizer_tests COMMAND velox_optimizer_tests)
