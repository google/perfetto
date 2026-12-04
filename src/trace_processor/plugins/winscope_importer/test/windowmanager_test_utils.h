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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_TEST_WINDOWMANAGER_TEST_UTILS_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_TEST_WINDOWMANAGER_TEST_UTILS_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "perfetto/protozero/field.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/server/windowmanagerservice.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/windowmanager.pbzero.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_hierarchy_walker.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_proto_clone.h"
#include "src/trace_processor/plugins/winscope_importer/windowmanager_walk_strategy.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::winscope::test {

struct ExpectedWindowContainer {
  std::string_view title;
  int32_t token;
  std::optional<int32_t> parent_token;
  std::optional<uint32_t> child_index;
  bool is_visible;
  std::optional<WindowManagerHierarchyWalker::ExtractedRect> rect;
  std::string_view container_type;
  std::optional<std::string> name_override;
};

inline void CheckRects(
    const std::optional<WindowManagerHierarchyWalker::ExtractedRect>& actual,
    const std::optional<WindowManagerHierarchyWalker::ExtractedRect>&
        expected) {
  ASSERT_EQ(actual.has_value(), expected.has_value());

  if (!expected.has_value()) {
    return;
  }

  EXPECT_EQ(actual->x, expected->x);
  EXPECT_EQ(actual->y, expected->y);
  EXPECT_EQ(actual->w, expected->w);
  EXPECT_EQ(actual->h, expected->h);
  EXPECT_EQ(actual->display_id, expected->display_id);
  EXPECT_EQ(actual->depth, expected->depth);
  EXPECT_EQ(actual->is_visible, expected->is_visible);
  EXPECT_EQ(actual->opacity, expected->opacity);
}

inline void CheckRootWindowContainerProtoIsPruned(
    const std::vector<uint8_t>& bytes) {
  com::android::internal::pbzero::RootWindowContainerProto::Decoder root(
      bytes.data(), bytes.size());
  EXPECT_TRUE(root.has_window_container());
  com::android::internal::pbzero::WindowContainerProto::Decoder
      window_container(root.window_container());
  EXPECT_FALSE(window_container.has_children());
}

inline void CheckWindowContainerChildProtoIsPruned(
    const std::vector<uint8_t>& bytes) {
  com::android::internal::pbzero::WindowContainerChildProto::Decoder child(
      protozero::ConstBytes{bytes.data(), bytes.size()});

  if (child.has_window_container()) {
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(child.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_display_content()) {
    com::android::internal::pbzero::DisplayContentProto::Decoder
        display_content(child.display_content());
    com::android::internal::pbzero::DisplayAreaProto::Decoder display_area(
        display_content.root_display_area());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(display_area.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_display_area()) {
    com::android::internal::pbzero::DisplayAreaProto::Decoder display_area(
        child.display_area());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(display_area.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_task()) {
    com::android::internal::pbzero::TaskProto::Decoder task(child.task());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        deprecated_window_container(task.window_container());
    EXPECT_FALSE(deprecated_window_container.has_children());
    com::android::internal::pbzero::TaskFragmentProto::Decoder task_fragment(
        task.task_fragment());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(task_fragment.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_activity()) {
    com::android::internal::pbzero::ActivityRecordProto::Decoder activity(
        child.activity());
    com::android::internal::pbzero::WindowTokenProto::Decoder token(
        activity.window_token());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(token.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_window_token()) {
    com::android::internal::pbzero::WindowTokenProto::Decoder token(
        child.window_token());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(token.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_window()) {
    com::android::internal::pbzero::WindowStateProto::Decoder window_state(
        child.window());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(window_state.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else if (child.has_task_fragment()) {
    com::android::internal::pbzero::TaskFragmentProto::Decoder task_fragment(
        child.task_fragment());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(task_fragment.window_container());
    EXPECT_FALSE(window_container.has_children());
  } else {
    FAIL();
  }
}

inline void CheckWindowContainersProtoArePruned(const std::string& blob) {
  auto pruned = windowmanager_proto_clone::CloneEntryProtoPruningChildren(
      com::android::internal::pbzero::WindowManagerTraceEntry::Decoder(blob));
  com::android::internal::pbzero::WindowManagerTraceEntry::Decoder pruned_entry(
      pruned.data(), pruned.size());
  com::android::internal::pbzero::WindowManagerServiceDumpProto::Decoder
      service(pruned_entry.window_manager_service());
  EXPECT_FALSE(service.has_root_window_container());
  EXPECT_FALSE(service.has_window_containers());
}

inline void CheckWindowContainers(
    const StringPool& pool,
    const std::vector<WindowManagerHierarchyWalker::ExtractedWindowContainer>&
        actual,
    const std::vector<ExpectedWindowContainer>& expected) {
  ASSERT_EQ(actual.size(), expected.size());

  for (size_t i = 0; i < actual.size(); ++i) {
    EXPECT_EQ(pool.Get(actual[i].title).ToStdString(), expected[i].title);
    EXPECT_EQ(actual[i].token, expected[i].token);
    EXPECT_EQ(actual[i].parent_token, expected[i].parent_token);
    EXPECT_EQ(actual[i].child_index, expected[i].child_index);
    EXPECT_EQ(actual[i].is_visible, expected[i].is_visible);
    CheckRects(actual[i].rect, expected[i].rect);
    EXPECT_EQ(pool.Get(actual[i].container_type).ToStdString(),
              expected[i].container_type);

    auto name_override_id = actual[i].name_override;
    std::optional<std::string> name_override;
    if (name_override_id.has_value()) {
      name_override = pool.Get(name_override_id.value()).ToStdString();
    }
    EXPECT_EQ(name_override, expected[i].name_override);

    bool is_root = !expected[i].parent_token.has_value();
    if (is_root) {
      CheckRootWindowContainerProtoIsPruned(actual[i].pruned_proto);
    } else {
      CheckWindowContainerChildProtoIsPruned(actual[i].pruned_proto);
    }
  }
}

inline WindowManagerHierarchyWalker::ExtractResult ExtractWindowContainers(
    WindowManagerHierarchyWalker* walker,
    WalkStrategy& strategy,
    const std::string& blob) {
  com::android::internal::pbzero::WindowManagerTraceEntry::Decoder entry(blob);
  return walker->ExtractWindowContainers(strategy, entry);
}

inline void CheckExtractedWindowContainers(
    const StringPool& pool,
    WindowManagerHierarchyWalker* walker,
    WalkStrategy& strategy,
    const std::string& blob,
    const std::vector<ExpectedWindowContainer>& expected) {
  auto result = ExtractWindowContainers(walker, strategy, blob);
  EXPECT_FALSE(result.has_parse_error);
  CheckWindowContainers(pool, result.window_containers, expected);
  CheckWindowContainersProtoArePruned(blob);
}

}  // namespace perfetto::trace_processor::winscope::test

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_TEST_WINDOWMANAGER_TEST_UTILS_H_
