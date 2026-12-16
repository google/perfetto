/*
 * Copyright (C) 2018 The Android Open Source Project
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

#ifndef SRC_PROFILING_UNWIND_PROC_PID_MAPS_H_
#define SRC_PROFILING_UNWIND_PROC_PID_MAPS_H_

// Adapted from android-libprocinfo/include/procinfo/process_map.h

#include <cstdint>
#include <functional>
#include <string>

namespace perfetto {
namespace profiling {

struct MapInfo {
  uint64_t start;
  uint64_t end;
  uint16_t flags;
  uint64_t pgoff;
  std::string name;

  MapInfo(uint64_t start_addr,
          uint64_t end_addr,
          uint16_t map_flags,
          uint64_t map_pgoff,
          const char* map_name)
      : start(start_addr),
        end(end_addr),
        flags(map_flags),
        pgoff(map_pgoff),
        name(map_name) {}
};

using MapInfoCallback = std::function<void(const MapInfo&)>;

// Parses /proc/<pid>/maps contents in-place (mutates newlines to NUL bytes)
// and invokes |callback| for each mapping. Returns false on parse error.
bool ReadMapFileContent(char* content, const MapInfoCallback& callback);

}  // namespace profiling
}  // namespace perfetto
#endif  // SRC_PROFILING_UNWIND_PROC_PID_MAPS_H_
