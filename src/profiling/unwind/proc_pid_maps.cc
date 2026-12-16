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

#include "src/profiling/unwind/proc_pid_maps.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

namespace perfetto {
namespace profiling {
namespace {

bool PassSpace(char** p) {
  if (**p != ' ') {
    return false;
  }
  while (**p == ' ') {
    (*p)++;
  }
  return true;
}

bool PassXdigit(char** p) {
  if (!isxdigit(static_cast<unsigned char>(**p))) {
    return false;
  }
  do {
    (*p)++;
  } while (isxdigit(static_cast<unsigned char>(**p)));
  return true;
}

// Parses a line given p pointing at proc/<pid>/maps content buffer and returns
// true on success and false on failure parsing. The next end of line will be
// replaced by null character and the immediate offset after the parsed line
// will be returned in next_line.
//
// Example of how a parsed line looks:
// 00400000-00409000 r-xp 00000000 fc:00 426998  /usr/lib/gvfs/gvfsd-http
bool ParseMapsFileLine(char* p,
                       uint64_t& start_addr,
                       uint64_t& end_addr,
                       uint16_t& flags,
                       uint64_t& pgoff,
                       char** name,
                       char** next_line) {
  // Make end of line be null
  *next_line = strchr(p, '\n');
  if (*next_line != nullptr) {
    **next_line = '\0';
    (*next_line)++;
  }

  char* end;
  // start_addr
  start_addr = strtoull(p, &end, 16);
  if (end == p || *end != '-') {
    return false;
  }
  p = end + 1;
  // end_addr
  end_addr = strtoull(p, &end, 16);
  if (end == p) {
    return false;
  }
  p = end;
  if (!PassSpace(&p)) {
    return false;
  }
  // flags
  flags = 0;
  if (*p == 'r') {
    flags = static_cast<uint16_t>(flags | PROT_READ);
  } else if (*p != '-') {
    return false;
  }
  p++;
  if (*p == 'w') {
    flags = static_cast<uint16_t>(flags | PROT_WRITE);
  } else if (*p != '-') {
    return false;
  }
  p++;
  if (*p == 'x') {
    flags = static_cast<uint16_t>(flags | PROT_EXEC);
  } else if (*p != '-') {
    return false;
  }
  p++;
  if (*p != 'p' && *p != 's') {
    return false;
  }

  p++;
  if (!PassSpace(&p)) {
    return false;
  }
  // pgoff
  pgoff = strtoull(p, &end, 16);
  if (end == p) {
    return false;
  }
  p = end;
  if (!PassSpace(&p)) {
    return false;
  }
  // major:minor
  if (!PassXdigit(&p) || *p++ != ':' || !PassXdigit(&p) || !PassSpace(&p)) {
    return false;
  }
  // inode (validated but unused)
  (void)strtoull(p, &end, 10);
  if (end == p) {
    return false;
  }
  p = end;

  if (*p != '\0' && !PassSpace(&p)) {
    return false;
  }

  *name = p;

  return true;
}

}  // namespace

bool ReadMapFileContent(char* content, const MapInfoCallback& callback) {
  uint64_t start_addr;
  uint64_t end_addr;
  uint16_t flags;
  uint64_t pgoff;
  char* line_start = content;
  char* next_line;
  char* name;

  while (line_start != nullptr && *line_start != '\0') {
    bool parsed = ParseMapsFileLine(line_start, start_addr, end_addr, flags,
                                    pgoff, &name, &next_line);
    if (!parsed) {
      return false;
    }

    line_start = next_line;
    callback(MapInfo(start_addr, end_addr, flags, pgoff, name));
  }
  return true;
}

}  // namespace profiling
}  // namespace perfetto
