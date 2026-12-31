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

#include "src/trace_processor/shell/shell_utils.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "perfetto/base/build_config.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/file_utils.h"
#include "perfetto/ext/base/scoped_file.h"
#include "perfetto/ext/base/temp_file.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/trace_processor/basic_types.h"
#include "perfetto/trace_processor/io.h"
#include "perfetto/trace_processor/trace_processor.h"
#include "src/trace_processor/local_file_system.h"  // no-include-violation-check
#include "src/trace_processor/shell/metrics.h"
#include "test/gtest_and_gmock.h"

namespace perfetto::trace_processor {
namespace {

int64_t ScalarCount(TraceProcessor* tp, const std::string& sql) {
  auto it = tp->ExecuteQuery(sql);
  PERFETTO_CHECK(it.Next());
  int64_t value = it.Get(0).AsLong();
  PERFETTO_CHECK(!it.Next());
  PERFETTO_CHECK(it.Status().ok());
  return value;
}

int64_t ScalarCount(sqlite3* db, const std::string& sql) {
  sqlite3_stmt* stmt = nullptr;
  PERFETTO_CHECK(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) ==
                 SQLITE_OK);
  PERFETTO_CHECK(sqlite3_step(stmt) == SQLITE_ROW);
  int64_t value = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return value;
}

// Builds a file: URI that forces the OS-backed VFS, so a memdb-based trace
// processor connection attaches the on-disk file rather than a memory database.
std::string MakeAttachUri(const std::string& path) {
  std::string normalized = path;
#if PERFETTO_BUILDFLAG(PERFETTO_OS_WIN)
  std::replace(normalized.begin(), normalized.end(), '\\', '/');
#endif
  sqlite3_vfs* vfs = sqlite3_vfs_find(nullptr);
  PERFETTO_CHECK(vfs);
  return "file:" + normalized + "?vfs=" + vfs->zName;
}

// On Fuchsia the export fails to attach the on-disk database.
#if PERFETTO_BUILDFLAG(PERFETTO_OS_FUCHSIA)
#define DisableFuchsia(x) DISABLED_##x
#else
#define DisableFuchsia(x) x
#endif

class FileSystemPlatform final : public TraceProcessor::PlatformInterface {
 public:
  io::FileSystem* GetFileSystem() override {
    return io::CreateLocalFileSystem();
  }
};

// Verifies the export produces an on-disk SQLite database that can be read back
// by a standalone SQLite connection and re-attached and queried by a trace
// processor.
TEST(ShellUtilsTest, DisableFuchsia(ExportTraceToSqliteWritesToDisk)) {
  base::TempFile output = base::TempFile::Create().ValueOrDie();

  FileSystemPlatform platform;
  auto tp = TraceProcessor::CreateInstance(Config(), &platform);

  int64_t expected_tables = ScalarCount(tp.get(),
                                        "SELECT COUNT(*) FROM "
                                        "perfetto_tables");
  int64_t expected_views = ScalarCount(
      tp.get(), "SELECT COUNT(*) FROM sqlite_master WHERE type='view'");

  base::Status export_status = ExportTrace(
      tp.get(), TraceProcessor::ExportFormat::kSqlite, output.path());
  ASSERT_TRUE(export_status.ok()) << export_status.c_message();

  std::string contents;
  ASSERT_TRUE(base::ReadFile(output.path(), &contents));
  ASSERT_GT(contents.size(), 0u);
  ASSERT_EQ(contents.rfind("SQLite format 3", 0), 0u);

  // Read back with a standalone connection on the default (on-disk) VFS.
  PERFETTO_CHECK(sqlite3_initialize() == SQLITE_OK);
  sqlite3* db = nullptr;
  ASSERT_EQ(sqlite3_open(output.path().c_str(), &db), SQLITE_OK);
  EXPECT_EQ(
      ScalarCount(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='table'"),
      expected_tables);
  EXPECT_EQ(
      ScalarCount(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='view'"),
      expected_views);
  sqlite3_close(db);

  // Without enable_sql_file_access, ATTACH DATABASE is rejected by the
  // authorizer before reaching the OS VFS.
  {
    auto denied = TraceProcessor::CreateInstance(Config());
    auto it = denied->ExecuteQuery(
        "ATTACH DATABASE '" + MakeAttachUri(output.path()) + "' AS reimported");
    EXPECT_FALSE(it.Next());
    EXPECT_FALSE(it.Status().ok());
  }

  // Reload the exported database into a fresh trace processor with SQL file
  // access enabled and query it.
  Config reloaded_config;
  reloaded_config.enable_sql_file_access = true;
  auto reloaded = TraceProcessor::CreateInstance(reloaded_config);
  {
    auto it = reloaded->ExecuteQuery(
        "ATTACH DATABASE '" + MakeAttachUri(output.path()) + "' AS reimported");
    EXPECT_FALSE(it.Next());
    ASSERT_TRUE(it.Status().ok()) << it.Status().c_message();
  }
  // Attached databases are always read-only; writes, creating new files via
  // ATTACH, and VACUUM INTO are denied.
  {
    auto it =
        reloaded->ExecuteQuery("CREATE TABLE reimported.disallowed(x INT)");
    EXPECT_FALSE(it.Next());
    EXPECT_FALSE(it.Status().ok());
  }
  {
    base::TempDir temp_dir = base::TempDir::Create();
    std::string missing_target = temp_dir.path() + "/missing.db";
    auto it = reloaded->ExecuteQuery(
        "ATTACH DATABASE '" + MakeAttachUri(missing_target) + "' AS missing");
    EXPECT_FALSE(it.Next());
    EXPECT_FALSE(it.Status().ok());
    EXPECT_FALSE(base::FileExists(missing_target));
  }
  {
    base::TempDir temp_dir = base::TempDir::Create();
    std::string vacuum_target = temp_dir.path() + "/vacuum_out.db";
    auto it = reloaded->ExecuteQuery("VACUUM INTO '" +
                                     MakeAttachUri(vacuum_target) + "'");
    EXPECT_FALSE(it.Next());
    EXPECT_FALSE(it.Status().ok());
    EXPECT_FALSE(base::FileExists(vacuum_target));
  }
  std::string table;
  {
    auto it = tp->ExecuteQuery(
        "SELECT name FROM perfetto_tables ORDER BY name LIMIT 1");
    ASSERT_TRUE(it.Next());
    table = it.Get(0).string_value;
    ASSERT_TRUE(it.Status().ok());
  }
  EXPECT_EQ(
      ScalarCount(reloaded.get(), "SELECT COUNT(*) FROM reimported." + table),
      ScalarCount(tp.get(), "SELECT COUNT(*) FROM " + table));
  reloaded.reset();
}

// Verifies that SQL which reaches the export through a table name cannot attach
// files other than the export's own output.
TEST(ShellUtilsTest, DisableFuchsia(ExportTraceToSqliteOnlyAttachesOutput)) {
  base::TempFile output = base::TempFile::Create().ValueOrDie();
  base::TempDir temp_dir = base::TempDir::Create();
  std::string other = temp_dir.path() + "/other.db";

  FileSystemPlatform platform;
  auto tp = TraceProcessor::CreateInstance(Config(), &platform);
  {
    auto it = tp->ExecuteQuery(
        "INSERT INTO perfetto_tables(name) VALUES('a AS SELECT 1; "
        "ATTACH DATABASE \"" +
        MakeAttachUri(other) + "\" AS other; --')");
    EXPECT_FALSE(it.Next());
    ASSERT_TRUE(it.Status().ok()) << it.Status().c_message();
  }

  base::Status export_status = ExportTrace(
      tp.get(), TraceProcessor::ExportFormat::kSqlite, output.path());
  EXPECT_FALSE(export_status.ok());
  EXPECT_FALSE(base::FileExists(other));
  std::remove(other.c_str());
}

// Verifies SQL-only metric extension directories (empty protos/) succeed on
// all builds, including Android-tree device builds without libprotobuf-full.
TEST(ShellMetricsTest, LoadMetricExtensionProtosEmptyDirSucceeds) {
  base::TempDir temp_dir = base::TempDir::Create();
  auto tp = TraceProcessor::CreateInstance(Config());
  base::Status status = LoadMetricExtensionProtos(
      tp.get(), temp_dir.path() + "/", "protos/perfetto/metrics/ext/");
  EXPECT_TRUE(status.ok()) << status.c_message();
}

// Verifies runtime .proto parsing fails cleanly on Android-tree device builds
// (where libprotobuf-cpp-full is omitted) and succeeds elsewhere.
TEST(ShellMetricsTest, RuntimeProtoParsingFollowsBuildConfig) {
  base::TempDir temp_dir = base::TempDir::Create();
  std::string proto_path = temp_dir.path() + "/test_ext.proto";
  const char kProto[] =
      "syntax = \"proto2\";\n"
      "package perfetto.protos;\n"
      "import \"protos/perfetto/metrics/metrics.proto\";\n"
      "message TestShellMetric { optional int64 v = 1; }\n"
      "extend TraceMetrics { optional TestShellMetric test_shell_metric = "
      "9998; "
      "}\n";
  {
    auto fd = base::OpenFile(proto_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    ASSERT_TRUE(fd);
    ASSERT_GT(base::WriteAll(*fd, kProto, sizeof(kProto) - 1), 0);
  }

  auto tp_single = TraceProcessor::CreateInstance(Config());
  base::Status single_status = ExtendMetricsProto(tp_single.get(), proto_path);
  auto tp_dir = TraceProcessor::CreateInstance(Config());
  base::Status dir_status = LoadMetricExtensionProtos(
      tp_dir.get(), temp_dir.path() + "/", "protos/perfetto/metrics/ext/");
  std::remove(proto_path.c_str());

#if PERFETTO_BUILDFLAG(PERFETTO_ANDROID_BUILD) && \
    PERFETTO_BUILDFLAG(PERFETTO_OS_ANDROID)
  EXPECT_FALSE(single_status.ok());
  EXPECT_NE(single_status.message().find("not supported"), std::string::npos)
      << single_status.c_message();
  EXPECT_FALSE(dir_status.ok());
  EXPECT_NE(dir_status.message().find("not supported"), std::string::npos)
      << dir_status.c_message();
#else
  EXPECT_TRUE(single_status.ok()) << single_status.c_message();
  EXPECT_TRUE(dir_status.ok()) << dir_status.c_message();
#endif
}

}  // namespace
}  // namespace perfetto::trace_processor
