# Copyright (C) 2024 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import itertools
from collections.abc import Sized
from typing import TYPE_CHECKING, Any, Final, Optional, TypeVar, Union

from perfetto.common.exceptions import PerfettoException

if TYPE_CHECKING:
  import pandas as pd
  import numpy as np
  import polars as pl
  import pyarrow as pa

  HAS_PANDAS: Final[bool] = True
  HAS_NUMPY: Final[bool] = True
  HAS_POLARS: Final[bool] = True
  HAS_PYARROW: Final[bool] = True
else:
  try:
    import pandas as pd
    HAS_PANDAS = True
  except ModuleNotFoundError:
    HAS_PANDAS = False
  except ImportError:
    HAS_PANDAS = False

  try:
    import numpy as np
    HAS_NUMPY = True
  except ModuleNotFoundError:
    HAS_NUMPY = False
  except ImportError:
    HAS_NUMPY = False

  try:
    import polars as pl
    HAS_POLARS = True
  except ModuleNotFoundError:
    HAS_POLARS = False
  except ImportError:
    HAS_POLARS = False

  try:
    import pyarrow as pa
    HAS_PYARROW = True
  except ModuleNotFoundError:
    HAS_PYARROW = False
  except ImportError:
    HAS_PYARROW = False

_SelfT = TypeVar("_SelfT", bound="QueryResultIterator")

# Values of these constants correspond to the QueryResponse message at
# protos/perfetto/trace_processor/trace_processor.proto
QUERY_CELL_INVALID_FIELD_ID = 0
QUERY_CELL_NULL_FIELD_ID = 1
QUERY_CELL_VARINT_FIELD_ID = 2
QUERY_CELL_FLOAT64_FIELD_ID = 3
QUERY_CELL_STRING_FIELD_ID = 4
QUERY_CELL_BLOB_FIELD_ID = 5
QUERY_CELL_TYPE_COUNT = 6


def _extract_strings(x: Union[str, bytes]):
  # It's possible on some occasions that there are non UTF-8 characters
  # in the string_cells field. If this is the case, string_cells is
  # a bytestring which needs to be decoded (but passing ignore so that
  # we don't fail in decoding).
  if isinstance(x, bytes):
    input = x.decode('utf-8', 'ignore')
  else:
    # Can occur when |x| is a str which happens when everything
    # in it is UTF-8 (protobuf automatically does the conversion if it can).
    input = x
  res = input.split('\0')
  if res:
    res.pop()
  return res


_CELL_TYPE_NAMES = {
    QUERY_CELL_VARINT_FIELD_ID: 'integer',
    QUERY_CELL_FLOAT64_FIELD_ID: 'float',
    QUERY_CELL_STRING_FIELD_ID: 'string',
    QUERY_CELL_BLOB_FIELD_ID: 'blob',
}

_NUMERIC_CELL_TYPES = {QUERY_CELL_VARINT_FIELD_ID, QUERY_CELL_FLOAT64_FIELD_ID}


class _Column:
  """The cells of one result column, with the cell types seen in it."""

  def __init__(self, name: str, values, types):
    self.name = name
    self.values = values
    if HAS_NUMPY and isinstance(types, np.ndarray):
      seen = set(np.unique(types).tolist())
    else:
      seen = set(types)
    self.types = seen - {QUERY_CELL_NULL_FIELD_ID}

  def is_mixed(self):
    return len(self.types) > 1 and self.types != _NUMERIC_CELL_TYPES

  def describe_types(self):
    names = (_CELL_TYPE_NAMES.get(t, str(t)) for t in self.types)
    return ', '.join(sorted(names))


# Provides a Python interface to operate on the contents of QueryResult protos
class QueryResultIterator(Sized):
  # This is the class returned to the user and contains one row of the
  # resultant query. Each column name is stored as an attribute of this
  # class, with the value corresponding to the column name and row in
  # the query results table.
  class Row(object):
    # Required for pytype to correctly infer attributes from Row objects
    _HAS_DYNAMIC_ATTRIBUTES = True

    if TYPE_CHECKING:

      def __getattr__(self, name: str) -> Any:
        ...

    def __str__(self):
      return str(self.__dict__)

    def __repr__(self):
      return repr(self.__dict__)

  column_names: list[str]
  column_count: int
  cell_count: int
  row_count: int
  cell_index: int
  cells: Union["np.ndarray[tuple[int], np.dtype[np.object_]]", list[Any]]

  def __init__(self, column_names: list[str], batches: list):
    self.column_names = list(column_names)
    self.column_count = len(column_names)

    if batches and not batches[-1].is_last_batch:
      raise PerfettoException('Last batch did not have is_last_batch flag set')

    self.cell_count = sum(len(b.cells) for b in batches)
    for b in batches:
      if self.column_count > 0 and len(b.cells) % self.column_count != 0:
        raise PerfettoException(
            f"Result has {self.cell_count} cells, not divisible by {self.column_count} columns"
        )

    self.row_count = self.cell_count // self.column_count if self.column_count > 0 else 0
    self.cell_index = 0

    if HAS_NUMPY:
      self.cells = np.empty(self.cell_count, dtype='object')
      self._cell_types = np.empty(self.cell_count, dtype=np.int64)
      cell_count = 0
      for b in batches:
        all_cells = np.array(b.cells, dtype=np.int64)
        all_cells_count = len(all_cells)
        cut = self.cells[cell_count:cell_count + all_cells_count]
        cut[all_cells == QUERY_CELL_NULL_FIELD_ID] = None
        cut[all_cells == QUERY_CELL_VARINT_FIELD_ID] = b.varint_cells
        cut[all_cells == QUERY_CELL_FLOAT64_FIELD_ID] = b.float64_cells
        cut[all_cells == QUERY_CELL_STRING_FIELD_ID] = _extract_strings(
            b.string_cells)
        cut[all_cells == QUERY_CELL_BLOB_FIELD_ID] = b.blob_cells
        self._cell_types[cell_count:cell_count + all_cells_count] = all_cells
        cell_count += all_cells_count
    else:
      self.cells = [None] * self.cell_count
      self._cell_types = list(
          itertools.chain.from_iterable(b.cells for b in batches))
      cells = [
          [],
          [],
          list(itertools.chain.from_iterable(b.varint_cells for b in batches)),
          list(itertools.chain.from_iterable(b.float64_cells for b in batches)),
          list(
              itertools.chain.from_iterable(
                  _extract_strings(b.string_cells) for b in batches)),
          list(itertools.chain.from_iterable(b.blob_cells for b in batches)),
      ]
      cell_offsets = [0] * (QUERY_CELL_BLOB_FIELD_ID + 1)
      for i, ct in enumerate(self._cell_types):
        self.cells[i] = cells[ct][
            cell_offsets[ct]] if ct != QUERY_CELL_NULL_FIELD_ID else None
        cell_offsets[ct] += 1

  def _columns(self) -> list[_Column]:
    n = self.column_count
    return [
        _Column(name, self.cells[i::n], self._cell_types[i::n])
        for i, name in enumerate(self.column_names)
    ]

  # To use the query result as a populated Pandas dataframe, this
  # function must be called directly after calling query inside
  # TraceProcessor / Bigtrace.
  def as_pandas_dataframe(self) -> "pd.DataFrame":
    if HAS_PANDAS and HAS_NUMPY:
      assert isinstance(self.cells, np.ndarray)
      return pd.DataFrame(
          self.cells.reshape((self.row_count, self.column_count)),
          columns=self.column_names)
    else:
      raise PerfettoException(
          'pandas/numpy dependency missing. Please run `pip3 install pandas numpy`'
      )

  # To use the query result as a populated Polars dataframe, this
  # function must be called directly after calling query inside
  # TraceProcessor.
  def as_polars_dataframe(self) -> "pl.DataFrame":
    if not HAS_POLARS:
      raise PerfettoException(
          'polars dependency missing. Please run `pip3 install polars`')
    if self.column_count == 0:
      return pl.DataFrame()
    col_data = {
        name: self.cells[i::self.column_count]
        for i, name in enumerate(self.column_names)
    }
    return pl.DataFrame(col_data)

  # Converts the query result to a pyarrow Table. The conversion happens in
  # Python, from the cells already received; it does not change what Trace
  # Processor sends.
  #
  # Each column is typed from the cells in it. A column mixing integers and
  # floats becomes float64. Raises PerfettoException for a column which mixes
  # strings or blobs with other types, as Arrow requires one type per column.
  def as_arrow_table(self) -> "pa.Table":
    if not HAS_PYARROW:
      raise PerfettoException(
          'pyarrow dependency missing. Please run `pip3 install pyarrow`')
    arrays = []
    for col in self._columns():
      if col.is_mixed():
        raise PerfettoException(
            f"Column '{col.name}' mixes {col.describe_types()} values, which "
            'Arrow cannot represent. CAST the column to a single type.')
      arrays.append(
          pa.array(self._column_values(col), type=self._arrow_type(col)))
    return pa.Table.from_arrays(arrays, names=self.column_names)

  # Implements the Arrow PyCapsule interface, so the result can be passed
  # directly to pyarrow, polars, DuckDB and other Arrow consumers.
  def __arrow_c_stream__(self,
                         requested_schema: Optional[object] = None) -> object:
    return self.as_arrow_table().__arrow_c_stream__(requested_schema)

  @staticmethod
  def _column_values(col: _Column):
    values = list(col.values)
    if col.types == _NUMERIC_CELL_TYPES:
      return [None if v is None else float(v) for v in values]
    return values

  @staticmethod
  def _arrow_type(col: _Column):
    if not col.types:
      return pa.null()
    if col.types == {QUERY_CELL_VARINT_FIELD_ID}:
      return pa.int64()
    if col.types <= _NUMERIC_CELL_TYPES:
      return pa.float64()
    if col.types == {QUERY_CELL_STRING_FIELD_ID}:
      return pa.string()
    return pa.binary()

  def __len__(self) -> int:
    return self.row_count

  def __iter__(self: _SelfT) -> _SelfT:
    return self

  def __next__(self) -> Row:
    if self.cell_index == self.cell_count:
      raise StopIteration
    result = QueryResultIterator.Row()
    for i, column_name in enumerate(self.column_names):
      setattr(result, column_name, self.cells[self.cell_index + i])
    self.cell_index += self.column_count
    return result
