/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "src/trace_processor/importers/perf/reader.h"

#include <stddef.h>
#include <cstdint>

#include "perfetto/base/endian.h"
#include "perfetto/trace_processor/trace_blob.h"
#include "perfetto/trace_processor/trace_blob_view.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::perf_importer {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::SizeIs;

template <typename T>
TraceBlobView TraceBlobViewFromVector(std::vector<T> nums) {
  for (T& n : nums) {
    n = base::HostToLE(n);
  }
  size_t data_size = sizeof(T) * nums.size();
  auto blob = TraceBlob::Allocate(data_size);
  memcpy(blob.mutable_data(), nums.data(), data_size);
  return TraceBlobView(std::move(blob));
}

TEST(ReaderUnittest, Read) {
  TraceBlobView tbv = TraceBlobViewFromVector(std::vector<uint64_t>{2, 4, 8});
  Reader reader(std::move(tbv), ByteOrder::kLittleEndian);
  uint64_t val;
  reader.Read(val);
  EXPECT_EQ(val, 2u);
}

TEST(ReaderUnittest, ReadOptional) {
  TraceBlobView tbv = TraceBlobViewFromVector(std::vector<uint64_t>{2, 4, 8});
  Reader reader(std::move(tbv), ByteOrder::kLittleEndian);
  std::optional<uint64_t> val;
  reader.ReadOptional(val);
  EXPECT_EQ(val, 2u);
}

TEST(ReaderUnittest, ReadVector) {
  TraceBlobView tbv =
      TraceBlobViewFromVector(std::vector<uint64_t>{2, 4, 8, 16, 32});
  Reader reader(std::move(tbv), ByteOrder::kLittleEndian);

  std::vector<uint64_t> res(3);
  reader.ReadVector(res);

  std::vector<uint64_t> valid{2, 4, 8};
  EXPECT_EQ(res, valid);
}

TEST(ReaderUnittest, Skip) {
  TraceBlobView tbv = TraceBlobViewFromVector(std::vector<uint64_t>{2, 4, 8});
  Reader reader(std::move(tbv), ByteOrder::kLittleEndian);

  reader.Skip<uint64_t>();

  uint64_t val;
  reader.Read(val);
  EXPECT_EQ(val, 4u);
}

TEST(ReaderUnittest, ReadPerfEventAttr) {
  constexpr int kDisabledBit = 0;
  constexpr int kFreqBit = 10;
  constexpr int kPreciseIpBit = 15;
  constexpr int kPreciseIpWidth = 2;
  constexpr int kSampleIdAllBit = 18;
  constexpr int kExcludeGuestBit = 20;
  constexpr int kMmap2Bit = 23;
  constexpr int kContextSwitchBit = 26;
  constexpr int kAuxOutputBit = 31;
  constexpr int kTextPokeBit = 33;
  constexpr int kSigtrapBit = 37;
  constexpr uint32_t kType = PERF_TYPE_SOFTWARE;
  constexpr uint32_t kSize = sizeof(perf_event_attr);
  constexpr uint64_t kConfig = 0x1234;
  constexpr uint64_t kSampleFreq = 4000;
  constexpr uint64_t kSampleType =
      PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ID;
  constexpr uint64_t kReadFormat = PERF_FORMAT_TOTAL_TIME_ENABLED |
                                   PERF_FORMAT_TOTAL_TIME_RUNNING |
                                   PERF_FORMAT_ID;
  constexpr uint32_t kWakeupEvents = 7;
  constexpr uint32_t kBpType = 5;
  constexpr uint64_t kBpAddr = 0x1000;
  constexpr uint64_t kBpLen = 4;
  constexpr uint64_t kBranchSampleType = 0xabcdef;
  constexpr uint64_t kSampleRegsUser = 0xff;
  constexpr uint32_t kSampleStackUser = 8192;
  constexpr int32_t kClockid = 4;
  constexpr uint64_t kSampleRegsIntr = 3;
  constexpr uint32_t kAuxWatermark = 2048;
  constexpr uint16_t kSampleMaxStack = 16;
  constexpr uint32_t kAuxSampleSize = 4096;
  constexpr uint64_t kSigData = 0x123456;
  constexpr uint64_t kConfig3 = 0x9abcdef0;

  for (ByteOrder order : {ByteOrder::kLittleEndian, ByteOrder::kBigEndian}) {
    // LE compilers allocate the first bit-field at bit 0, BE ones at bit 63.
    uint64_t flags = 0;
    auto set_flag = [order, &flags](int bit, int width = 1,
                                    uint64_t value = 1) {
      flags |=
          value << (order == ByteOrder::kLittleEndian ? bit : 64 - bit - width);
    };
    set_flag(kDisabledBit);
    set_flag(kFreqBit);
    set_flag(kPreciseIpBit, kPreciseIpWidth, 2);
    set_flag(kSampleIdAllBit);
    set_flag(kExcludeGuestBit);
    set_flag(kMmap2Bit);
    set_flag(kContextSwitchBit);
    set_flag(kAuxOutputBit);
    set_flag(kTextPokeBit);
    set_flag(kSigtrapBit);
    std::vector<uint8_t> bytes;
    auto append = [order, &bytes](auto value) {
      for (size_t i = 0; i < sizeof(value); ++i) {
        size_t shift =
            order == ByteOrder::kLittleEndian ? i : sizeof(value) - 1 - i;
        bytes.push_back(
            static_cast<uint8_t>(static_cast<uint64_t>(value) >> (8 * shift)));
      }
    };
    append(kType);
    append(kSize);
    append(kConfig);
    append(kSampleFreq);
    append(kSampleType);
    append(kReadFormat);
    append(flags);
    append(kWakeupEvents);
    append(kBpType);
    append(kBpAddr);
    append(kBpLen);
    append(kBranchSampleType);
    append(kSampleRegsUser);
    append(kSampleStackUser);
    append(kClockid);
    append(kSampleRegsIntr);
    append(kAuxWatermark);
    append(kSampleMaxStack);
    append(static_cast<uint16_t>(0));  // __reserved_2
    append(kAuxSampleSize);
    append(static_cast<uint32_t>(0));  // __reserved_3
    append(kSigData);
    append(kConfig3);
    perf_event_attr attr;
    Reader reader(TraceBlobViewFromVector(bytes), order);
    ASSERT_TRUE(reader.ReadPerfEventAttr(attr, bytes.size()));
    EXPECT_EQ(attr.type, kType);
    EXPECT_EQ(attr.size, kSize);
    EXPECT_EQ(attr.config, kConfig);
    EXPECT_EQ(attr.sample_freq, kSampleFreq);
    EXPECT_EQ(attr.sample_type, kSampleType);
    EXPECT_EQ(attr.read_format, kReadFormat);
    EXPECT_EQ(attr.disabled, 1u);
    EXPECT_EQ(attr.inherit, 0u);
    EXPECT_EQ(attr.pinned, 0u);
    EXPECT_EQ(attr.exclusive, 0u);
    EXPECT_EQ(attr.exclude_user, 0u);
    EXPECT_EQ(attr.exclude_kernel, 0u);
    EXPECT_EQ(attr.exclude_hv, 0u);
    EXPECT_EQ(attr.exclude_idle, 0u);
    EXPECT_EQ(attr.mmap, 0u);
    EXPECT_EQ(attr.comm, 0u);
    EXPECT_EQ(attr.freq, 1u);
    EXPECT_EQ(attr.inherit_stat, 0u);
    EXPECT_EQ(attr.enable_on_exec, 0u);
    EXPECT_EQ(attr.task, 0u);
    EXPECT_EQ(attr.watermark, 0u);
    EXPECT_EQ(attr.precise_ip, 2u);
    EXPECT_EQ(attr.mmap_data, 0u);
    EXPECT_EQ(attr.sample_id_all, 1u);
    EXPECT_EQ(attr.exclude_host, 0u);
    EXPECT_EQ(attr.exclude_guest, 1u);
    EXPECT_EQ(attr.exclude_callchain_kernel, 0u);
    EXPECT_EQ(attr.exclude_callchain_user, 0u);
    EXPECT_EQ(attr.mmap2, 1u);
    EXPECT_EQ(attr.comm_exec, 0u);
    EXPECT_EQ(attr.use_clockid, 0u);
    EXPECT_EQ(attr.context_switch, 1u);
    EXPECT_EQ(attr.write_backward, 0u);
    EXPECT_EQ(attr.namespaces, 0u);
    EXPECT_EQ(attr.ksymbol, 0u);
    EXPECT_EQ(attr.bpf_event, 0u);
    EXPECT_EQ(attr.aux_output, 1u);
    EXPECT_EQ(attr.cgroup, 0u);
    EXPECT_EQ(attr.text_poke, 1u);
    EXPECT_EQ(attr.build_id, 0u);
    EXPECT_EQ(attr.inherit_thread, 0u);
    EXPECT_EQ(attr.remove_on_exec, 0u);
    EXPECT_EQ(attr.sigtrap, 1u);
    EXPECT_EQ(attr.wakeup_events, kWakeupEvents);
    EXPECT_EQ(attr.bp_type, kBpType);
    EXPECT_EQ(attr.bp_addr, kBpAddr);
    EXPECT_EQ(attr.bp_len, kBpLen);
    EXPECT_EQ(attr.branch_sample_type, kBranchSampleType);
    EXPECT_EQ(attr.sample_regs_user, kSampleRegsUser);
    EXPECT_EQ(attr.sample_stack_user, kSampleStackUser);
    EXPECT_EQ(attr.clockid, kClockid);
    EXPECT_EQ(attr.sample_regs_intr, kSampleRegsIntr);
    EXPECT_EQ(attr.aux_watermark, kAuxWatermark);
    EXPECT_EQ(attr.sample_max_stack, kSampleMaxStack);
    EXPECT_EQ(attr.aux_sample_size, kAuxSampleSize);
    EXPECT_EQ(attr.sig_data, kSigData);
    EXPECT_EQ(attr.config3, kConfig3);
  }
}

}  // namespace
}  // namespace perfetto::trace_processor::perf_importer
