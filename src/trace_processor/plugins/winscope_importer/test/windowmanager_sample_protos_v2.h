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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_TEST_WINDOWMANAGER_SAMPLE_PROTOS_V2_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_TEST_WINDOWMANAGER_SAMPLE_PROTOS_V2_H_

#include <cstdint>
#include <string>

#include "perfetto/protozero/scattered_heap_buffer.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/server/windowmanagerservice.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/view/displayinfo.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/view/windowlayoutparams.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/windowmanager.pbzero.h"
#include "protos/third_party/android/frameworks/native/tracing/winscope/common/rect.pbzero.h"

namespace perfetto::trace_processor::winscope {

// Provides windowmanager sample protos with format v2
// (flat list of WindowContainerChildProto messages)
class WindowManagerSampleProtosV2 {
 public:
  static std::string EmptyHierarchy() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    entry->set_window_manager_service();
    return entry.SerializeAsString();
  }

  static std::string HierarchyWithRootOnly() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service);

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithWindowContainer() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - WindowContainerProto
    AddFlatContainer(service, 2, "child - WindowContainer")
        ->add_child_tokens()
        ->set_hash_code(3);

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithDisplayContentProtoAndWindowStateProto() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - DisplayContentProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* display_content = wrapper->set_display_content();
      display_content->set_id(1);

      auto* display_info = display_content->set_display_info();
      display_info->set_name("child - DisplayContent");
      display_info->set_logical_width(10);
      display_info->set_logical_height(20);

      auto* wc =
          display_content->set_root_display_area()->set_window_container();
      wc->set_identifier()->set_hash_code(2);
      wc->add_child_tokens()->set_hash_code(3);
    }

    // Grandchild - WindowStateProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(3);
      auto* window_state = wrapper->set_window();
      window_state->set_is_visible(true);

      auto* attributes = window_state->set_attributes();
      attributes->set_alpha(0.5);

      auto* frame = window_state->set_window_frames()->set_frame();
      frame->set_left(5);
      frame->set_top(6);
      frame->set_right(15);
      frame->set_bottom(26);

      auto* wc = window_state->set_window_container();
      auto* id = wc->set_identifier();
      id->set_hash_code(3);
      id->set_title("grandchild - WindowState");
      wc->add_child_tokens()->set_hash_code(4);
    }

    // Grandgrandchild - WindowContainerProto
    AddFlatContainer(service, 4, "grandgrandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithDisplayArea() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - DisplayAreaProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* display_area = wrapper->set_display_area();
      display_area->set_name("child - DisplayArea");

      auto* wc = display_area->set_window_container();
      wc->set_identifier()->set_hash_code(2);
      wc->add_child_tokens()->set_hash_code(3);
    }

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithTask() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - TaskProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* task = wrapper->set_task();
      auto* task_fragment = task->set_task_fragment();
      auto* window_container = task_fragment->set_window_container();
      auto* id = window_container->set_identifier();
      id->set_hash_code(2);
      id->set_title("child - Task");
      window_container->add_child_tokens()->set_hash_code(3);
    }

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithActivityRecord() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - ActivityRecordProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* activity = wrapper->set_activity();
      activity->set_name("child - ActivityRecord");
      auto* window_container =
          activity->set_window_token()->set_window_container();
      window_container->set_identifier()->set_hash_code(2);
      window_container->add_child_tokens()->set_hash_code(3);
    }

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithWindowToken() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - WindowTokenProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* window_container =
          wrapper->set_window_token()->set_window_container();
      window_container->set_identifier()->set_hash_code(2);
      window_container->add_child_tokens()->set_hash_code(3);
    }

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithTaskFragment() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - TaskFragmentProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* task_fragment = wrapper->set_task_fragment();
      auto* window_container = task_fragment->set_window_container();
      auto* id = window_container->set_identifier();
      id->set_hash_code(2);
      id->set_title("child - TaskFragment");
      window_container->add_child_tokens()->set_hash_code(3);
    }

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithSiblings() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    auto* root_wc = SetRootContainer(service);
    root_wc->add_child_tokens()->set_hash_code(2);
    root_wc->add_child_tokens()->set_hash_code(3);

    // Child 1 - WindowContainerProto
    AddFlatContainer(service, 2, "child - WindowContainer1");

    // Child 2 - WindowContainerProto
    AddFlatContainer(service, 3, "child - WindowContainer2");

    return entry.SerializeAsString();
  }

  static std::string InvalidWindowContainerChildProto() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);
    service->add_window_containers()->set_token(2);

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithTaskIdAndName() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - TaskProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* task = wrapper->set_task();
      task->set_id(3);
      task->set_task_name("MockTask");
      auto* task_fragment = task->set_task_fragment();
      auto* window_container = task_fragment->set_window_container();
      auto* id = window_container->set_identifier();
      id->set_hash_code(2);
      id->set_title("child - Task");
    }

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithTaskContainerFallback() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    // Child - TaskProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* task = wrapper->set_task();
      auto* task_fragment = task->set_task_fragment();
      auto* window_container = task_fragment->set_window_container();
      auto* id = window_container->set_identifier();
      id->set_hash_code(2);
      id->set_title("child - Task");
      task->set_window_container()->add_child_tokens()->set_hash_code(
          3);  // Link to grandchild!
    }

    // Grandchild - WindowContainerProto
    AddFlatContainer(service, 3, "grandchild - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithWindowStateNameOverrides() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();

    // Root - WindowContainerProto
    auto* root_wc = SetRootContainer(service);
    root_wc->add_child_tokens()->set_hash_code(2);
    root_wc->add_child_tokens()->set_hash_code(3);

    // Child 1 - WindowStateProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(2);
      auto* window_state = wrapper->set_window();
      auto* window_container = window_state->set_window_container();
      auto* id = window_container->set_identifier();
      id->set_hash_code(2);
      id->set_title("Starting state - WindowState");
    }

    // Child 2 - WindowStateProto
    {
      auto* wrapper = service->add_window_containers();
      wrapper->set_token(3);
      auto* window_state = wrapper->set_window();
      auto* window_container = window_state->set_window_container();
      auto* id = window_container->set_identifier();
      id->set_hash_code(3);
      id->set_title("Waiting For Debugger: state - WindowState");
    }

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithRootWithoutTitle() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    auto* root_wc =
        service->set_root_window_container()->set_window_container();
    root_wc->set_identifier()->set_hash_code(0x0a);

    return entry.SerializeAsString();
  }

  static std::string WindowContainersFlatListNotInPreOrderDfs() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    auto* root_wc = SetRootContainer(service);
    root_wc->add_child_tokens()->set_hash_code(2);
    root_wc->add_child_tokens()->set_hash_code(3);
    AddFlatContainer(service, 4, "grandchild - WindowContainer");
    AddFlatContainer(service, 3, "child - WindowContainer2");
    AddFlatContainer(service, 2, "child - WindowContainer1")
        ->add_child_tokens()
        ->set_hash_code(4);

    return entry.SerializeAsString();
  }

  static std::string FlatContainerWithoutParent() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);
    AddFlatContainer(service, 2, "child - WindowContainer");
    AddFlatContainer(service, 3, "orphan - WindowContainer");

    return entry.SerializeAsString();
  }

  static std::string FlatContainerWithoutToken() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service);

    auto* wrapper = service->add_window_containers();
    // Set wrapper token to verify WindowContainerChildProto.token is ignored.
    wrapper->set_token(2);
    wrapper->set_window_container()->set_identifier()->set_title("container");

    return entry.SerializeAsString();
  }

  static std::string ChildTokenWithoutHashCode() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service)->add_child_tokens();
    // Container 0 gives a valid hierarchy if the missing hash code is read
    // as 0.
    AddFlatContainer(service, 0);

    return entry.SerializeAsString();
  }

  static std::string ChildTokenWithoutFlatContainer() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);

    return entry.SerializeAsString();
  }

  static std::string FlatContainersWithSameToken() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);
    AddFlatContainer(service, 2);
    AddFlatContainer(service, 2);

    return entry.SerializeAsString();
  }

  static std::string FlatContainerWithRootToken() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service);
    AddFlatContainer(service, 1);

    return entry.SerializeAsString();
  }

  static std::string FlatContainerWithTwoParents() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    auto* root_wc = SetRootContainer(service);
    root_wc->add_child_tokens()->set_hash_code(2);
    root_wc->add_child_tokens()->set_hash_code(3);
    AddFlatContainer(service, 2)->add_child_tokens()->set_hash_code(3);
    AddFlatContainer(service, 3);

    return entry.SerializeAsString();
  }

  static std::string CycleInChildTokens() {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    SetRootContainer(service)->add_child_tokens()->set_hash_code(2);
    AddFlatContainer(service, 2)->add_child_tokens()->set_hash_code(3);
    AddFlatContainer(service, 3)->add_child_tokens()->set_hash_code(2);

    return entry.SerializeAsString();
  }

  static std::string HierarchyWithDepth(uint32_t depth) {
    protozero::HeapBuffered<
        com::android::internal::pbzero::WindowManagerTraceEntry>
        entry;
    auto* service = entry->set_window_manager_service();
    auto* parent = SetRootContainer(service);
    for (uint32_t i = 0; i < depth; ++i) {
      int32_t child_token = static_cast<int32_t>(i + 2);
      parent->add_child_tokens()->set_hash_code(child_token);
      parent = AddFlatContainer(service, child_token);
    }

    return entry.SerializeAsString();
  }

 private:
  static com::android::internal::pbzero::WindowContainerProto* SetRootContainer(
      com::android::internal::pbzero::WindowManagerServiceDumpProto* service) {
    auto* window_container =
        service->set_root_window_container()->set_window_container();
    auto* id = window_container->set_identifier();
    id->set_hash_code(1);
    id->set_title("root");
    return window_container;
  }

  static com::android::internal::pbzero::WindowContainerProto* AddFlatContainer(
      com::android::internal::pbzero::WindowManagerServiceDumpProto* service,
      int32_t token,
      const char* title = "container") {
    auto* wrapper = service->add_window_containers();
    wrapper->set_token(token);
    auto* window_container = wrapper->set_window_container();
    auto* id = window_container->set_identifier();
    id->set_hash_code(token);
    id->set_title(title);
    return window_container;
  }
};

}  // namespace perfetto::trace_processor::winscope

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_TEST_WINDOWMANAGER_SAMPLE_PROTOS_V2_H_
