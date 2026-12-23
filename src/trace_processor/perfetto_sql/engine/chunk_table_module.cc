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

#include "src/trace_processor/perfetto_sql/engine/chunk_table_module.h"

#include <sqlite3.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/chunk_table.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/perfetto_sql/pipeline/iterator.h"
#include "src/trace_processor/sqlite/module_state_manager.h"

namespace perfetto::trace_processor {
namespace {

const char* ToSqliteColumnType(const core::exec::ChunkTableColumnSpec& spec) {
  if (spec.is_null_only ||
      spec.kind.Is<core::exec::ColumnView::VariantColumn>()) {
    return "";
  }
  switch (spec.type.index()) {
    case core::StorageType::GetTypeIndex<core::Id>():
    case core::StorageType::GetTypeIndex<core::Uint32>():
    case core::StorageType::GetTypeIndex<core::Int32>():
    case core::StorageType::GetTypeIndex<core::Int64>():
      return "INT";
    case core::StorageType::GetTypeIndex<core::Double>():
      return "REAL";
    case core::StorageType::GetTypeIndex<core::String>():
      return "TEXT";
    default:
      return "";
  }
}

std::string CreateTableStmt(const core::exec::ChunkTable& table) {
  std::string sql = "CREATE TABLE x(";
  base::Span<const core::exec::ChunkTableColumnSpec> cols = table.columns();
  for (uint32_t i = 0; i < cols.size(); ++i) {
    if (i > 0) {
      sql += ", ";
    }
    sql += "\"";
    sql += cols[i].name;
    sql += "\"";
    const char* type = ToSqliteColumnType(cols[i]);
    if (type[0] != '\0') {
      sql += " ";
      sql += type;
    }
  }
  sql += ")";
  return sql;
}

}  // namespace

int ChunkTableModule::Create(sqlite3* db,
                             void* raw_ctx,
                             int argc,
                             const char* const* argv,
                             sqlite3_vtab** vtab,
                             char** err) {
  PERFETTO_CHECK(argc == 3);
  auto* ctx = GetContext(raw_ctx);
  auto state = std::move(ctx->temporary_create_state);
  PERFETTO_CHECK(state);

  std::string create_stmt = CreateTableStmt(*state->table);
  if (int r = sqlite3_declare_vtab(db, create_stmt.c_str()); r != SQLITE_OK) {
    *err = sqlite3_mprintf("failed to declare vtab %s", create_stmt.c_str());
    return r;
  }
  std::unique_ptr<Vtab> res = std::make_unique<Vtab>();
  res->state = ctx->OnCreate(argc, argv, std::move(state));
  res->name = argv[2];
  *vtab = res.release();
  return SQLITE_OK;
}

int ChunkTableModule::Destroy(sqlite3_vtab* vtab) {
  std::unique_ptr<Vtab> v(GetVtab(vtab));
  sqlite::ModuleStateManager<ChunkTableModule>::OnDestroy(v->state);
  return SQLITE_OK;
}

int ChunkTableModule::Connect(sqlite3* db,
                              void* raw_ctx,
                              int argc,
                              const char* const* argv,
                              sqlite3_vtab** vtab,
                              char** err) {
  PERFETTO_CHECK(argc == 3);
  auto* vtab_state = GetContext(raw_ctx)->OnConnect(argc, argv);
  if (!vtab_state) {
    *err = sqlite3_mprintf(
        "table '%s' could not be connected to because it could not be found",
        argv[2]);
    return SQLITE_ERROR;
  }
  auto* state =
      sqlite::ModuleStateManager<ChunkTableModule>::GetState(vtab_state);
  std::string create_stmt = CreateTableStmt(*state->table);
  if (int r = sqlite3_declare_vtab(db, create_stmt.c_str()); r != SQLITE_OK) {
    return r;
  }
  std::unique_ptr<Vtab> res = std::make_unique<Vtab>();
  res->state = vtab_state;
  res->name = argv[2];
  *vtab = res.release();
  return SQLITE_OK;
}

int ChunkTableModule::Disconnect(sqlite3_vtab* vtab) {
  std::unique_ptr<Vtab> v(GetVtab(vtab));
  return SQLITE_OK;
}

int ChunkTableModule::BestIndex(sqlite3_vtab* tab, sqlite3_index_info* info) {
  auto* v = GetVtab(tab);
  auto* s = sqlite::ModuleStateManager<ChunkTableModule>::GetState(v->state);
  info->idxNum = 0;
  info->estimatedRows = static_cast<sqlite3_int64>(s->table->row_count());
  info->estimatedCost = static_cast<double>(s->table->row_count());
  return SQLITE_OK;
}

int ChunkTableModule::Open(sqlite3_vtab* tab, sqlite3_vtab_cursor** cursor) {
  auto* v = GetVtab(tab);
  auto* s = sqlite::ModuleStateManager<ChunkTableModule>::GetState(v->state);
  std::unique_ptr<Cursor> c = std::make_unique<Cursor>();
  c->table = s->table.get();
  *cursor = c.release();
  return SQLITE_OK;
}

int ChunkTableModule::Close(sqlite3_vtab_cursor* cursor) {
  std::unique_ptr<Cursor> c(GetCursor(cursor));
  return SQLITE_OK;
}

int ChunkTableModule::Filter(sqlite3_vtab_cursor* cursor,
                             int,
                             const char*,
                             int,
                             sqlite3_value**) {
  auto* c = GetCursor(cursor);
  c->chunk_idx = 0;
  c->row_in_chunk = 0;
  c->rowid = 0;
  return SQLITE_OK;
}

int ChunkTableModule::Next(sqlite3_vtab_cursor* cursor) {
  auto* c = GetCursor(cursor);
  ++c->rowid;
  ++c->row_in_chunk;
  if (c->row_in_chunk >= c->table->chunk(c->chunk_idx).row_count) {
    c->row_in_chunk = 0;
    ++c->chunk_idx;
  }
  return SQLITE_OK;
}

int ChunkTableModule::Eof(sqlite3_vtab_cursor* cursor) {
  auto* c = GetCursor(cursor);
  return c->chunk_idx >= c->table->chunk_count() ? 1 : 0;
}

int ChunkTableModule::Column(sqlite3_vtab_cursor* cursor,
                             sqlite3_context* ctx,
                             int col) {
  auto* c = GetCursor(cursor);
  core::exec::ColumnView view =
      c->table->ViewColumn(c->chunk_idx, static_cast<uint32_t>(col));
  pipeline::internal::ReadCell(view, c->row_in_chunk, c->table->pool(),
                               SqliteResultCallback{ctx});
  return SQLITE_OK;
}

int ChunkTableModule::Rowid(sqlite3_vtab_cursor* cursor, sqlite_int64* rowid) {
  *rowid = GetCursor(cursor)->rowid;
  return SQLITE_OK;
}

}  // namespace perfetto::trace_processor
