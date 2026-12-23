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

#include "src/profiling/memory/shared_ring_buffer.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <unordered_map>

#include "perfetto/base/build_config.h"
#include "perfetto/ext/base/scoped_file.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/ext/base/utils.h"
#include "test/gtest_and_gmock.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
#include <linux/memfd.h>
#include <sys/syscall.h>
#endif

namespace perfetto {
namespace profiling {
namespace {

std::string ToString(const SharedRingBuffer::Buffer& buf_and_size) {
  return std::string(reinterpret_cast<const char*>(&buf_and_size.data[0]),
                     buf_and_size.size);
}

constexpr size_t kMaxMetaPageSize = 65536;

base::ScopedFile CreateBackingFd(size_t total_size) {
  base::ScopedFile fd;
#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  bool is_memfd = false;
  fd.reset(static_cast<int>(syscall(__NR_memfd_create, "heapprofd_ringbuf_test",
                                    MFD_CLOEXEC | MFD_ALLOW_SEALING)));
  is_memfd = !!fd;
#endif
  if (!fd) {
    fd = base::TempFile::Create(base::TempFile::LinkMode::kUnlinked)
             .ValueOrDie()
             .ReleaseFD();
  }
  PERFETTO_CHECK(fd);
  PERFETTO_CHECK(ftruncate(fd.get(), static_cast<off_t>(total_size)) == 0);
#if PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  if (is_memfd) {
    PERFETTO_CHECK(fcntl(*fd, F_ADD_SEALS,
                         F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0);
  }
#endif
  return fd;
}

bool TryWrite(SharedRingBuffer* wr, const char* src, size_t size) {
  SharedRingBuffer::Buffer buf;
  {
    auto lock = wr->AcquireLock(ScopedSpinlock::Mode::Try);
    if (!lock.locked())
      return false;
    buf = wr->BeginWrite(lock, size);
  }
  if (!buf)
    return false;
  memcpy(buf.data, src, size);
  wr->EndWrite(std::move(buf));
  return true;
}

void StructuredTest(SharedRingBuffer* wr, SharedRingBuffer* rd) {
  ASSERT_TRUE(wr);
  ASSERT_TRUE(wr->is_valid());
  ASSERT_TRUE(wr->size() == rd->size());
  const size_t buf_size = wr->size();

  // Test small writes.
  ASSERT_TRUE(TryWrite(wr, "foo", 4));
  ASSERT_TRUE(TryWrite(wr, "bar", 4));

  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(buf_and_size.size, 4u);
    ASSERT_STREQ(reinterpret_cast<const char*>(&buf_and_size.data[0]), "foo");
    rd->EndRead(std::move(buf_and_size));
  }
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(buf_and_size.size, 4u);
    ASSERT_STREQ(reinterpret_cast<const char*>(&buf_and_size.data[0]), "bar");
    rd->EndRead(std::move(buf_and_size));
  }

  for (int i = 0; i < 3; i++) {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(buf_and_size.data, nullptr);
    ASSERT_EQ(buf_and_size.size, 0u);
  }

  // Test extremely large writes (fill the buffer)
  for (int i = 0; i < 3; i++) {
    // TryWrite precisely |buf_size| bytes (minus the size header itself).
    std::string data(buf_size - sizeof(uint64_t), '.' + static_cast<char>(i));
    ASSERT_TRUE(TryWrite(wr, data.data(), data.size()));
    ASSERT_FALSE(TryWrite(wr, data.data(), data.size()));
    ASSERT_FALSE(TryWrite(wr, "?", 1));

    // And read it back
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), data);
    rd->EndRead(std::move(buf_and_size));
  }

  // Test large writes that wrap.
  std::string data(buf_size / 4 * 3 - sizeof(uint64_t), '!');
  ASSERT_TRUE(TryWrite(wr, data.data(), data.size()));
  ASSERT_FALSE(TryWrite(wr, data.data(), data.size()));
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), data);
    rd->EndRead(std::move(buf_and_size));
  }
  data = std::string(base::GetSysPageSize() - sizeof(uint64_t), '#');
  for (int i = 0; i < 4; i++)
    ASSERT_TRUE(TryWrite(wr, data.data(), data.size()));

  for (int i = 0; i < 4; i++) {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(buf_and_size.size, data.size());
    ASSERT_EQ(ToString(buf_and_size), data);
    rd->EndRead(std::move(buf_and_size));
  }

  // Test misaligned writes.
  ASSERT_TRUE(TryWrite(wr, "1", 1));
  ASSERT_TRUE(TryWrite(wr, "22", 2));
  ASSERT_TRUE(TryWrite(wr, "333", 3));
  ASSERT_TRUE(TryWrite(wr, "55555", 5));
  ASSERT_TRUE(TryWrite(wr, "7777777", 7));
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), "1");
    rd->EndRead(std::move(buf_and_size));
  }
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), "22");
    rd->EndRead(std::move(buf_and_size));
  }
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), "333");
    rd->EndRead(std::move(buf_and_size));
  }
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), "55555");
    rd->EndRead(std::move(buf_and_size));
  }
  {
    auto buf_and_size = rd->BeginRead();
    ASSERT_EQ(ToString(buf_and_size), "7777777");
    rd->EndRead(std::move(buf_and_size));
  }
}

TEST(SharedRingBufferTest, ReadShutdown) {
  const size_t kBufSize = base::GetSysPageSize() * 4;
  std::optional<SharedRingBuffer> wr = SharedRingBuffer::Create(kBufSize);
  ASSERT_TRUE(wr);
  SharedRingBuffer rd =
      *SharedRingBuffer::Attach(base::ScopedFile(dup(wr->fd())));
  auto buf = rd.BeginRead();
  wr = std::nullopt;
  rd.EndRead(std::move(buf));
}

TEST(SharedRingBufferTest, WriteShutdown) {
  const size_t kBufSize = base::GetSysPageSize() * 4;
  std::optional<SharedRingBuffer> rd = SharedRingBuffer::Create(kBufSize);
  ASSERT_TRUE(rd);
  SharedRingBuffer wr =
      *SharedRingBuffer::Attach(base::ScopedFile(dup(rd->fd())));
  SharedRingBuffer::Buffer buf;
  {
    auto lock = wr.AcquireLock(ScopedSpinlock::Mode::Blocking);
    buf = wr.BeginWrite(lock, 10);
  }
  rd = std::nullopt;
  memset(buf.data, 0, buf.size);
  wr.EndWrite(std::move(buf));
}

TEST(SharedRingBufferTest, SingleThreadSameInstance) {
  const size_t kBufSize = base::GetSysPageSize() * 4;
  std::optional<SharedRingBuffer> buf = SharedRingBuffer::Create(kBufSize);
  StructuredTest(&*buf, &*buf);
}

TEST(SharedRingBufferTest, SingleThreadAttach) {
  const size_t kBufSize = base::GetSysPageSize() * 4;
  std::optional<SharedRingBuffer> buf1 = SharedRingBuffer::Create(kBufSize);
  std::optional<SharedRingBuffer> buf2 =
      SharedRingBuffer::Attach(base::ScopedFile(dup(buf1->fd())));
  StructuredTest(&*buf1, &*buf2);
}

TEST(SharedRingBufferTest, MultiThreadingTest) {
  const size_t kBufSize = base::GetSysPageSize() * 1024;  // 4 MB
  SharedRingBuffer rd = *SharedRingBuffer::Create(kBufSize);
  SharedRingBuffer wr =
      *SharedRingBuffer::Attach(base::ScopedFile(dup(rd.fd())));

  std::mutex mutex;
  std::unordered_map<std::string, int64_t> expected_contents;
  std::atomic<bool> writers_enabled{false};

  auto writer_thread_fn = [&wr, &expected_contents, &mutex,
                           &writers_enabled](size_t thread_id) {
    while (!writers_enabled.load()) {
    }
    std::minstd_rand0 rnd_engine(static_cast<uint32_t>(thread_id));
    std::uniform_int_distribution<size_t> dist(1, base::GetSysPageSize() * 8);
    for (int i = 0; i < 1000; i++) {
      size_t size = dist(rnd_engine);
      ASSERT_GT(size, 0u);
      std::string data;
      data.resize(size);
      std::generate(data.begin(), data.end(), rnd_engine);
      if (TryWrite(&wr, data.data(), data.size())) {
        std::lock_guard<std::mutex> lock(mutex);
        expected_contents[std::move(data)]++;
      } else {
        std::this_thread::yield();
      }
    }
  };

  auto reader_thread_fn = [&rd, &expected_contents, &mutex, &writers_enabled] {
    for (;;) {
      auto buf_and_size = rd.BeginRead();
      if (!buf_and_size) {
        if (!writers_enabled.load()) {
          // Failing to read after the writers are done means that there is no
          // data left in the ring buffer.
          return;
        }
        std::this_thread::yield();
        continue;
      }
      ASSERT_GT(buf_and_size.size, 0u);
      std::string data = ToString(buf_and_size);
      std::lock_guard<std::mutex> lock(mutex);
      expected_contents[std::move(data)]--;
      rd.EndRead(std::move(buf_and_size));
    }
  };

  constexpr size_t kNumWriterThreads = 4;
  std::array<std::thread, kNumWriterThreads> writer_threads;
  for (size_t i = 0; i < kNumWriterThreads; i++)
    writer_threads[i] = std::thread(writer_thread_fn, i);

  writers_enabled.store(true);

  std::thread reader_thread(reader_thread_fn);

  for (size_t i = 0; i < kNumWriterThreads; i++)
    writer_threads[i].join();

  writers_enabled.store(false);

  reader_thread.join();
}

TEST(SharedRingBufferTest, InvalidSize) {
  EXPECT_EQ(SharedRingBuffer::Create(0), std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Create(base::GetSysPageSize() * 3), std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Create(std::numeric_limits<size_t>::max()),
            std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Create(size_t{1} << (sizeof(size_t) * 8 - 1)),
            std::nullopt);
  const size_t kBufSize = base::GetSysPageSize() * 4 + 1;
  std::optional<SharedRingBuffer> wr = SharedRingBuffer::Create(kBufSize);
  EXPECT_EQ(wr, std::nullopt);
}

TEST(SharedRingBufferTest, CreateMinimumSize) {
  const size_t page_size = base::GetSysPageSize();
  std::optional<SharedRingBuffer> wr = SharedRingBuffer::Create(page_size);
  ASSERT_TRUE(wr);
  EXPECT_EQ(wr->size(), page_size);

  std::optional<SharedRingBuffer> rd =
      SharedRingBuffer::Attach(base::ScopedFile(dup(wr->fd())));
  ASSERT_TRUE(rd);
  EXPECT_EQ(rd->size(), page_size);

  const std::string chunk(page_size * 3 / 4, 'a');
  for (int i = 0; i < 2; i++) {
    ASSERT_TRUE(TryWrite(&*wr, chunk.data(), chunk.size()));
    auto buf = rd->BeginRead();
    ASSERT_EQ(ToString(buf), chunk);
    rd->EndRead(std::move(buf));
  }
}

TEST(SharedRingBufferTest, AttachLargerMetaPageSize) {
  const size_t page_size = base::GetSysPageSize();
  if (page_size >= kMaxMetaPageSize) {
    GTEST_SKIP() << "Host page size already at max supported metadata size";
  }

  // Simulate attaching from a smaller-page-size process (e.g. 4 KiB compat) to
  // a buffer created by a larger-page-size daemon (e.g. 16 KiB heapprofd).
  const size_t meta_size = std::min<size_t>(page_size * 4, kMaxMetaPageSize);
  const size_t data_size = meta_size * 4;
  base::ScopedFile fd = CreateBackingFd(meta_size + data_size);

  std::optional<SharedRingBuffer> wr =
      SharedRingBuffer::Attach(base::ScopedFile(dup(*fd)));
  std::optional<SharedRingBuffer> rd = SharedRingBuffer::Attach(std::move(fd));
  ASSERT_TRUE(wr);
  ASSERT_TRUE(rd);
  EXPECT_EQ(wr->size(), data_size);
  EXPECT_EQ(rd->size(), data_size);

  StructuredTest(&*wr, &*rd);

  SharedRingBuffer moved(std::move(*rd));
  EXPECT_FALSE(rd->is_valid());
  EXPECT_TRUE(moved.is_valid());
  EXPECT_EQ(moved.size(), data_size);
}

TEST(SharedRingBufferTest, AttachLargerMetaPageSizeMinimalData) {
  const size_t page_size = base::GetSysPageSize();
  if (page_size >= kMaxMetaPageSize) {
    GTEST_SKIP() << "Host page size already at max supported metadata size";
  }

  // Single-set-bit backing file size: data_size == meta_size
  // (e.g. 16 KiB meta + 16 KiB data = 32 KiB).
  const size_t meta_size = std::min<size_t>(page_size * 4, kMaxMetaPageSize);
  base::ScopedFile fd = CreateBackingFd(meta_size * 2);

  std::optional<SharedRingBuffer> wr =
      SharedRingBuffer::Attach(base::ScopedFile(dup(*fd)));
  std::optional<SharedRingBuffer> rd = SharedRingBuffer::Attach(std::move(fd));
  ASSERT_TRUE(wr);
  ASSERT_TRUE(rd);
  EXPECT_EQ(wr->size(), meta_size);
  EXPECT_EQ(rd->size(), meta_size);

  // Exercise wrap-around across the second mmap alias at offset = meta_size.
  const std::string chunk(meta_size * 3 / 4, 'x');
  for (int i = 0; i < 2; i++) {
    ASSERT_TRUE(TryWrite(&*wr, chunk.data(), chunk.size()));
    auto buf = rd->BeginRead();
    ASSERT_EQ(ToString(buf), chunk);
    rd->EndRead(std::move(buf));
  }
}

TEST(SharedRingBufferTest, AttachInvalidSizes) {
  const size_t page_size = base::GetSysPageSize();
  EXPECT_EQ(SharedRingBuffer::Attach(CreateBackingFd(0)), std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Attach(CreateBackingFd(page_size)), std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Attach(CreateBackingFd(page_size * 4 + 1)),
            std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Attach(CreateBackingFd(page_size * 7)),
            std::nullopt);

  const size_t oversized_meta =
      std::max<size_t>(page_size, kMaxMetaPageSize) * 2;
  EXPECT_EQ(SharedRingBuffer::Attach(CreateBackingFd(oversized_meta * 2)),
            std::nullopt);
  EXPECT_EQ(SharedRingBuffer::Attach(
                CreateBackingFd(oversized_meta + oversized_meta * 2)),
            std::nullopt);

  if (page_size > 4096) {
    EXPECT_EQ(SharedRingBuffer::Attach(CreateBackingFd(4096 + page_size * 4)),
              std::nullopt);
  }
}

TEST(SharedRingBufferTest, EmptyWrite) {
  const size_t kBufSize = base::GetSysPageSize() * 4;
  std::optional<SharedRingBuffer> wr = SharedRingBuffer::Create(kBufSize);
  ASSERT_TRUE(wr);
  SharedRingBuffer::Buffer buf;
  {
    auto lock = wr->AcquireLock(ScopedSpinlock::Mode::Try);
    ASSERT_TRUE(lock.locked());
    buf = wr->BeginWrite(lock, 0);
  }
  EXPECT_TRUE(buf);
  wr->EndWrite(std::move(buf));
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
TEST(SharedRingBufferTest, PreallocatesBackingPages) {
#if !PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  {
    auto probe = base::TempFile::Create(base::TempFile::LinkMode::kUnlinked)
                     .ValueOrDie();
    if (PERFETTO_EINTR(fallocate(probe.fd(), /*mode=*/0, /*offset=*/0,
                                 static_cast<off_t>(base::GetSysPageSize()))) !=
            0 &&
        (errno == EOPNOTSUPP || errno == ENOSYS)) {
      GTEST_SKIP() << "fallocate() unsupported on temp filesystem";
    }
  }
#endif
  const size_t kBufSize = base::GetSysPageSize() * 16;
  std::optional<SharedRingBuffer> buf = SharedRingBuffer::Create(kBufSize);
  ASSERT_TRUE(buf);

  struct stat st = {};
  ASSERT_EQ(fstat(buf->fd(), &st), 0);
  const auto expected_size =
      static_cast<off_t>(kBufSize + base::GetSysPageSize());
  EXPECT_EQ(st.st_size, expected_size);
  EXPECT_GE(static_cast<uint64_t>(st.st_blocks) * 512,
            static_cast<uint64_t>(expected_size));
}
#endif

}  // namespace
}  // namespace profiling
}  // namespace perfetto
