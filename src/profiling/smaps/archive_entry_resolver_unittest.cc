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

#include "src/profiling/smaps/archive_entry_resolver.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <vector>

#include "perfetto/ext/base/utils.h"
#include "src/base/test/tmp_dir_tree.h"
#include "src/profiling/smaps/test_zip_utils.h"
#include "test/gtest_and_gmock.h"

namespace perfetto {
namespace profiling {
namespace {

class ArchiveEntryResolverTest : public ::testing::Test {
 protected:
  // Writes an archive with a page-sized classes.dex.
  ArchiveFixture WriteApk(const std::string& name) {
    return WriteSparseZip(&dir_, name,
                          {MakeStoredEntry("classes.dex", 0, page_size_)},
                          page_size_);
  }

  // Corrupts |apk| in place; already-cached archives keep resolving.
  static void Corrupt(const ArchiveFixture& apk) {
    PatchU16(apk.path, apk.file_size - kTestZipEocdSize, 0);
  }

  bool Resolves(ArchiveEntryResolver* resolver, const ArchiveFixture& apk) {
    std::string out;
    return resolver->Resolve(apk.path, 0, page_size_, apk.dev, apk.inode, &out);
  }

  base::TmpDirTree dir_;
  const uint64_t page_size_ = base::GetSysPageSize();
};

TEST_F(ArchiveEntryResolverTest, HasZipArchiveExtension) {
  EXPECT_TRUE(HasZipArchiveExtension("/system/app/Foo/Foo.apk"));
  EXPECT_TRUE(HasZipArchiveExtension("/product/app/Bar/Bar.APK"));
  EXPECT_TRUE(HasZipArchiveExtension("/apex/com.android.art/javalib/core.jar"));
  EXPECT_TRUE(HasZipArchiveExtension("/data/local/tmp/test.zip"));
  EXPECT_TRUE(HasZipArchiveExtension("/system/apex/com.example.apex"));

  EXPECT_FALSE(HasZipArchiveExtension("/.apk"));
  EXPECT_FALSE(HasZipArchiveExtension("/dir/.apk"));
  EXPECT_FALSE(HasZipArchiveExtension("/data/app/base.apk (deleted)"));
  EXPECT_FALSE(HasZipArchiveExtension("/data/app/base.apk/file"));
  EXPECT_FALSE(HasZipArchiveExtension("relative/base.apk"));
  EXPECT_FALSE(HasZipArchiveExtension("/system/lib64/libc.so"));
  EXPECT_FALSE(HasZipArchiveExtension("[anon:dalvik-main space]"));
}

TEST_F(ArchiveEntryResolverTest, ResolvesIfDeviceAndInodeMatch) {
  const uint64_t ps = page_size_;
  ArchiveFixture apk = WriteSparseZip(
      &dir_, "base.apk",
      {
          MakeStoredEntry("classes.dex", 0, 4 * ps),
          MakeStoredEntry("lib/arm64-v8a/libfoo.so", 4 * ps, 10 * ps),
      },
      10 * ps);
  // With one entry, only the whole-archive check rejects this mapping.
  ArchiveFixture apex =
      WriteSparseZip(&dir_, "payload.apex",
                     {MakeStoredEntry("apex_payload.img", 0, 8 * ps)}, 8 * ps);
  ArchiveEntryResolver resolver;
  std::string out;

  EXPECT_TRUE(resolver.Resolve(apk.path, 0, 4 * ps, apk.dev, apk.inode, &out));
  EXPECT_EQ(out, apk.path + "!/classes.dex");
  EXPECT_TRUE(
      resolver.Resolve(apk.path, 6 * ps, 4 * ps, apk.dev, apk.inode, &out));
  EXPECT_EQ(out, apk.path + "!/lib/arm64-v8a/libfoo.so");
  EXPECT_TRUE(
      resolver.Resolve(apk.path, 10 * ps, ps, apk.dev, apk.inode, &out));
  EXPECT_EQ(out, apk.path + "!/[zip_cd]");

  EXPECT_TRUE(
      resolver.Resolve(apex.path, 0, 8 * ps, apex.dev, apex.inode, &out));
  EXPECT_EQ(out, apex.path + "!/apex_payload.img");
  // Whole-archive mapping is rejected and leaves |out| untouched.
  EXPECT_FALSE(
      resolver.Resolve(apex.path, 0, 9 * ps, apex.dev, apex.inode, &out));
  EXPECT_EQ(out, apex.path + "!/apex_payload.img");

  // Use a fresh resolver so an adjacent inode (e.g. payload.apex) is never
  // served from cache.
  ArchiveEntryResolver uncached;

  EXPECT_FALSE(
      uncached.Resolve(apk.path, 0, 4 * ps, apk.dev + 1, apk.inode, &out));
  EXPECT_FALSE(
      uncached.Resolve(apk.path, 0, 4 * ps, apk.dev, apk.inode + 1, &out));
  EXPECT_FALSE(uncached.Resolve(apk.path, 0, 4 * ps, apk.dev, 0, &out));
  EXPECT_FALSE(
      uncached.Resolve(apk.path, 0, 4 * ps, apk.dev, apk.inode, nullptr));
}

TEST_F(ArchiveEntryResolverTest, ZeroMaxCachedDefaultsAndPageSizeOverride) {
  // Zero capacity falls back to the default cap rather than disabling caching.
  ArchiveFixture a = WriteApk("a.apk");
  ArchiveFixture b = WriteApk("b.apk");
  ArchiveEntryResolver default_cap(/*max_cached_archives=*/0);
  ASSERT_TRUE(Resolves(&default_cap, a));
  ASSERT_TRUE(Resolves(&default_cap, b));

  Corrupt(a);
  Corrupt(b);

  EXPECT_TRUE(Resolves(&default_cap, a));
  EXPECT_TRUE(Resolves(&default_cap, b));

  // Explicit page_size override controls the <1-page slop threshold.
  constexpr uint64_t kPs16K = 16384;
  ArchiveFixture aligned = WriteSparseZip(
      &dir_, "aligned.apk", {MakeStoredEntry("classes.dex", 0, 2 * kPs16K)},
      4 * kPs16K);
  ArchiveEntryResolver resolver_4k(/*max_cached_archives=*/4, 4096);
  ArchiveEntryResolver resolver_16k(/*max_cached_archives=*/4, kPs16K);
  std::string out;
  // Trailing slop is kPs16K - 4096 (12 KiB): >= 4 KiB but < 16 KiB.
  const uint64_t vma_len = 3 * kPs16K - 4096;

  EXPECT_FALSE(resolver_4k.Resolve(aligned.path, 0, vma_len, aligned.dev,
                                   aligned.inode, &out));
  EXPECT_TRUE(resolver_16k.Resolve(aligned.path, 0, vma_len, aligned.dev,
                                   aligned.inode, &out));
  EXPECT_EQ(out, aligned.path + "!/classes.dex");
}

TEST_F(ArchiveEntryResolverTest, CachesFailuresPerPathWithoutEvictingHits) {
  ArchiveFixture apk = WriteApk("real.apk");
  ArchiveFixture link = apk;
  link.path = dir_.AbsolutePath("link.apk");
  dir_.TrackFile("link.apk");
  ASSERT_EQ(symlink(apk.path.c_str(), link.path.c_str()), 0);

  dir_.AddDir("dir.apk");
  const std::string dir_path = dir_.AbsolutePath("dir.apk");
  const struct stat dir_st = StatPath(dir_path);

  ArchiveEntryResolver resolver(/*max_cached_archives=*/1);
  // Symlinks aren't followed and don't poison the target sharing (dev, inode).
  EXPECT_FALSE(Resolves(&resolver, link));
  EXPECT_TRUE(Resolves(&resolver, apk));
  Corrupt(apk);

  // Directories and missing/corrupt files fail without evicting |apk|.
  std::string out;
  EXPECT_FALSE(resolver.Resolve(dir_path, 0, page_size_,
                                static_cast<uint64_t>(dir_st.st_dev),
                                static_cast<uint64_t>(dir_st.st_ino), &out));
  EXPECT_FALSE(resolver.Resolve(dir_.AbsolutePath("missing.apk"), 0, page_size_,
                                1, 1001, &out));
  EXPECT_TRUE(Resolves(&resolver, apk));

  // Failures are remembered even if the file becomes valid in place.
  ArchiveFixture corrupt = WriteApk("corrupt.apk");
  const uint64_t eocd = corrupt.file_size - kTestZipEocdSize;
  const uint16_t signature = PatchU16(corrupt.path, eocd, 0);
  ASSERT_FALSE(Resolves(&resolver, corrupt));

  PatchU16(corrupt.path, eocd, signature);

  EXPECT_FALSE(Resolves(&resolver, corrupt));
  ArchiveEntryResolver fresh;
  EXPECT_TRUE(Resolves(&fresh, corrupt));
}

TEST_F(ArchiveEntryResolverTest, EvictsLeastRecentlyUsedArchive) {
  ArchiveFixture a = WriteApk("a.apk");
  ArchiveFixture b = WriteApk("b.apk");
  ArchiveFixture c = WriteApk("c.apk");
  ArchiveEntryResolver resolver(/*max_cached_archives=*/2);
  ASSERT_TRUE(Resolves(&resolver, a));
  ASSERT_TRUE(Resolves(&resolver, b));
  Corrupt(a);
  Corrupt(b);

  // Touch |a| so |b| becomes least recently used, then insert |c|.
  ASSERT_TRUE(Resolves(&resolver, a));
  ASSERT_TRUE(Resolves(&resolver, c));

  EXPECT_TRUE(Resolves(&resolver, a));
  EXPECT_FALSE(Resolves(&resolver, b));
}

TEST_F(ArchiveEntryResolverTest, BoundsTotalCacheSize) {
  // Each archive holds ~2.5 MB of entry names, so only one fits under 4 MiB.
  std::vector<TestZipEntry> entries = {
      MakeStoredEntry("classes.dex", 0, page_size_)};
  for (int i = 0; i < 50; ++i) {
    const uint64_t offset = entries.back().data_end();
    entries.push_back(
        MakeStoredEntry(std::string(50000, 'x'), offset, offset + 60000));
  }
  const uint64_t cd_offset = entries.back().data_end();
  ArchiveEntryResolver resolver;
  std::vector<ArchiveFixture> apks;

  for (const char* name : {"a.apk", "b.apk", "c.apk"}) {
    ArchiveFixture apk = WriteSparseZip(&dir_, name, entries, cd_offset);
    ASSERT_TRUE(Resolves(&resolver, apk));
    Corrupt(apk);

    EXPECT_TRUE(Resolves(&resolver, apk));
    if (!apks.empty()) {
      EXPECT_FALSE(Resolves(&resolver, apks.back()));
    }
    apks.push_back(std::move(apk));
  }
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto
