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

#include <string>

#include "perfetto/ext/base/file_utils.h"
#include "perfetto/protozero/field.h"
#include "src/base/test/utils.h"
#include "src/protovm/program_decoder.h"
#include "src/protovm/test/utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace protovm {
namespace test {

// This test lives in perfetto_integrationtests (not perfetto_unittests)
// because it reads test/data/protovm_surfaceflinger.pftrace, which is
// downloaded by tools/test_data and is not available to embedders (e.g.
// Chromium) that build perfetto_unittests.
TEST(ProgramDecoderTest, MemoryUsage_SurfaceFlinger) {
  std::string trace;
  ASSERT_TRUE(base::ReadFile(
      base::GetTestDataPath("test/data/protovm_surfaceflinger.pftrace"),
      &trace));
  protozero::ConstBytes program_bytes = ExtractProgram(trace);
  StatusOr<Program> program = DecodeProgram(program_bytes);
  ASSERT_TRUE(program.IsOk());
  ASSERT_LE(program->GetMemoryUsageBytes(), 1712u);
}

}  // namespace test
}  // namespace protovm
}  // namespace perfetto
