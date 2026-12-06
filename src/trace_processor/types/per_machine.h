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

#ifndef SRC_TRACE_PROCESSOR_TYPES_PER_MACHINE_H_
#define SRC_TRACE_PROCESSOR_TYPES_PER_MACHINE_H_

#include <memory>

#include "perfetto/ext/base/flat_hash_map.h"
#include "src/trace_processor/types/destructible.h"

namespace perfetto::trace_processor {

class TraceProcessorContext;

// One instance of each type per machine. Owned by the machine's first context
// (TraceProcessorContext::machine_state), shared with the machine's other
// contexts by Fork(). Instances are created on first use; their addresses
// never change.
class MachineStateStore {
 public:
  MachineStateStore();
  ~MachineStateStore();

  MachineStateStore(const MachineStateStore&) = delete;
  MachineStateStore& operator=(const MachineStateStore&) = delete;
  MachineStateStore(MachineStateStore&&) = delete;
  MachineStateStore& operator=(MachineStateStore&&) = delete;

  template <typename T>
  T* GetOrCreate() {
    auto [it, inserted] = instances_.Insert(TypeKey<T>(), nullptr);
    if (inserted) {
      *it = std::make_unique<Holder<T>>();
    }
    return &static_cast<Holder<T>*>(it->get())->value;
  }

 private:
  // Lets any T be stored, including plain structs: T doesn't have to inherit
  // from Destructible.
  template <typename T>
  struct Holder : Destructible {
    Holder() : value() {}
    T value;
  };

  // RTTI-free type key (TP builds with -fno-rtti): the address of a per-type
  // static. Unique per type in a statically linked binary.
  template <typename T>
  struct TypeTag {
    static constexpr char kId = 0;
  };
  template <typename T>
  static const void* TypeKey() {
    return &TypeTag<T>::kId;
  }

  // Values are held through Destructible so the map can own any type. The
  // unique_ptr indirection keeps instance addresses stable across rehashes.
  base::FlatHashMap<const void*, std::unique_ptr<Destructible>> instances_;
};

// Returns the store of |ctx|'s machine. CHECKs that it exists: every context
// that builds a tracker with PerMachine members must have one.
MachineStateStore* MachineStateStoreFor(TraceProcessorContext* ctx);

// Marks a member as per machine: one T per machine, shared by every trace's
// instance of the declaring class. Binds once, at construction: no lookup per
// event. Unmarked members stay per (trace, machine): per trace is the default.
template <typename T>
class PerMachine {
 public:
  // Binds to |ctx|'s machine.
  explicit PerMachine(TraceProcessorContext* ctx)
      : ptr_(MachineStateStoreFor(ctx)->GetOrCreate<T>()) {}

  PerMachine(const PerMachine&) = delete;
  PerMachine& operator=(const PerMachine&) = delete;
  PerMachine(PerMachine&&) = delete;
  PerMachine& operator=(PerMachine&&) = delete;

  T* operator->() const { return ptr_; }
  T& operator*() const { return *ptr_; }

 private:
  T* const ptr_;
};

}  // namespace perfetto::trace_processor

#endif  // SRC_TRACE_PROCESSOR_TYPES_PER_MACHINE_H_
