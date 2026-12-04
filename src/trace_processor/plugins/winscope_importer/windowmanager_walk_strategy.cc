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

#include "src/trace_processor/plugins/winscope_importer/windowmanager_walk_strategy.h"

#include "perfetto/ext/base/status_macros.h"

namespace perfetto::trace_processor::winscope {

WalkStrategy::~WalkStrategy() = default;

HierarchyWalkStrategy::HierarchyWalkStrategy() = default;

HierarchyWalkStrategy::~HierarchyWalkStrategy() = default;

base::Status HierarchyWalkStrategy::Walk(
    const com::android::internal::pbzero::WindowManagerTraceEntry::Decoder&
        entry,
    const OnRootCallback& onRoot,
    const OnChildCallback& onChild) {
  com::android::internal::pbzero::WindowManagerServiceDumpProto::Decoder
      service(entry.window_manager_service());
  com::android::internal::pbzero::RootWindowContainerProto::Decoder root(
      service.root_window_container());

  RETURN_IF_ERROR(onRoot(root));

  if (!root.has_window_container())
    return base::OkStatus();

  com::android::internal::pbzero::WindowContainerProto::Decoder
      window_container(root.window_container());
  com::android::internal::pbzero::IdentifierProto::Decoder identifier(
      window_container.identifier());
  int32_t root_token = identifier.hash_code();

  return ParseWindowContainerChildren(window_container, root_token, onChild);
}

base::Status HierarchyWalkStrategy::ParseWindowContainerChildren(
    const com::android::internal::pbzero::WindowContainerProto::Decoder&
        window_container,
    int32_t parent_token,
    const OnChildCallback& onChild) {
  uint32_t index = 0;
  for (auto it = window_container.children(); it; ++it) {
    com::android::internal::pbzero::WindowContainerChildProto::Decoder child(
        *it);
    RETURN_IF_ERROR(
        ParseWindowContainerChildProto(child, parent_token, index, onChild));
    ++index;
  }
  return base::OkStatus();
}

base::Status HierarchyWalkStrategy::ParseWindowContainerChildProto(
    const com::android::internal::pbzero::WindowContainerChildProto::Decoder&
        child,
    int32_t parent_token,
    uint32_t index,
    const OnChildCallback& onChild) {
  RETURN_IF_ERROR(onChild(child, parent_token, index));

  if (child.has_window_container()) {
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(child.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else if (child.has_display_content()) {
    com::android::internal::pbzero::DisplayContentProto::Decoder
        display_content(child.display_content());
    com::android::internal::pbzero::DisplayAreaProto::Decoder display_area(
        display_content.root_display_area());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(display_area.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else if (child.has_display_area()) {
    com::android::internal::pbzero::DisplayAreaProto::Decoder display_area(
        child.display_area());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(display_area.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else if (child.has_task()) {
    com::android::internal::pbzero::TaskProto::Decoder task(child.task());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        task_window_container(task.window_container());
    com::android::internal::pbzero::TaskFragmentProto::Decoder task_fragment(
        task.task_fragment());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        task_fragment_window_container(task_fragment.window_container());

    com::android::internal::pbzero::WindowContainerProto::Decoder&
        identifier_window_container =
            task.has_task_fragment() && task_fragment.has_window_container()
                ? task_fragment_window_container
                : task_window_container;

    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        identifier_window_container.identifier());
    int32_t task_token = identifier.hash_code();

    com::android::internal::pbzero::WindowContainerProto::Decoder&
        window_container = task_fragment_window_container.has_children()
                               ? task_fragment_window_container
                               : task_window_container;

    RETURN_IF_ERROR(
        ParseWindowContainerChildren(window_container, task_token, onChild));
  } else if (child.has_activity()) {
    com::android::internal::pbzero::ActivityRecordProto::Decoder activity(
        child.activity());
    com::android::internal::pbzero::WindowTokenProto::Decoder window_token(
        activity.window_token());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(window_token.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else if (child.has_window_token()) {
    com::android::internal::pbzero::WindowTokenProto::Decoder window_token(
        child.window_token());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(window_token.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else if (child.has_window()) {
    com::android::internal::pbzero::WindowStateProto::Decoder window_state(
        child.window());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(window_state.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else if (child.has_task_fragment()) {
    com::android::internal::pbzero::TaskFragmentProto::Decoder task_fragment(
        child.task_fragment());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        window_container(task_fragment.window_container());
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        window_container.identifier());
    RETURN_IF_ERROR(ParseWindowContainerChildren(
        window_container, identifier.hash_code(), onChild));
  } else {
    return base::ErrStatus(
        "WindowContainerChildProto has no known container type");
  }
  return base::OkStatus();
}

FlatListWalkStrategy::FlatListWalkStrategy() = default;
FlatListWalkStrategy::~FlatListWalkStrategy() = default;

base::Status FlatListWalkStrategy::Walk(
    const com::android::internal::pbzero::WindowManagerTraceEntry::Decoder&
        entry,
    const OnRootCallback& onRoot,
    const OnChildCallback& onChild) {
  com::android::internal::pbzero::WindowManagerServiceDumpProto::Decoder
      service(entry.window_manager_service());
  com::android::internal::pbzero::RootWindowContainerProto::Decoder root(
      service.root_window_container());

  RETURN_IF_ERROR(onRoot(root));

  if (!root.has_window_container())
    return base::OkStatus();

  com::android::internal::pbzero::WindowContainerProto::Decoder
      window_container(root.window_container());
  com::android::internal::pbzero::IdentifierProto::Decoder identifier(
      window_container.identifier());
  if (!identifier.has_hash_code()) {
    return base::ErrStatus("Root window container has no hash code");
  }
  int32_t root_token = identifier.hash_code();

  base::FlatHashMap<int32_t, FlatChild> unvisited_children;
  RETURN_IF_ERROR(
      BuildTokenToChildMap(service, root_token, &unvisited_children));

  return WalkChildrenPreOrderDfs(window_container, root_token,
                                 &unvisited_children, onChild, /*depth=*/0);
}

base::Status FlatListWalkStrategy::WalkChildrenPreOrderDfs(
    const com::android::internal::pbzero::WindowContainerProto::Decoder&
        window_container,
    int32_t parent_token,
    base::FlatHashMap<int32_t, FlatChild>* unvisited_children,
    const OnChildCallback& onChild,
    uint32_t depth) const {
  uint32_t index = 0;
  for (auto cit = window_container.child_tokens(); cit; ++cit) {
    if (depth >= kMaxDepth) {
      return base::ErrStatus("Window container hierarchy exceeds max depth");
    }
    com::android::internal::pbzero::IdentifierProto::Decoder child_identifier(
        *cit);
    if (!child_identifier.has_hash_code()) {
      return base::ErrStatus("Child token has no hash code");
    }
    int32_t child_token = child_identifier.hash_code();
    auto* unvisited_child = unvisited_children->Find(child_token);
    if (!unvisited_child) {
      return base::ErrStatus("Child token is unknown or listed more than once");
    }
    FlatChild flat_child = *unvisited_child;
    unvisited_children->Erase(child_token);
    com::android::internal::pbzero::WindowContainerChildProto::Decoder child(
        flat_child.child_bytes);
    RETURN_IF_ERROR(onChild(child, parent_token, index++));
    com::android::internal::pbzero::WindowContainerProto::Decoder
        child_window_container(flat_child.children_window_container);
    RETURN_IF_ERROR(WalkChildrenPreOrderDfs(child_window_container, child_token,
                                            unvisited_children, onChild,
                                            depth + 1));
  }
  return base::OkStatus();
}

base::Status FlatListWalkStrategy::BuildTokenToChildMap(
    const com::android::internal::pbzero::WindowManagerServiceDumpProto::
        Decoder& service,
    int32_t root_token,
    base::FlatHashMap<int32_t, FlatChild>* token_to_child) const {
  for (auto it = service.window_containers(); it; ++it) {
    com::android::internal::pbzero::WindowContainerChildProto::Decoder child(
        *it);
    ChildWindowContainers window_containers{};
    RETURN_IF_ERROR(GetWindowContainers(child, &window_containers));
    com::android::internal::pbzero::WindowContainerProto::Decoder
        identifier_window_container(window_containers.for_identifier);
    com::android::internal::pbzero::IdentifierProto::Decoder identifier(
        identifier_window_container.identifier());
    if (!identifier.has_hash_code()) {
      return base::ErrStatus("Window container has no hash code");
    }
    int32_t token = identifier.hash_code();
    if (token == root_token ||
        !token_to_child
             ->Insert(token, FlatChild{*it, window_containers.for_children})
             .second) {
      return base::ErrStatus("Window container token is not unique");
    }
  }
  return base::OkStatus();
}

base::Status FlatListWalkStrategy::GetWindowContainers(
    const com::android::internal::pbzero::WindowContainerChildProto::Decoder&
        child,
    ChildWindowContainers* window_containers) const {
  if (child.has_window_container()) {
    protozero::ConstBytes window_container = child.window_container();
    *window_containers = {window_container, window_container};
  } else if (child.has_display_content()) {
    com::android::internal::pbzero::DisplayContentProto::Decoder
        display_content(child.display_content());
    com::android::internal::pbzero::DisplayAreaProto::Decoder display_area(
        display_content.root_display_area());
    protozero::ConstBytes window_container = display_area.window_container();
    *window_containers = {window_container, window_container};
  } else if (child.has_display_area()) {
    com::android::internal::pbzero::DisplayAreaProto::Decoder display_area(
        child.display_area());
    protozero::ConstBytes window_container = display_area.window_container();
    *window_containers = {window_container, window_container};
  } else if (child.has_task()) {
    com::android::internal::pbzero::TaskProto::Decoder task(child.task());
    com::android::internal::pbzero::TaskFragmentProto::Decoder task_fragment(
        task.task_fragment());
    com::android::internal::pbzero::WindowContainerProto::Decoder
        task_fragment_window_container(task_fragment.window_container());
    protozero::ConstBytes for_identifier =
        task.has_task_fragment() && task_fragment.has_window_container()
            ? task_fragment.window_container()
            : task.window_container();
    protozero::ConstBytes for_children =
        task_fragment_window_container.has_child_tokens()
            ? task_fragment.window_container()
            : task.window_container();
    *window_containers = {for_identifier, for_children};
  } else if (child.has_activity()) {
    com::android::internal::pbzero::ActivityRecordProto::Decoder activity(
        child.activity());
    com::android::internal::pbzero::WindowTokenProto::Decoder window_token(
        activity.window_token());
    protozero::ConstBytes window_container = window_token.window_container();
    *window_containers = {window_container, window_container};
  } else if (child.has_window_token()) {
    com::android::internal::pbzero::WindowTokenProto::Decoder window_token(
        child.window_token());
    protozero::ConstBytes window_container = window_token.window_container();
    *window_containers = {window_container, window_container};
  } else if (child.has_window()) {
    com::android::internal::pbzero::WindowStateProto::Decoder window_state(
        child.window());
    protozero::ConstBytes window_container = window_state.window_container();
    *window_containers = {window_container, window_container};
  } else if (child.has_task_fragment()) {
    com::android::internal::pbzero::TaskFragmentProto::Decoder task_fragment(
        child.task_fragment());
    protozero::ConstBytes window_container = task_fragment.window_container();
    *window_containers = {window_container, window_container};
  } else {
    return base::ErrStatus(
        "WindowContainerChildProto has no known container type");
  }
  return base::OkStatus();
}

}  // namespace perfetto::trace_processor::winscope
