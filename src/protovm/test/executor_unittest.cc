/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "src/protovm/executor.h"

#include <cstddef>

#include "test/gtest_and_gmock.h"

#include "src/protovm/allocator.h"
#include "src/protovm/error_handling.h"
#include "src/protovm/program.h"
#include "src/protovm/ro_cursor.h"
#include "src/protovm/rw_proto.h"
#include "src/protovm/test/protos/incremental_trace.pb.h"

namespace perfetto {
namespace protovm {
namespace test {

class ExecutorTest : public ::testing::Test {
 protected:
  static constexpr size_t MEMORY_LIMIT_BYTES = 10 * 1024 * 1024;

  Executor executor_;
  Allocator allocator_{MEMORY_LIMIT_BYTES};
  RwProto rw_proto_{&allocator_};
};

TEST_F(ExecutorTest, EnterField_CursorBothSkipsDstWhenSrcMissing) {
  Cursors cursors{RoCursor{}, rw_proto_.GetRoot(), CursorSelection::kBoth,
                  /*create_if_not_exist=*/true};

  ASSERT_TRUE(
      executor_
          .EnterField(&cursors, protos::TraceEntry::kSingleElementFieldNumber)
          .IsError());

  auto has_field = rw_proto_.GetRoot().HasField(
      protos::TraceEntry::kSingleElementFieldNumber);
  ASSERT_TRUE(has_field.IsOk());
  ASSERT_FALSE(*has_field);
}

TEST_F(ExecutorTest, EnterRepeatedFieldAt_CursorBothSkipsDstWhenSrcMissing) {
  Cursors cursors{RoCursor{}, rw_proto_.GetRoot(), CursorSelection::kBoth,
                  /*create_if_not_exist=*/true};

  ASSERT_TRUE(executor_
                  .EnterRepeatedFieldAt(
                      &cursors, protos::TraceEntry::kElementsFieldNumber, 0)
                  .IsError());

  auto has_field =
      rw_proto_.GetRoot().HasField(protos::TraceEntry::kElementsFieldNumber);
  ASSERT_TRUE(has_field.IsOk());
  ASSERT_FALSE(*has_field);
}

}  // namespace test
}  // namespace protovm
}  // namespace perfetto
