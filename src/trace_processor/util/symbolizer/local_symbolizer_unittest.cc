/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "perfetto/base/build_config.h"
#include "test/gtest_and_gmock.h"

// This translation unit is built only on Linux and MacOS. See //gn/BUILD.gn.
#if PERFETTO_BUILDFLAG(PERFETTO_LOCAL_SYMBOLIZER)

#include <cstddef>

#include "src/base/test/tmp_dir_tree.h"
#include "src/base/test/utils.h"
#include "src/trace_processor/util/symbolizer/elf.h"
#include "src/trace_processor/util/symbolizer/local_symbolizer.h"
#include "src/trace_processor/util/symbolizer/subprocess.h"

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) ||   \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_APPLE)
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace perfetto {
namespace profiling {
namespace {

TEST(LocalSymbolizerTest, ParseJsonLine) {
  std::vector<SymbolizedFrame> result;
  ASSERT_TRUE(ParseLlvmSymbolizerJsonLine(
      "{\"Address\":\"0x1b72f\",\"ModuleName\":\"...\",\"Symbol\":[{\"Column\":"
      "0,\"Discriminator\":0,\"FileName\":\"foo.h\",\"FunctionName\":\"foo\","
      "\"Line\":10,\"StartAddress\":\"\",\"StartFileName\":\"...\","
      "\"StartLine\":0},{\"Column\":"
      "0,\"Discriminator\":0,\"FileName\":\"bar.h\",\"FunctionName\":\"bar\","
      "\"Line\":20,\"StartAddress\":\"\",\"StartFileName\":\"...\","
      "\"StartLine\":0}]}",
      &result));
  EXPECT_EQ(result.size(), 2u);
  EXPECT_EQ(result[0].file_name, "foo.h");
  EXPECT_EQ(result[0].function_name, "foo");
  EXPECT_EQ(result[0].line, 10u);
  EXPECT_EQ(result[1].file_name, "bar.h");
  EXPECT_EQ(result[1].function_name, "bar");
  EXPECT_EQ(result[1].line, 20u);
}

TEST(LocalSymbolizerTest, ParseJsonLineWithError) {
  std::vector<SymbolizedFrame> result;
  std::string error;
  ASSERT_TRUE(ParseLlvmSymbolizerJsonLine(
      "{\"Address\":\"0x0\",\"Error\":{\"Message\":\"No such file or "
      "directory\"},\"ModuleName\":\"/nonexistent\"}",
      &result, &error));
  EXPECT_TRUE(result.empty());
  EXPECT_EQ(error, "No such file or directory");
}

TEST(LocalSymbolizerTest, ProbeFailsIfSymbolizerCannotBeRun) {
  LLVMSymbolizerProcess process("/nonexistent/llvm-symbolizer");
  EXPECT_FALSE(process.Probe());
}

TEST(LocalSymbolizerTest, SymbolizeFailsGracefullyIfSymbolizerCannotBeRun) {
  LLVMSymbolizerProcess process("/nonexistent/llvm-symbolizer");
  for (int i = 0; i < 3; i++) {
    EXPECT_TRUE(process.Symbolize("/nonexistent", 0x1000).empty());
  }
}

// Creates a very simple ELF file content with the first 20 bytes of `build_id`
// as build id (if build id is shorter the remainin bytes are zero).
std::string CreateElfWithBuildId(const std::string& build_id) {
  struct SimpleElf {
    Elf64::Ehdr ehdr;
    Elf64::Shdr shdr;
    Elf64::Phdr phdr;
    Elf64::Nhdr nhdr;
    char note_name[4];
    char note_desc[20];
  } e;
  memset(&e, 0, sizeof e);

  memcpy(e.ehdr.e_ident, kElfMagic, sizeof(kElfMagic) - 1);
  e.ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  e.ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
  e.ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  e.ehdr.e_version = EV_CURRENT;
  e.ehdr.e_shentsize = sizeof(Elf64::Shdr);
  e.ehdr.e_shnum = 1;
  e.ehdr.e_ehsize = sizeof e.ehdr;
  e.ehdr.e_shoff = offsetof(SimpleElf, shdr);
  e.ehdr.e_phnum = 2;
  e.ehdr.e_phoff = offsetof(SimpleElf, phdr);
  e.ehdr.e_phentsize = sizeof(Elf64::Phdr);

  e.shdr.sh_type = SHT_NOTE;
  e.shdr.sh_offset = offsetof(SimpleElf, nhdr);

  e.phdr.p_type = PT_LOAD;
  e.phdr.p_flags = PF_X;

  e.nhdr.n_type = NT_GNU_BUILD_ID;
  e.nhdr.n_namesz = sizeof e.note_name;
  e.nhdr.n_descsz = sizeof e.note_desc;
  strcpy(e.note_name, "GNU");
  memcpy(e.note_desc, build_id.c_str(),
         std::min(build_id.size(), sizeof(e.note_desc)));

  e.shdr.sh_size = offsetof(SimpleElf, note_desc) + sizeof(e.note_desc) -
                   offsetof(SimpleElf, nhdr);

  return std::string(reinterpret_cast<const char*>(&e), sizeof e);
}

// A valid ELF64 whose build-id lives in a PT_NOTE program segment (as GNU
// ld/lld emit it for executables and shared libraries) rather than in a
// section: exercises the fast build-id path.
std::string CreateElfWithNoteSegmentBuildId(const std::string& build_id) {
  struct PtnoteElf {
    Elf64::Ehdr ehdr;
    Elf64::Phdr phdrs[2];  // PT_LOAD (exec) + PT_NOTE
    Elf64::Nhdr nhdr;
    char note_name[4];
    char note_desc[20];
  } e;
  memset(&e, 0, sizeof e);

  memcpy(e.ehdr.e_ident, kElfMagic, sizeof(kElfMagic) - 1);
  e.ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  e.ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
  e.ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  e.ehdr.e_version = EV_CURRENT;
  e.ehdr.e_ehsize = sizeof e.ehdr;
  e.ehdr.e_phoff = offsetof(PtnoteElf, phdrs);
  e.ehdr.e_phnum = 2;
  e.ehdr.e_phentsize = sizeof(Elf64::Phdr);

  e.phdrs[0].p_type = PT_LOAD;
  e.phdrs[0].p_flags = PF_X;

  e.phdrs[1].p_type = PT_NOTE;
  e.phdrs[1].p_offset = offsetof(PtnoteElf, nhdr);
  e.phdrs[1].p_filesz =
      sizeof(Elf64::Nhdr) + sizeof e.note_name + sizeof e.note_desc;

  e.nhdr.n_type = NT_GNU_BUILD_ID;
  e.nhdr.n_namesz = sizeof e.note_name;
  e.nhdr.n_descsz = sizeof e.note_desc;
  strcpy(e.note_name, "GNU");
  memcpy(e.note_desc, build_id.c_str(),
         std::min(build_id.size(), sizeof(e.note_desc)));

  return std::string(reinterpret_cast<const char*>(&e), sizeof e);
}

std::string CreateMachOWithBuildId(const std::string& build_id) {
  struct MachHeader {
    uint32_t magic;
    int32_t cputype;
    int32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
  };
  struct LoadCommand {
    uint32_t cmd;
    uint32_t cmdsize;
  };
  struct SegmentCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
  };
  struct UuidCommand {
    LoadCommand header;
    char uuid[16];
  };
  struct MachO {
    MachHeader header;
    SegmentCommand segment;
    UuidCommand uuid;
  } macho{};

  macho.header.magic = 0xfeedfacf;
  macho.header.ncmds = 2;
  macho.header.sizeofcmds = sizeof(macho.segment) + sizeof(macho.uuid);
  macho.segment.cmd = 0x19;  // LC_SEGMENT_64.
  macho.segment.cmdsize = sizeof(macho.segment);
  strcpy(macho.segment.segname, "__TEXT");
  macho.segment.vmaddr = 0x1234;
  macho.uuid.header.cmd = 0x1b;  // LC_UUID.
  macho.uuid.header.cmdsize = sizeof(macho.uuid);
  memcpy(macho.uuid.uuid, build_id.data(),
         std::min(build_id.size(), sizeof(macho.uuid.uuid)));
  return std::string(reinterpret_cast<const char*>(&macho), sizeof(macho));
}

#if defined(MEMORY_SANITIZER)
// fts_read() causes some error under msan.
#define NOMSAN_SimpleTree DISABLED_SimpleTree
#else
#define NOMSAN_SimpleTree SimpleTree
#endif
TEST(LocalBinaryIndexerTest, NOMSAN_SimpleTree) {
  base::TmpDirTree tmp;
  tmp.AddDir("dir1");
  tmp.AddFile("dir1/elf1", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));
  tmp.AddFile("dir1/nonelf1", "OTHERDATA");
  tmp.AddDir("dir2");
  tmp.AddFile("dir2/elf1", CreateElfWithBuildId("BBBBBBBBBBBBBBBBBBBB"));
  tmp.AddFile("dir2/nonelf1", "other text");

  LocalBinaryIndexer indexer({tmp.path() + "/dir1", tmp.path() + "/dir2"}, {});

  BinaryLookupResult result1 = indexer.FindBinary("", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result1.ok());
#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
  EXPECT_EQ(result1.binary->file_name, tmp.path() + "/dir1\\elf1");
#else
  EXPECT_EQ(result1.binary->file_name, tmp.path() + "/dir1/elf1");
#endif
  BinaryLookupResult result2 = indexer.FindBinary("", "BBBBBBBBBBBBBBBBBBBB");
  ASSERT_TRUE(result2.ok());
#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
  EXPECT_EQ(result2.binary->file_name, tmp.path() + "/dir2\\elf1");
#else
  EXPECT_EQ(result2.binary->file_name, tmp.path() + "/dir2/elf1");
#endif
}

// The fast build-id path: the note lives in a PT_NOTE program segment.
TEST(LocalBinaryIndexerTest, BuildIdFromNoteSegment) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddFile("root/elf1",
              CreateElfWithNoteSegmentBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryIndexer indexer({tmp.path() + "/root"}, {});

  BinaryLookupResult result = indexer.FindBinary("", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root\\elf1");
#else
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root/elf1");
#endif
}

TEST(LocalBinaryIndexerTest, MachOBuildIdFromLoadCommands) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  const std::string build_id = "ABCDEFGHIJKLMNOP";
  tmp.AddFile("root/macho", CreateMachOWithBuildId(build_id));

  LocalBinaryIndexer indexer({tmp.path() + "/root"}, {});

  BinaryLookupResult result = indexer.FindBinary("", build_id);
  ASSERT_TRUE(result.ok());
#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root\\macho");
#else
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root/macho");
#endif
  EXPECT_EQ(result.binary->load_info.p_vaddr, 0x1234u);
}

// A valid ELF passed as an individual file (rather than discovered via a
// directory walk) must be indexed. Previously the size passed for such files
// was 0, which made GetBinaryInfo bail out and silently dropped them (and,
// after the corrupt-file aggregation, miscounted them as corrupt).
TEST(LocalBinaryIndexerTest, IndividualFilesAreIndexed) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddFile("root/elf1", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryIndexer indexer({}, {tmp.AbsolutePath("root/elf1")});

  BinaryLookupResult result = indexer.FindBinary("", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.binary->file_name, tmp.AbsolutePath("root/elf1"));
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) ||   \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_APPLE)

#if defined(MEMORY_SANITIZER)
// fts_read() causes some error under msan.
#define NOMSAN_Symlinks DISABLED_Symlinks
#else
#define NOMSAN_Symlinks Symlinks
#endif
TEST(LocalBinaryIndexerTest, NOMSAN_Symlinks) {
  base::TmpDirTree tmp;
  tmp.AddDir("real");
  tmp.AddFile("real/elf1", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));
  tmp.AddDir("real/dir1");
  tmp.AddFile("real/dir1/elf2", CreateElfWithBuildId("BBBBBBBBBBBBBBBBBBBB"));
  tmp.AddFile("real/dir1/elf3", CreateElfWithBuildId("CCCCCCCCCCCCCCCCCCCC"));
  tmp.AddDir("sym");
  EXPECT_EQ(symlink(tmp.AbsolutePath("real/elf1").c_str(),
                    tmp.AbsolutePath("sym/elf1").c_str()),
            0);
  tmp.TrackFile("sym/elf1");
  EXPECT_EQ(symlink(tmp.AbsolutePath("real/dir1").c_str(),
                    tmp.AbsolutePath("sym/dir1").c_str()),
            0);
  tmp.TrackFile("sym/dir1");

  LocalBinaryIndexer indexer({tmp.AbsolutePath("sym")}, {});

  BinaryLookupResult result1 = indexer.FindBinary("", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result1.ok());
  EXPECT_EQ(result1.binary->file_name, tmp.AbsolutePath("sym/elf1"));

  BinaryLookupResult result2 = indexer.FindBinary("", "BBBBBBBBBBBBBBBBBBBB");
  ASSERT_TRUE(result2.ok());
  EXPECT_EQ(result2.binary->file_name, tmp.AbsolutePath("sym/dir1/elf2"));

  BinaryLookupResult result3 = indexer.FindBinary("", "CCCCCCCCCCCCCCCCCCCC");
  ASSERT_TRUE(result3.ok());
  EXPECT_EQ(result3.binary->file_name, tmp.AbsolutePath("sym/dir1/elf3"));
}

#if defined(MEMORY_SANITIZER)
// fts_read() causes some error under msan.
#define NOMSAN_RecursiveSymlinks DISABLED_RecursiveSymlinks
#else
#define NOMSAN_RecursiveSymlinks RecursiveSymlinks
#endif
TEST(LocalBinaryIndexerTest, NOMSAN_RecursiveSymlinks) {
  base::TmpDirTree tmp;
  tmp.AddDir("main");
  tmp.AddFile("main/elf1", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));
  tmp.AddDir("main/dir1");
  EXPECT_EQ(symlink(tmp.AbsolutePath("main").c_str(),
                    tmp.AbsolutePath("main/dir1/sym").c_str()),
            0);
  tmp.TrackFile("main/dir1/sym");

  LocalBinaryIndexer indexer({tmp.AbsolutePath("main")}, {});

  BinaryLookupResult result1 = indexer.FindBinary("", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result1.ok());
  EXPECT_EQ(result1.binary->file_name, tmp.AbsolutePath("main/elf1"));
}

#endif  // PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) ||
        // PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID) ||
        // PERFETTO_BUILDFLAG(PERFETTO_OS_APPLE)

TEST(LocalBinaryFinderTest, AbsolutePath) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddDir("root/dir");
  tmp.AddFile("root/dir/elf1.so", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryFinder finder({tmp.path() + "/root"});

  BinaryLookupResult result =
      finder.FindBinary("/dir/elf1.so", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root/dir/elf1.so");
}

TEST(LocalBinaryFinderTest, InvalidBinaryReportsParseError) {
  base::TmpDirTree tmp;
  tmp.AddFile("invalid.so", "not an ELF");

  LocalBinaryFinder finder({});
  BinaryLookupResult result =
      finder.FindBinary(tmp.AbsolutePath("invalid.so"), "AAAAAAAAAAAAAAAAAAAA");

  ASSERT_FALSE(result.ok());
  ASSERT_EQ(result.attempts.size(), 1u);
  EXPECT_EQ(result.attempts[0].path, tmp.AbsolutePath("invalid.so"));
  EXPECT_EQ(result.attempts[0].error, BinaryPathError::kParseError);
}

TEST(LocalBinaryFinderTest, AbsolutePathWithoutBaseApk) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddDir("root/dir");
  tmp.AddFile("root/dir/elf1.so", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryFinder finder({tmp.path() + "/root"});

  BinaryLookupResult result =
      finder.FindBinary("/dir/base.apk!elf1.so", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root/dir/elf1.so");
}

TEST(LocalBinaryFinderTest, OnlyFilename) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddFile("root/elf1.so", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryFinder finder({tmp.path() + "/root"});

  BinaryLookupResult result =
      finder.FindBinary("/ignored_dir/elf1.so", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root/elf1.so");
}

TEST(LocalBinaryFinderTest, OnlyFilenameWithoutBaseApk) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddFile("root/elf1.so", CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryFinder finder({tmp.path() + "/root"});

  BinaryLookupResult result = finder.FindBinary("/ignored_dir/base.apk!elf1.so",
                                                "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.binary->file_name, tmp.path() + "/root/elf1.so");
}

TEST(LocalBinaryFinderTest, BuildIdSubdir) {
  base::TmpDirTree tmp;
  tmp.AddDir("root");
  tmp.AddDir("root/.build-id");
  tmp.AddDir("root/.build-id/41");
  tmp.AddFile("root/.build-id/41/41414141414141414141414141414141414141.debug",
              CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"));

  LocalBinaryFinder finder({tmp.path() + "/root"});

  BinaryLookupResult result =
      finder.FindBinary("/ignored_dir/ignored_name.so", "AAAAAAAAAAAAAAAAAAAA");
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(
      result.binary->file_name,
      tmp.path() +
          "/root/.build-id/41/41414141414141414141414141414141414141.debug");
}

#if PERFETTO_BUILDFLAG(PERFETTO_OS_LINUX) || \
    PERFETTO_BUILDFLAG(PERFETTO_OS_APPLE)
// Returns the address passed to a fake llvm-symbolizer for |rel_pc|.
std::string SymbolizedAddress(const std::string& binary,
                              const std::string& build_id,
                              uint64_t rel_pc) {
  base::TmpDirTree tmp;
  tmp.AddFile("fake-llvm-symbolizer",
              "#!/bin/sh\n"
              "while read -r bin addr; do\n"
              "  printf '{\"Address\":\"%s\",\"Symbol\":[{\"FileName\":"
              "\"f\",\"FunctionName\":\"%s\",\"Line\":1}]}\\n' "
              "\"$addr\" \"$addr\"\n"
              "done\n");
  std::string symbolizer = tmp.AbsolutePath("fake-llvm-symbolizer");
  PERFETTO_CHECK(chmod(symbolizer.c_str(), 0755) == 0);
  tmp.AddDir("root");
  tmp.AddFile("root/binary", binary);

  LocalSymbolizer local_symbolizer(
      symbolizer,
      std::make_unique<LocalBinaryIndexer>(
          std::vector<std::string>{tmp.AbsolutePath("root")},
          std::vector<std::string>{}),
      /*use_kernel_paths=*/true);
  UnsymbolizedMapping mapping{build_id, "/binary", 0, 0, 0};
  SymbolizeResult result = local_symbolizer.Symbolize({}, mapping, {rel_pc});
  if (result.frames.size() != 1 || result.frames[0].size() != 1) {
    return "";
  }
  return result.frames[0][0].function_name;
}

TEST(LocalSymbolizerTest, ElfAddressesAreNotCorrectedWithZeroLoadBias) {
  EXPECT_EQ(SymbolizedAddress(CreateElfWithBuildId("AAAAAAAAAAAAAAAAAAAA"),
                              "AAAAAAAAAAAAAAAAAAAA", 0x10),
            "0x10");
}

TEST(LocalSymbolizerTest, MachOAddressesAreRelativeToText) {
  EXPECT_EQ(SymbolizedAddress(CreateMachOWithBuildId("BBBBBBBBBBBBBBBB"),
                              "BBBBBBBBBBBBBBBB", 0x10),
            "0x1244");
}

TEST(LocalSymbolizerTest, KernelFallsBackToKallsymsInBuildIdCache) {
  base::TmpDirTree tmp;
  tmp.AddDir("debug");
  tmp.AddDir("debug/[kernel.kallsyms]");
  tmp.AddDir("debug/[kernel.kallsyms]/41414141");
  tmp.AddFile("debug/[kernel.kallsyms]/41414141/kallsyms",
              "ffffffffa1000000 T _text\n"
              "ffffffffa1000100 T foo\n"
              "ffffffffa1000200 t bar\n");

  LocalSymbolizer local_symbolizer(
      "/nonexistent/llvm-symbolizer",
      std::make_unique<LocalBinaryIndexer>(std::vector<std::string>{},
                                           std::vector<std::string>{}),
      /*use_kernel_paths=*/true,
      {tmp.AbsolutePath("missing"), tmp.AbsolutePath("debug")});
  UnsymbolizedMapping mapping{"AAAA", "[kernel.kallsyms]_text", 0, 0, 0};
  // Addresses are relative to _text.
  SymbolizeResult result =
      local_symbolizer.Symbolize({}, mapping, {0x104, 0x210});

  ASSERT_EQ(result.frames.size(), 2u);
  ASSERT_EQ(result.frames[0].size(), 1u);
  EXPECT_EQ(result.frames[0][0].function_name, "foo");
  ASSERT_EQ(result.frames[1].size(), 1u);
  EXPECT_EQ(result.frames[1][0].function_name, "bar");

  ASSERT_EQ(result.attempts.size(), 2u);
  EXPECT_EQ(
      result.attempts[0].path,
      tmp.AbsolutePath("missing") + "/[kernel.kallsyms]/41414141/kallsyms");
  EXPECT_EQ(result.attempts[0].error, SymbolPathError::kFileNotFound);
  EXPECT_EQ(result.attempts[1].path,
            tmp.AbsolutePath("debug") + "/[kernel.kallsyms]/41414141/kallsyms");
  EXPECT_EQ(result.attempts[1].error, SymbolPathError::kOk);
}
#endif

// Mirrors /sys/kernel/notes, where the build ID follows other kernel notes.
TEST(LocalSymbolizerTest, BuildIdFromKernelNotes) {
  struct {
    Elf64::Nhdr linux_nhdr = {6, 4, 1};
    char linux_name[8] = "Linux";
    uint32_t linux_desc = 0x60900;
    Elf64::Nhdr gnu_nhdr = {4, 6, NT_GNU_BUILD_ID};
    char gnu_name[4] = {'G', 'N', 'U', '\0'};
    char gnu_desc[8] = {'\x12', '\x34', '\x56', '\x78', '\x9a', '\xbc'};
  } notes;
  static_assert(sizeof(notes) == 48, "notes must be packed");
  const char* data = reinterpret_cast<const char*>(&notes);

  EXPECT_EQ(GetBuildIdFromElfNotes(data, sizeof(notes)),
            std::string("\x12\x34\x56\x78\x9a\xbc"));
  // The build ID note is cut short.
  EXPECT_EQ(GetBuildIdFromElfNotes(data, sizeof(notes) - 4), std::nullopt);
}

}  // namespace
}  // namespace profiling
}  // namespace perfetto

#endif
