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
/*
 * Runtime seams for the OmniSubOperator MD5 micro-operator family.
 */

#pragma once

#include <folly/CPortability.h>

#include "velox/expression/VectorFunction.h"

namespace facebook::velox::functions::sparksql {

using SubOpMd5Hook = bool (*)(
    const SelectivityVector& rows,
    std::vector<VectorPtr>& args,
    const TypePtr& outputType,
    exec::EvalCtx& context,
    VectorPtr& result);

FOLLY_EXPORT SubOpMd5Hook md5Hook();
FOLLY_EXPORT SubOpMd5Hook setMd5Hook(SubOpMd5Hook hook);

FOLLY_EXPORT SubOpMd5Hook md5ConcatWsHook();
FOLLY_EXPORT SubOpMd5Hook setMd5ConcatWsHook(SubOpMd5Hook hook);

} // namespace facebook::velox::functions::sparksql
