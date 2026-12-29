/*
 * Copyright (C) 2019 The Android Open Source Project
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

#ifndef SRC_TRACE_PROCESSOR_UTIL_SYMBOLIZER_LOCAL_SYMBOLIZER_H_
#define SRC_TRACE_PROCESSOR_UTIL_SYMBOLIZER_LOCAL_SYMBOLIZER_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "src/trace_processor/util/symbolizer/subprocess.h"
#include "src/trace_processor/util/symbolizer/symbolizer.h"

namespace perfetto::profiling {

bool ParseLlvmSymbolizerJsonLine(const std::string& line,
                                 std::vector<SymbolizedFrame>* result,
                                 std::string* error = nullptr);
enum BinaryType : uint8_t {
  kElf,
  kMachO,
  kMachODsym,
};

struct LoadInfo {
  uint64_t p_vaddr;
  uint64_t p_offset;
  uint64_t p_align;
};

struct FoundBinary {
  std::string file_name;
  LoadInfo load_info;
  BinaryType type;
};

// Reason why a path lookup failed.
enum class BinaryPathError : uint8_t {
  // Path lookup succeeded (not an error).
  kOk,
  // The file path didn't exist on disk.
  kFileNotFound,
  // A file was found but had the wrong build ID.
  kBuildIdMismatch,
  // A file was found but its binary metadata could not be parsed.
  kParseError,
  // A directory was indexed but didn't contain a binary with the requested
  // build ID.
  kBuildIdNotInIndex,
  // A debuginfod server answered that it has no file for the build ID.
  kNotOnServer,
  // A debuginfod server could not be connected to or stopped responding.
  kServerUnreachable,
  // A download was attempted but failed for another reason.
  kDownloadFailed,
};

// Record of a single path attempt during binary lookup.
struct BinaryPathAttempt {
  BinaryPathAttempt() = default;
  BinaryPathAttempt(std::string p, BinaryPathError e, std::string d = {})
      : path(std::move(p)), error(e), detail(std::move(d)) {}

  std::string path;
  BinaryPathError error = BinaryPathError::kOk;
  std::string detail;
};

// Result of a binary lookup operation.
struct BinaryLookupResult {
  std::optional<FoundBinary> binary;
  // All paths that were tried (including the successful one, if any).
  // Empty only if no paths were applicable (e.g., empty roots list).
  std::vector<BinaryPathAttempt> attempts;

  // Returns true if a binary was found.
  bool ok() const { return binary.has_value(); }
};

class BinaryFinder {
 public:
  virtual ~BinaryFinder();
  virtual BinaryLookupResult FindBinary(const std::string& abspath,
                                        const std::string& build_id) = 0;
};

class LocalBinaryIndexer : public BinaryFinder {
 public:
  LocalBinaryIndexer(std::vector<std::string> directories,
                     std::vector<std::string> individual_files);

  BinaryLookupResult FindBinary(const std::string& abspath,
                                const std::string& build_id) override;
  ~LocalBinaryIndexer() override;

 private:
  std::vector<std::string> indexed_directories_;
  std::set<std::string> symbol_files_;
  std::map<std::string, FoundBinary> buildid_to_file_;
};

class LocalBinaryFinder : public BinaryFinder {
 public:
  explicit LocalBinaryFinder(std::vector<std::string> roots);

  BinaryLookupResult FindBinary(const std::string& abspath,
                                const std::string& build_id) override;

  ~LocalBinaryFinder() override;

 private:
  std::vector<std::string> roots_;
  std::map<std::string, BinaryLookupResult> cache_;
};

class LLVMSymbolizerProcess {
 public:
  explicit LLVMSymbolizerProcess(const std::string& symbolizer_path);

  std::vector<SymbolizedFrame> Symbolize(const std::string& binary,
                                         uint64_t address);

  // Returns true if llvm-symbolizer can be run and replies with JSON.
  bool Probe();

 private:
  Subprocess subprocess_;
};

class LocalSymbolizer : public Symbolizer {
 public:
  // |kallsyms_roots| are directories laid out like perf's build-id cache
  // (~/.debug). When no vmlinux is found for a kernel mapping, function names
  // are looked up in |root|/[kernel.kallsyms]/<build-id>/kallsyms. Only used
  // when |use_kernel_paths| is true.
  //
  // With |use_kernel_paths|, on Linux and Android, a [vdso] mapping that is
  // not found by |finder| is symbolized with the vDSO of the running kernel
  // when that is the traced kernel.
  LocalSymbolizer(const std::string& symbolizer_path,
                  std::unique_ptr<BinaryFinder> finder,
                  bool use_kernel_paths,
                  std::vector<std::string> kallsyms_roots = {});

  LocalSymbolizer(std::unique_ptr<BinaryFinder> finder,
                  bool use_kernel_paths,
                  std::vector<std::string> kallsyms_roots = {});

  SymbolizeResult Symbolize(const Environment& env,
                            const UnsymbolizedMapping& mapping,
                            const std::vector<uint64_t>& address) override;

  ~LocalSymbolizer() override;

 private:
  // The outcome of looking up the kallsyms file of one kernel.
  struct KallsymsLookup;
  // A copy of the vDSO of this process, i.e. of the running kernel.
  struct RunningVdso;

  // Finds and parses the kallsyms file for |build_id| under |kallsyms_roots_|.
  // |base_symbol| is the symbol the mapping's addresses are relative to.
  const KallsymsLookup& FindKallsyms(const std::string& build_id,
                                     const std::string& base_symbol);

  // Returns the vDSO of the running kernel if it matches |mapping| (by its
  // build ID, else by the build ID of the traced kernel). Appends the outcome
  // to |attempts|.
  std::optional<FoundBinary> FindRunningVdso(
      const Environment& env,
      const UnsymbolizedMapping& mapping,
      std::vector<SymbolPathAttempt>* attempts);

  LLVMSymbolizerProcess llvm_symbolizer_;
  std::unique_ptr<BinaryFinder> finder_;
  // Remote lookup uses build IDs instead of searching host kernel paths.
  bool use_kernel_paths_;
  std::vector<std::string> kallsyms_roots_;
  // Keyed by kernel build ID and base symbol.
  std::map<std::pair<std::string, std::string>, std::unique_ptr<KallsymsLookup>>
      kallsyms_cache_;
  std::unique_ptr<RunningVdso> running_vdso_;
};

bool IsLlvmSymbolizerAvailable();

std::unique_ptr<Symbolizer> MaybeLocalSymbolizer(
    const std::vector<std::string>& directories,
    const std::vector<std::string>& individual_files,
    const char* mode);

// Building blocks shared with the debuginfod symbolizer.

// Parses the binary at |path| and returns its load info if it is a supported
// ELF or Mach-O file whose build ID matches |build_id| (when given). On
// failure |error| says why.
std::optional<FoundBinary> FindBinaryFile(
    const std::string& path,
    std::optional<std::string_view> build_id,
    BinaryPathError* error);

// Returns the GNU build ID (an NT_GNU_BUILD_ID note named "GNU") in the ELF
// note blob |data|, e.g. the contents of /sys/kernel/notes.
std::optional<std::string> GetBuildIdFromElfNotes(const char* data,
                                                  size_t size);

// Whether llvm-symbolizer can be spawned, so callers can fail before
// downloading debug files that could not be symbolized anyway.
bool CanRunLlvmSymbolizer();

}  // namespace perfetto::profiling

#endif  // SRC_TRACE_PROCESSOR_UTIL_SYMBOLIZER_LOCAL_SYMBOLIZER_H_
