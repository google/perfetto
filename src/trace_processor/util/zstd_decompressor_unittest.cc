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

#include "src/trace_processor/util/zstd_decompressor.h"

#include "src/trace_processor/util/decompressor.h"

#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <zstd.h>

#include "perfetto/base/logging.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor::util {
namespace {

std::vector<uint8_t> Compress(const std::string& input) {
  size_t bound = ZSTD_compressBound(input.size());
  std::vector<uint8_t> out(bound);
  size_t sz = ZSTD_compress(out.data(), out.size(), input.data(), input.size(),
                            /*level=*/3);
  PERFETTO_CHECK(!ZSTD_isError(sz));
  out.resize(sz);
  return out;
}

std::string RandomString(size_t size) {
  std::default_random_engine rnd(0);
  std::uniform_int_distribution<> dist(0, 255);
  std::string s(size, '\0');
  for (char& c : s)
    c = static_cast<char>(dist(rnd));
  return s;
}

std::string ToString(const DecompressedBuffer& buf) {
  return std::string(reinterpret_cast<const char*>(buf.data.get()), buf.size);
}

TEST(ZstdUtilsTest, DecompressToBufferRoundTrip) {
  std::string input = "the quick brown fox jumps over the lazy dog";
  std::vector<uint8_t> compressed = Compress(input);

  std::optional<DecompressedBuffer> out = DecompressToBuffer(
      CompressionType::kZstd, compressed.data(), compressed.size());
  ASSERT_TRUE(out);
  EXPECT_EQ(ToString(*out), input);
}

TEST(ZstdUtilsTest, DecompressToBufferEmpty) {
  std::vector<uint8_t> compressed = Compress("");
  std::optional<DecompressedBuffer> out = DecompressToBuffer(
      CompressionType::kZstd, compressed.data(), compressed.size());
  ASSERT_TRUE(out);
  EXPECT_EQ(out->size, 0u);
}

TEST(ZstdUtilsTest, DecompressToBufferCorrupt) {
  // Valid zstd magic followed by garbage.
  std::vector<uint8_t> bad = {0x28, 0xB5, 0x2F, 0xFD, 0x01, 0x02, 0x03, 0x04};
  std::optional<DecompressedBuffer> out =
      DecompressToBuffer(CompressionType::kZstd, bad.data(), bad.size());
  EXPECT_FALSE(out);
}

TEST(ZstdUtilsTest, DecompressToBufferMultiFrame) {
  // Concatenated same-codec frames (e.g. pzstd output) must decode to the end,
  // not stop after the first frame.
  std::vector<uint8_t> compressed = Compress("frame-one");
  std::vector<uint8_t> second = Compress("frame-two");
  compressed.insert(compressed.end(), second.begin(), second.end());

  std::optional<DecompressedBuffer> out = DecompressToBuffer(
      CompressionType::kZstd, compressed.data(), compressed.size());
  ASSERT_TRUE(out);
  EXPECT_EQ(ToString(*out), "frame-oneframe-two");
}

TEST(ZstdUtilsTest, DecompressToBufferTruncated) {
  // A stream cut mid-frame must yield nothing, not silent partial data.
  std::string input = RandomString(64 * 1024);
  std::vector<uint8_t> compressed = Compress(input);
  compressed.resize(compressed.size() / 2);

  std::optional<DecompressedBuffer> out = DecompressToBuffer(
      CompressionType::kZstd, compressed.data(), compressed.size());
  EXPECT_FALSE(out);
}

// Wraps a ZstdDecompressor, recording the size of each output buffer it is
// given.
class RecordingDecompressor : public Decompressor {
 public:
  void Feed(const uint8_t* data, size_t size) override {
    impl_.Feed(data, size);
  }
  Result ExtractOutput(uint8_t* out, size_t out_capacity) override {
    capacities.push_back(out_capacity);
    return impl_.ExtractOutput(out, out_capacity);
  }
  void Reset() override { impl_.Reset(); }
  size_t AvailIn() const override { return impl_.AvailIn(); }
  std::optional<uint64_t> PeekFrameContentSize() const override {
    return impl_.PeekFrameContentSize();
  }

  std::vector<size_t> capacities;

 private:
  ZstdDecompressor impl_;
};

TEST(ZstdUtilsTest, DecompressToBufferSizedFromHeader) {
  // Expands by much more than 4x, so guessing the size would need regrows.
  std::string random = RandomString(16 * 1000);
  std::string input;
  for (size_t i = 0; i < random.size(); i += 16) {
    input += random.substr(i, 16) + std::string(300, 'a');
  }
  std::vector<uint8_t> compressed = Compress(input);
  ASSERT_GT(input.size(), compressed.size() * 8);

  RecordingDecompressor decompressor;
  std::optional<DecompressedBuffer> out =
      DecompressToBuffer(decompressor, compressed.data(), compressed.size(),
                         FrameMode::kSingleFrame);
  ASSERT_TRUE(out);
  EXPECT_EQ(ToString(*out), input);
  EXPECT_EQ(decompressor.capacities, std::vector<size_t>{input.size()});
}

TEST(ZstdUtilsTest, DecompressToBufferAboveTrustedRatio) {
  // Compresses so well that the recorded size is not trusted up front.
  std::string input(8 * 1024 * 1024, 'a');
  std::vector<uint8_t> compressed = Compress(input);

  RecordingDecompressor decompressor;
  std::optional<DecompressedBuffer> out =
      DecompressToBuffer(decompressor, compressed.data(), compressed.size(),
                         FrameMode::kSingleFrame);
  ASSERT_TRUE(out);
  EXPECT_EQ(ToString(*out), input);
  EXPECT_LT(decompressor.capacities[0], input.size());
}

TEST(ZstdUtilsTest, DecompressToBufferHugeSizeInHeader) {
  // A corrupt frame claiming to hold 2^62 bytes must fail, not allocate them.
  // Magic, descriptor (8 byte content size, single segment), content size, then
  // an invalid block.
  std::vector<uint8_t> bad = {0x28, 0xB5, 0x2F, 0xFD, 0xE0, 0x00, 0x00, 0x00,
                              0x00, 0x00, 0x00, 0x00, 0x40, 0xFF, 0xFF, 0xFF};
  ASSERT_EQ(ZSTD_getFrameContentSize(bad.data(), bad.size()), 1ull << 62);
  EXPECT_FALSE(
      DecompressToBuffer(CompressionType::kZstd, bad.data(), bad.size()));
}

TEST(ZstdUtilsTest, DecompressToBufferEmptyFirstFrame) {
  // The first frame's size says nothing about how much follows it.
  std::vector<uint8_t> compressed = Compress("");
  std::string input = RandomString(64 * 1024);
  std::vector<uint8_t> second = Compress(input);
  compressed.insert(compressed.end(), second.begin(), second.end());

  std::optional<DecompressedBuffer> out = DecompressToBuffer(
      CompressionType::kZstd, compressed.data(), compressed.size());
  ASSERT_TRUE(out);
  EXPECT_EQ(ToString(*out), input);
}

TEST(ZstdUtilsTest, PeekFrameContentSizeUnknown) {
  ZstdDecompressor decompressor;
  EXPECT_EQ(decompressor.PeekFrameContentSize(), std::nullopt);

  // Streaming without declaring the size up front leaves it out of the header.
  std::string input = "frame-one";
  std::vector<uint8_t> compressed(ZSTD_compressBound(input.size()));
  ZSTD_CCtx* cctx = ZSTD_createCCtx();
  ZSTD_inBuffer in = {input.data(), input.size(), 0};
  ZSTD_outBuffer out = {compressed.data(), compressed.size(), 0};
  ZSTD_compressStream2(cctx, &out, &in, ZSTD_e_continue);
  ASSERT_EQ(ZSTD_compressStream2(cctx, &out, &in, ZSTD_e_end), 0u);
  ZSTD_freeCCtx(cctx);

  decompressor.Feed(compressed.data(), out.pos);
  EXPECT_EQ(decompressor.PeekFrameContentSize(), std::nullopt);
  std::optional<DecompressedBuffer> buf =
      DecompressToBuffer(CompressionType::kZstd, compressed.data(), out.pos);
  ASSERT_TRUE(buf);
  EXPECT_EQ(ToString(*buf), input);
}

// Drives the streaming path with a tiny output buffer so the internal zstd
// block buffer must be flushed across multiple ExtractOutput() calls. This is
// the case the whole-file DecompressingTraceReader relies on.
TEST(ZstdUtilsTest, StreamingSmallOutputBuffer) {
  std::string input = RandomString(200 * 1024);
  std::vector<uint8_t> compressed = Compress(input);

  ZstdDecompressor decompressor;
  std::vector<uint8_t> out;
  decompressor.Feed(compressed.data(), compressed.size());
  ZstdDecompressor::Result result;
  do {
    uint8_t buf[512];
    result = decompressor.ExtractOutput(buf, sizeof(buf));
    ASSERT_NE(result.ret, ZstdDecompressor::ResultCode::kError);
    out.insert(out.end(), buf, buf + result.bytes_written);
  } while (result.ret == ZstdDecompressor::ResultCode::kOk);

  EXPECT_EQ(result.ret, ZstdDecompressor::ResultCode::kEof);
  ASSERT_EQ(out.size(), input.size());
  EXPECT_EQ(std::string(out.begin(), out.end()), input);
}

TEST(ZstdUtilsTest, MultiFrame) {
  std::vector<uint8_t> compressed = Compress("frame-one");
  std::vector<uint8_t> second = Compress("frame-two");
  compressed.insert(compressed.end(), second.begin(), second.end());

  ZstdDecompressor decompressor;
  decompressor.Feed(compressed.data(), compressed.size());
  std::string out;
  for (;;) {
    uint8_t buf[1024];
    auto result = decompressor.ExtractOutput(buf, sizeof(buf));
    ASSERT_NE(result.ret, ZstdDecompressor::ResultCode::kError);
    out.append(reinterpret_cast<char*>(buf), result.bytes_written);
    if (result.ret == ZstdDecompressor::ResultCode::kEof) {
      decompressor.Reset();
      if (decompressor.AvailIn() == 0)
        break;
    } else if (result.ret == ZstdDecompressor::ResultCode::kNeedsMoreInput) {
      break;
    }
  }
  EXPECT_EQ(out, "frame-oneframe-two");
}

}  // namespace
}  // namespace perfetto::trace_processor::util
