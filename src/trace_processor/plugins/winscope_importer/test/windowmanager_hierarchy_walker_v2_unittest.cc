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

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "perfetto/base/status.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/windowmanager.pbzero.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/plugins/winscope_importer/test/windowmanager_sample_protos_v2.h"
#include "src/trace_processor/plugins/winscope_importer/test/windowmanager_test_utils.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_hierarchy_walker.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_walk_strategy.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::winscope::test {

class WindowManagerHierarchyWalkerV2Test : public ::testing::Test {
 protected:
  WindowManagerHierarchyWalker::ExtractResult ExtractWindowContainers(
      const std::string& blob) {
    return test::ExtractWindowContainers(&walker_, strategy_, blob);
  }

  void CheckExtractedWindowContainers(
      const std::string& blob,
      const std::vector<ExpectedWindowContainer>& expected) {
    test::CheckExtractedWindowContainers(pool_, &walker_, strategy_, blob,
                                         expected);
  }

  StringPool pool_;
  WindowManagerHierarchyWalker walker_{&pool_};
  FlatListWalkStrategy strategy_;
};

TEST_F(WindowManagerHierarchyWalkerV2Test, EmptyHierarchy) {
  EXPECT_TRUE(
      ExtractWindowContainers(WindowManagerSampleProtosV2::EmptyHierarchy())
          .has_parse_error);
}

// Hierarchy:
// RootWindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithRootOnly) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithRootOnly(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> WindowContainerProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithWindowContainerProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - WindowContainer", 2, 1, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithWindowContainer(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> DisplayContentProto -> WindowStateProto ->
// WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test,
       HierarchyWithDisplayContentProtoAndWindowStateProto) {
  WindowManagerHierarchyWalker::ExtractedRect expected_rect_display_content{
      0, 0, 10, 20, 1, 0, false, std::nullopt};

  WindowManagerHierarchyWalker::ExtractedRect expected_rect_window_state{
      5, 6, 10, 20, 1, 1, true, 0.5};

  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - DisplayContent", 2, 1, 0, false, expected_rect_display_content,
       "DisplayContent", std::nullopt},
      {"grandchild - WindowState", 3, 2, 0, true, expected_rect_window_state,
       "WindowState", std::nullopt},
      {"grandgrandchild - WindowContainer", 4, 3, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::
          HierarchyWithDisplayContentProtoAndWindowStateProto(),
      expected);
}

// Hierarchy:
// RootWindowContainerProto -> DisplayAreaProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithDisplayAreaProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - DisplayArea", 2, 1, 0, false, std::nullopt, "DisplayArea",
       std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithDisplayArea(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> TaskProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithTaskProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - Task", 2, 1, 0, false, std::nullopt, "Task", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithTask(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> ActivityRecordProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithActivityRecordProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - ActivityRecord", 2, 1, 0, false, std::nullopt, "Activity",
       std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithActivityRecord(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> WindowTokenProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithWindowTokenProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"0x02", 2, 1, 0, false, std::nullopt, "WindowToken", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithWindowToken(), expected);
}

// Hierarchy:
// RootWindowContainerProto -> TaskFragmentProto -> WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithTaskFragmentProto) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - TaskFragment", 2, 1, 0, false, std::nullopt, "TaskFragment",
       std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithTaskFragment(), expected);
}

// Hierarchy:
//
//           RootWindowContainerProto
//               │              │
//               │              │
//               ▼              ▼
// WindowContainerProto     WindowContainerProto
TEST_F(WindowManagerHierarchyWalkerV2Test, HierarchyWithSiblings) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - WindowContainer1", 2, 1, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
      {"child - WindowContainer2", 3, 1, 1, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithSiblings(), expected);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, InvalidWindowContainerChildProto) {
  auto result = ExtractWindowContainers(
      WindowManagerSampleProtosV2::InvalidWindowContainerChildProto());
  EXPECT_TRUE(result.has_parse_error);
  CheckWindowContainers(pool_, result.window_containers,
                        {
                            {"root", 1, std::nullopt, std::nullopt, false,
                             std::nullopt, "RootWindowContainer", std::nullopt},
                        });
}

TEST_F(WindowManagerHierarchyWalkerV2Test, TaskNameOverride) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - Task", 2, 1, 0, false, std::nullopt, "Task", "3(MockTask)"},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithTaskIdAndName(), expected);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, TaskWindowContainerFallback) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - Task", 2, 1, 0, false, std::nullopt, "Task", std::nullopt},
      {"grandchild - WindowContainer", 3, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithTaskContainerFallback(),
      expected);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, WindowStateNameOverrides) {
  WindowManagerHierarchyWalker::ExtractedRect expected_rect_window_state1{
      0, 0, 0, 0, -1, 0, false, 0};
  WindowManagerHierarchyWalker::ExtractedRect expected_rect_window_state2{
      0, 0, 0, 0, -1, 1, false, 0};

  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"Starting state - WindowState", 2, 1, 0, false,
       expected_rect_window_state1, "WindowState", "state - WindowState"},
      {"Waiting For Debugger: state - WindowState", 3, 1, 1, false,
       expected_rect_window_state2, "WindowState", "state - WindowState"},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithWindowStateNameOverrides(),
      expected);
}

TEST_F(WindowManagerHierarchyWalkerV2Test,
       MissingIdentifierTitleFallsBackToHexToken) {
  std::vector<ExpectedWindowContainer> expected = {
      {"0x0a", 0x0a, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::HierarchyWithRootWithoutTitle(), expected);
}

// Hierarchy:
//
//              RootWindowContainerProto (1)
//                │                     │
//                ▼                     ▼
//  WindowContainerProto (2)   WindowContainerProto (3)
//                │
//                ▼
//  WindowContainerProto (4)
//
// Flat window_containers are serialized in reverse order [4, 3, 2].
TEST_F(WindowManagerHierarchyWalkerV2Test,
       HierarchyElementsAreNotifiedInPreOrderDfs) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - WindowContainer1", 2, 1, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
      {"grandchild - WindowContainer", 4, 2, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
      {"child - WindowContainer2", 3, 1, 1, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::WindowContainersFlatListNotInPreOrderDfs(),
      expected);
}

TEST_F(WindowManagerHierarchyWalkerV2Test,
       FlatContainerWithoutParentIsIgnored) {
  std::vector<ExpectedWindowContainer> expected = {
      {"root", 1, std::nullopt, std::nullopt, false, std::nullopt,
       "RootWindowContainer", std::nullopt},
      {"child - WindowContainer", 2, 1, 0, false, std::nullopt,
       "WindowContainer", std::nullopt},
  };
  CheckExtractedWindowContainers(
      WindowManagerSampleProtosV2::FlatContainerWithoutParent(), expected);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, FlatContainerWithoutToken) {
  EXPECT_TRUE(ExtractWindowContainers(
                  WindowManagerSampleProtosV2::FlatContainerWithoutToken())
                  .has_parse_error);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, ChildTokenWithoutHashCode) {
  EXPECT_TRUE(ExtractWindowContainers(
                  WindowManagerSampleProtosV2::ChildTokenWithoutHashCode())
                  .has_parse_error);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, ChildTokenWithoutFlatContainer) {
  EXPECT_TRUE(ExtractWindowContainers(
                  WindowManagerSampleProtosV2::ChildTokenWithoutFlatContainer())
                  .has_parse_error);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, FlatContainersWithSameToken) {
  EXPECT_TRUE(ExtractWindowContainers(
                  WindowManagerSampleProtosV2::FlatContainersWithSameToken())
                  .has_parse_error);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, FlatContainerWithRootToken) {
  EXPECT_TRUE(ExtractWindowContainers(
                  WindowManagerSampleProtosV2::FlatContainerWithRootToken())
                  .has_parse_error);
}

// Hierarchy:
//
//          RootWindowContainerProto (1)
//             │                   │
//             ▼                   │
//  WindowContainerProto (2)       │
//             │                   │
//             ▼                   ▼
//          WindowContainerProto (3)
TEST_F(WindowManagerHierarchyWalkerV2Test, FlatContainerWithTwoParents) {
  EXPECT_TRUE(ExtractWindowContainers(
                  WindowManagerSampleProtosV2::FlatContainerWithTwoParents())
                  .has_parse_error);
}

// Hierarchy:
// RootWindowContainerProto (1) -> WindowContainerProto (2) ->
// WindowContainerProto (3) -> WindowContainerProto (2) -> ...
TEST_F(WindowManagerHierarchyWalkerV2Test, CycleInChildTokens) {
  EXPECT_TRUE(
      ExtractWindowContainers(WindowManagerSampleProtosV2::CycleInChildTokens())
          .has_parse_error);
}

TEST_F(WindowManagerHierarchyWalkerV2Test, MaxDepthExceeded) {
  EXPECT_TRUE(
      ExtractWindowContainers(WindowManagerSampleProtosV2::HierarchyWithDepth(
                                  FlatListWalkStrategy::kMaxDepth + 1))
          .has_parse_error);
}

TEST(FlatListWalkStrategyTest, RejectsWindowContainerChildProtoOfUnknownType) {
  const std::string blob =
      WindowManagerSampleProtosV2::InvalidWindowContainerChildProto();
  com::android::internal::pbzero::WindowManagerTraceEntry::Decoder entry(blob);
  FlatListWalkStrategy strategy;

  base::Status status = strategy.Walk(
      entry, [](const auto&) { return base::OkStatus(); },
      [](const auto&, int32_t, uint32_t) { return base::OkStatus(); });

  EXPECT_FALSE(status.ok());
}

}  // namespace perfetto::trace_processor::winscope::test
