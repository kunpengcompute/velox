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
#include "velox/functions/sparksql/Md5Hook.h"

#include <atomic>

namespace facebook::velox::functions::sparksql {
namespace {

std::atomic<SubOpMd5Hook> md5HookSlot{nullptr};
std::atomic<SubOpMd5Hook> md5ConcatWsHookSlot{nullptr};

} // namespace

SubOpMd5Hook md5Hook() {
  return md5HookSlot.load(std::memory_order_acquire);
}

SubOpMd5Hook setMd5Hook(SubOpMd5Hook hook) {
  return md5HookSlot.exchange(hook, std::memory_order_acq_rel);
}

SubOpMd5Hook md5ConcatWsHook() {
  return md5ConcatWsHookSlot.load(std::memory_order_acquire);
}

SubOpMd5Hook setMd5ConcatWsHook(SubOpMd5Hook hook) {
  return md5ConcatWsHookSlot.exchange(hook, std::memory_order_acq_rel);
}

} // namespace facebook::velox::functions::sparksql
