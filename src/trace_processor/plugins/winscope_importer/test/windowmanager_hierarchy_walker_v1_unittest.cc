/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/base/status.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/windowmanager.pbzero.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/plugins/winscope_importer/test/windowmanager_sample_protos_v1.h"
#include "src/trace_processor/plugins/winscope_importer/test/windowmanager_test_utils.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_hierarchy_walker.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_walk_strategy.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::winscope::test {

class WindowManagerHierarchyWalkerV1Test : public ::testing::Test {
 protected:
  WindowManagerHierarchyWalker::ExtractResult ExtractWindowContainers(
      const std::string& blob) {
    HierarchyWalkStrategy strategy;
    return test::ExtractWindowContainers(&walker_, strategy, blob);
  }

  void CheckExtractedWindowContainers(
      const std::string& blob,
      const std::vector<ExpectedWindowContainer>& expected) {
    HierarchyWalkStrategy strategy;
    test::CheckExtractedWindowContainers(pool_, &walker_, strategy, blob,
                                         expected);
  }

  StringPool pool_;
  WindowManagerHierarchyWalker walker_{&pool_};
};

TEST_F(WindowManagerHierarchyWalkerV1Test, EmptyHierarchy) {
  EXPECT_TRUE(
      ExtractWindowContainers(WindowManagerSampleProtosV1::EmptyHierarchy())
          .has_parse_error);
}

// Hierarchy:
// RootWindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithRootOnly) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithRootOnly(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> WindowContainerProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithWindowContainerProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - WindowContainer", 2, 1, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithWindowContainer(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> DisplayContentProto -> WindowStateProto ->
// WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test,
       HierarchyWithDisplayContentProtoAndWindowStateProto) {
  WindowManagerHierarchyWalker::ExtractedRect expectedRectDisplayContent{
      0, 0, 10, 20, 1, 0, false, std::nullopt};

  WindowManagerHierarchyWalker::ExtractedRect expectedRectWindowState{
      5, 6, 10, 20, 1, 1, true, 0.5};

  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - DisplayContent", 2, 1, 0, false, expectedRectDisplayContent,
       "DisplayContent", std::nullopt},
      {"grandchild - WindowState", 3, 2, 0, true, expectedRectWindowState,
       "WindowState", std::nullopt},
      {"grandgrandchild - WindowContainer", 4, 3, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithDisplayContentAndWindowState(),
      expected);
}

// Hierarchy:
// RootWindowContainerProto -> DisplayAreaProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithDisplayAreaProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - DisplayArea", 2, 1, 0, false, std::nullopt, "DisplayArea",
       std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithDisplayArea(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> TaskProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithTaskProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - Task", 2, 1, 0, false, std::nullopt, "Task", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithTask(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> ActivityRecordProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithActivityRecordProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - ActivityRecord", 2, 1, 0, false, std::nullopt, "Activity",
       std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithActivityRecord(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> WindowTokenProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithWindowTokenProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"0x02", 2, 1, 0, false, std::nullopt, "WindowToken", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithWindowToken(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> TaskFragmentProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithTaskFragmentProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - TaskFragment", 2, 1, 0, false, std::nullopt, "TaskFragment",
       std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithTaskFragment(), expected);
}

// Hierarchy:
//
//           RootWindowContainerProto
//               │              │
//               │              │
//               ▼              ▼
// WindowContainerProto     WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV1Test, HierarchyWithSiblings) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - WindowContainer1", 2, 1, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
      {"child - WindowContainer2", 3, 1, 1, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithSiblings(), expected);
}

TEST_F(WindowManagerHierarchyWalkerV1Test, InvalidWindowContainerChildProto) {
  auto result = ExtractWindowContainers(
      WindowManagerSampleProtosV1::InvalidWindowContainerChildProto());
  EXPECT_TRUE(result.has_parse_error);
  CheckWindowContainers(pool_, result.window_containers,
                        {
                            {"root", 1, std::nullopt, std::nullopt, false,
                             std::nullopt, "RootWindowContainer", std::nullopt},
                        });
}

TEST_F(WindowManagerHierarchyWalkerV1Test, TaskNameOverride) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - Task", 2, 1, 0, false, std::nullopt, "Task", "3(MockTask)"},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithTaskIdAndName(), expected);
}

TEST_F(WindowManagerHierarchyWalkerV1Test, TaskWindowContainerFallback) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - Task", 2, 1, 0, false, std::nullopt, "Task", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithTaskContainerFallback(),
      expected);
}

TEST_F(WindowManagerHierarchyWalkerV1Test, WindowStateNameOverrides) {
  WindowManagerHierarchyWalker::ExtractedRect expectedRectWindowState1{
      0, 0, 0, 0, -1, 0, false, 0};
  WindowManagerHierarchyWalker::ExtractedRect expectedRectWindowState2{
      0, 0, 0, 0, -1, 1, false, 0};

  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"Starting state - WindowState", 2, 1, 0, false, expectedRectWindowState1,
       "WindowState", "state - WindowState"},
      {"Waiting For Debugger: state - WindowState", 3, 1, 1, false,
       expectedRectWindowState2, "WindowState", "state - WindowState"},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV1::HierarchyWithWindowStateNameOverrides(),
      expected);
}

TEST(HierarchyWalkStrategyTest, RejectsWindowContainerChildProtoOfUnknownType) {
  const std::string blob =
      WindowManagerSampleProtosV1::InvalidWindowContainerChildProto();
  com::android::internal::pbzero::WindowManagerTraceEntry::Decoder entry(blob);
  HierarchyWalkStrategy strategy;

  base::Status status = strategy.Walk(
      entry, [](const auto&) { return base::OkStatus(); },
      [](const auto&, int32_t, uint32_t) { return base::OkStatus(); });

  EXPECT_FALSE(status.ok());
}

}  // namespace perfetto::trace_processor::winscope::test
