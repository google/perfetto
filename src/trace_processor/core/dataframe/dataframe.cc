/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "src/trace_processor/core/dataframe/dataframe.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/span.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/dataframe/column_store.h"
#include "src/trace_processor/core/dataframe/specs.h"
#include "src/trace_processor/core/dataframe/types.h"

namespace perfetto::trace_processor::core::dataframe {

// static
std::vector<std::shared_ptr<Column>> Dataframe::CreateColumns(
    base::Span<const ColumnSpec> specs) {
  return CreateColumnVector(specs.data(), static_cast<uint32_t>(specs.size()),
                            nullptr);
}

// static
Dataframe Dataframe::FromColumns(std::vector<std::string> column_names,
                                 std::vector<std::shared_ptr<Column>> columns,
                                 uint32_t row_count,
                                 StringPool* string_pool) {
  return Dataframe(/*finalized=*/false, std::move(column_names),
                   std::move(columns), row_count, string_pool);
}

// static
Dataframe Dataframe::FromColumnStores(
    const DataframeSpec& spec,
    std::vector<std::unique_ptr<ColumnStore>> stores,
    uint32_t row_count,
    StringPool* string_pool) {
  PERFETTO_CHECK(spec.column_names.size() == spec.column_specs.size());
  PERFETTO_CHECK(spec.column_specs.size() == stores.size());
  std::vector<std::shared_ptr<Column>> columns;
  columns.reserve(stores.size());
  for (size_t i = 0; i < stores.size(); ++i) {
    PERFETTO_CHECK(stores[i] != nullptr);
    const ColumnSpec& cs = spec.column_specs[i];
    columns.emplace_back(std::make_shared<Column>(
        Column{cs.type, cs.nullability, cs.sort_state, cs.duplicate_state,
               SpecializedStorage{}, 0, 0, std::move(stores[i])}));
  }
  Dataframe df(/*finalized=*/false, spec.column_names, std::move(columns),
               row_count, string_pool);
  df.FinalizeWithoutStatistics();
  return df;
}

Dataframe::Dataframe(StringPool* string_pool,
                     uint32_t column_count,
                     const char* const* column_names,
                     const ColumnSpec* column_specs,
                     const ColumnStoreFactory& store_factory)
    : Dataframe(
          false,
          std::vector<std::string>(column_names, column_names + column_count),
          CreateColumnVector(column_specs, column_count, &store_factory),
          0,
          string_pool) {}

Dataframe::Dataframe(bool finalized,
                     std::vector<std::string> column_names,
                     std::vector<std::shared_ptr<Column>> columns,
                     uint32_t row_count,
                     StringPool* string_pool)
    : column_names_(std::move(column_names)),
      columns_(std::move(columns)),
      row_count_(row_count),
      string_pool_(string_pool) {
  column_ptrs_.reserve(columns_.size());
  for (const auto& col : columns_) {
    PERFETTO_DCHECK(col->store);
    column_ptrs_.emplace_back(col.get());
  }
  if (finalized) {
    Finalize();
  }
}

Dataframe& Dataframe::operator=(Dataframe&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  const uint64_t previous_mutations = mutations();
  column_names_ = std::move(other.column_names_);
  columns_ = std::move(other.columns_);
  column_ptrs_ = std::move(other.column_ptrs_);
  tails_ = std::move(other.tails_);
  indexes_ = std::move(other.indexes_);
  row_count_ = other.row_count_;
  row_capacity_ = other.row_capacity_;
  other.row_capacity_ = 0;
  string_pool_ = other.string_pool_;
  non_column_mutations_ = previous_mutations + 1;
  finalized_ = other.finalized_;
  ++replacement_generation_;
  return *this;
}

Dataframe& Dataframe::operator=(const Dataframe& other) {
  if (this != &other) {
    *this = Dataframe(other);
  }
  return *this;
}

void Dataframe::Clear() {
  PERFETTO_DCHECK(!finalized_);
  tails_.clear();
  for (const auto& c : columns_) {
    c->store->Clear();
  }
  row_count_ = 0;
  row_capacity_ = 0;
  ++non_column_mutations_;
}

Dataframe Dataframe::AddIndex(Index index) const {
  PERFETTO_CHECK(finalized_);
  Dataframe result(*this);
  result.indexes_.emplace_back(std::move(index));
  ++result.non_column_mutations_;
  return result;
}

Dataframe Dataframe::RemoveIndexAt(uint32_t pos) const {
  PERFETTO_CHECK(finalized_);
  Dataframe result(*this);
  result.indexes_.erase(result.indexes_.begin() +
                        static_cast<std::ptrdiff_t>(pos));
  ++result.non_column_mutations_;
  return result;
}

void Dataframe::GrowRowCapacity() {
  PERFETTO_DCHECK((row_count_ & kChunkMask) == 0);
  if (row_count_ > 0) {
    uint32_t prev_chunk = (row_count_ >> kChunkBits) - 1;
    for (const auto& c : columns_) {
      c->store->CommitTailChunk(prev_chunk, kChunkSize);
    }
  }
  uint32_t new_chunk = row_count_ >> kChunkBits;
  tails_.resize(columns_.size());
  for (size_t i = 0; i < columns_.size(); ++i) {
    tails_[i] = columns_[i]->store->BeginTailChunk(new_chunk);
  }
  row_capacity_ = row_count_ + kChunkSize;
}

void Dataframe::Finalize() {
  FinalizeColumns(/*estimate_distinct=*/true);
}

void Dataframe::FinalizeWithoutStatistics() {
  FinalizeColumns(/*estimate_distinct=*/false);
}

void Dataframe::FinalizeColumns(bool estimate_distinct) {
  if (finalized_) {
    return;
  }
  if (row_capacity_ > 0 && row_count_ > 0) {
    uint32_t last_chunk = (row_count_ - 1) >> kChunkBits;
    uint32_t tail_len = ((row_count_ - 1) & kChunkMask) + 1;
    for (const auto& c : columns_) {
      c->store->CommitTailChunk(last_chunk, tail_len);
    }
  }
  tails_.clear();
  row_capacity_ = 0;
  finalized_ = true;
  for (const auto& c : columns_) {
    c->estimated_distinct =
        c->store->Finalize(row_count_, estimate_distinct, c->duplicate_state);
  }
  ++non_column_mutations_;
}

dataframe::Dataframe Dataframe::CopyFinalized() const {
  PERFETTO_CHECK(finalized_);
  return *this;
}

DataframeSpec Dataframe::CreateSpec() const {
  DataframeSpec spec{column_names_, {}};
  spec.column_specs.reserve(columns_.size());
  for (const auto& c : columns_) {
    spec.column_specs.push_back(
        {c->type, c->nullability, c->sort_state, c->duplicate_state});
  }
  return spec;
}

std::vector<std::shared_ptr<Column>> Dataframe::CreateColumnVector(
    const ColumnSpec* column_specs,
    uint32_t column_count,
    const ColumnStoreFactory* store_factory) {
  std::vector<std::shared_ptr<Column>> columns;
  columns.reserve(column_count);
  for (uint32_t i = 0; i < column_count; ++i) {
    const ColumnSpec& cs = column_specs[i];
    std::unique_ptr<ColumnStore> store;
    if (store_factory && *store_factory) {
      store = (*store_factory)(cs);
    }
    if (!store) {
      store = MakeChunkedColumnStore(cs.type, cs.nullability);
    }
    columns.emplace_back(std::make_shared<Column>(
        Column{cs.type, cs.nullability, cs.sort_state, cs.duplicate_state,
               SpecializedStorage{}, 0, 0, std::move(store)}));
  }
  return columns;
}

}  // namespace perfetto::trace_processor::core::dataframe
