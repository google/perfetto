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

#include "src/trace_processor/importers/common/yearless_time.h"

#include <cstdint>

#include "perfetto/base/time.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

using base::MkTime;

int64_t Resolve(YearlessTimeResolver& r, int month, int day) {
  return r.ToEpochS(month, day, 12, 0, 0);
}

TEST(YearlessTimeResolverTest, FirstLineTakesTheReferenceYear) {
  YearlessTimeResolver r(MkTime(2024, 6, 15, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 3, 1), MkTime(2024, 3, 1, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, FirstLineAfterTheReferenceIsLastYear) {
  YearlessTimeResolver r(MkTime(2024, 6, 15, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 9, 1), MkTime(2023, 9, 1, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, FirstLineJustAfterTheReferenceKeepsItsYear) {
  YearlessTimeResolver r(MkTime(2024, 6, 15, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 6, 20), MkTime(2024, 6, 20, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, CrossesNewYear) {
  YearlessTimeResolver r(MkTime(2025, 1, 2, 0, 0, 0));
  EXPECT_EQ(r.ToEpochS(12, 31, 23, 59, 59), MkTime(2024, 12, 31, 23, 59, 59));
  EXPECT_EQ(r.ToEpochS(1, 1, 0, 0, 1), MkTime(2025, 1, 1, 0, 0, 1));
}

TEST(YearlessTimeResolverTest, LogLongerThanHalfAYear) {
  YearlessTimeResolver r(MkTime(2025, 1, 10, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 2, 1), MkTime(2024, 2, 1, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 8, 1), MkTime(2024, 8, 1, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 12, 30), MkTime(2024, 12, 30, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 5), MkTime(2025, 1, 5, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, LinesSlightlyOutOfOrderKeepTheirYear) {
  YearlessTimeResolver r(MkTime(2024, 12, 31, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 6, 10), MkTime(2024, 6, 10, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 5, 1), MkTime(2024, 5, 1, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, StrayEarlyBootLineDoesNotMoveLaterLines) {
  YearlessTimeResolver r(MkTime(2021, 8, 25, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 8, 24), MkTime(2021, 8, 24, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 1), MkTime(2021, 1, 1, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 8, 24), MkTime(2021, 8, 24, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 1), MkTime(2021, 1, 1, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 8, 24), MkTime(2021, 8, 24, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, StepBackAcrossNewYear) {
  YearlessTimeResolver r(MkTime(2021, 6, 1, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 2), MkTime(2021, 1, 2, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 12, 31), MkTime(2020, 12, 31, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, WrongClockFirstLineDoesNotMoveTheLog) {
  YearlessTimeResolver r(MkTime(2025, 2, 10, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 1), MkTime(2025, 1, 1, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 11, 15), MkTime(2024, 11, 15, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 12, 31), MkTime(2024, 12, 31, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 2), MkTime(2025, 1, 2, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 2, 9), MkTime(2025, 2, 9, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, GapAcrossNewYear) {
  YearlessTimeResolver r(MkTime(2025, 2, 10, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 12, 18), MkTime(2024, 12, 18, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 25), MkTime(2025, 1, 25, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 2, 9), MkTime(2025, 2, 9, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, GapOfMonthsKeepsTheYear) {
  YearlessTimeResolver r(MkTime(2024, 12, 1, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 2, 1), MkTime(2024, 2, 1, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 10, 1), MkTime(2024, 10, 1, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, NeverAWeekPastTheReference) {
  YearlessTimeResolver r(MkTime(2025, 1, 10, 0, 0, 0));
  // Each line crosses New Year from the one before; none may pass the
  // reference, so the years don't climb.
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(Resolve(r, 12, 31), MkTime(2024, 12, 31, 12, 0, 0));
    EXPECT_EQ(Resolve(r, 1, 1), MkTime(2025, 1, 1, 12, 0, 0));
  }
  EXPECT_EQ(Resolve(r, 6, 1), MkTime(2024, 6, 1, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, ClockNearTheEpochStaysIn1970) {
  YearlessTimeResolver r(5 * 60);
  EXPECT_EQ(Resolve(r, 9, 8), MkTime(1970, 9, 8, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 9, 9), MkTime(1970, 9, 9, 12, 0, 0));
}

TEST(YearlessTimeResolverTest, RestartPicksTheYearAgain) {
  YearlessTimeResolver r(MkTime(2025, 1, 2, 0, 0, 0));
  EXPECT_EQ(Resolve(r, 12, 30), MkTime(2024, 12, 30, 12, 0, 0));
  EXPECT_EQ(Resolve(r, 1, 1), MkTime(2025, 1, 1, 12, 0, 0));
  r.Restart();
  EXPECT_EQ(Resolve(r, 11, 20), MkTime(2024, 11, 20, 12, 0, 0));
}

}  // namespace
}  // namespace perfetto::trace_processor
