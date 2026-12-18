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

#ifndef SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_WINDOWMANAGER_WALK_STRATEGY_H_
#define SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_WINDOWMANAGER_WALK_STRATEGY_H_

#include <cstdint>
#include <functional>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/protozero/field.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/server/windowmanagerservice.pbzero.h"
#include "protos/third_party/android/frameworks/base/proto/tracing/winscope/windowmanager.pbzero.h"

namespace perfetto::trace_processor::winscope {

// Walks the window container hierarchy of a trace entry in pre-order DFS order
// and invokes the callbacks for each element. Stops the traversal on the first
// error.
class WalkStrategy {
 public:
  using OnRootCallback =
      std::function<base::Status(const com::android::internal::pbzero::
                                     RootWindowContainerProto::Decoder&)>;
  using OnChildCallback = std::function<base::Status(
      const com::android::internal::pbzero::WindowContainerChildProto::Decoder&,
      int32_t parent_token,
      uint32_t child_index)>;

  virtual base::Status Walk(
      const com::android::internal::pbzero::WindowManagerTraceEntry::Decoder&
          entry,
      const OnRootCallback& onRoot,
      const OnChildCallback& onChild) = 0;
  virtual ~WalkStrategy();
};

class HierarchyWalkStrategy : public WalkStrategy {
 public:
  HierarchyWalkStrategy();
  ~HierarchyWalkStrategy() override;

  base::Status Walk(
      const com::android::internal::pbzero::WindowManagerTraceEntry::Decoder&
          entry,
      const OnRootCallback& onRoot,
      const OnChildCallback& onChild) override;

 private:
  base::Status ParseWindowContainerChildren(
      const com::android::internal::pbzero::WindowContainerProto::Decoder&
          window_container,
      int32_t parent_token,
      const OnChildCallback& onChild);

  base::Status ParseWindowContainerChildProto(
      const com::android::internal::pbzero::WindowContainerChildProto::Decoder&
          child,
      int32_t parent_token,
      uint32_t index,
      const OnChildCallback& onChild);
};

class FlatListWalkStrategy : public WalkStrategy {
 public:
  static constexpr uint32_t kMaxDepth = 32;

  FlatListWalkStrategy();
  ~FlatListWalkStrategy() override;

  base::Status Walk(
      const com::android::internal::pbzero::WindowManagerTraceEntry::Decoder&
          entry,
      const OnRootCallback& onRoot,
      const OnChildCallback& onChild) override;

 private:
  struct ChildWindowContainers {
    protozero::ConstBytes for_identifier;
    protozero::ConstBytes for_children;
  };

  struct FlatChild {
    protozero::ConstBytes child_bytes;
    protozero::ConstBytes children_window_container;
  };

  base::Status WalkChildrenPreOrderDfs(
      const com::android::internal::pbzero::WindowContainerProto::Decoder&
          window_container,
      int32_t parent_token,
      base::FlatHashMap<int32_t, FlatChild>* unvisited_children,
      const OnChildCallback& onChild,
      uint32_t depth) const;

  base::Status BuildTokenToChildMap(
      const com::android::internal::pbzero::WindowManagerServiceDumpProto::
          Decoder& service,
      int32_t root_token,
      base::FlatHashMap<int32_t, FlatChild>* token_to_child) const;

  base::Status GetWindowContainers(
      const com::android::internal::pbzero::WindowContainerChildProto::Decoder&
          child,
      ChildWindowContainers* window_containers) const;
};

}  // namespace perfetto::trace_processor::winscope

#endif  // SRC_TRACE_PROCESSOR_PLUGINS_WINSCOPE_IMPORTER_WINDOWMANAGER_WALK_STRATEGY_H_
