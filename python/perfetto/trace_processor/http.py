#!/usr/bin/env python3
# Copyright (C) 2020 The Android Open Source Project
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

import http.client
import shutil
from typing import Any, BinaryIO, Optional, Union

from perfetto.trace_processor.protos import ProtoFactory
from perfetto.trace_processor.backend import TraceProcessorBackend


class TraceProcessorHttp(TraceProcessorBackend):

  conn: http.client.HTTPConnection

  def __init__(self, url: str, protos: ProtoFactory):
    super().__init__(protos)
    self.conn = http.client.HTTPConnection(url)

  def close(self) -> None:
    self.conn.close()

  def execute_query(self, query: str) -> Any:
    args = self.protos.QueryArgs()
    args.sql_query = query
    byte_data = args.SerializeToString()
    self.conn.request('POST', '/query', body=byte_data)
    with self.conn.getresponse() as f:
      result = self.protos.QueryResult()
      result.ParseFromString(f.read())
      return result

  def compute_metric(self, metrics: list[str]) -> Any:
    args = self.protos.ComputeMetricArgs()
    args.metric_names.extend(metrics)
    byte_data = args.SerializeToString()
    self.conn.request('POST', '/compute_metric', body=byte_data)
    with self.conn.getresponse() as f:
      result = self.protos.ComputeMetricResult()
      result.ParseFromString(f.read())
      return result

  def trace_summary(self,
                    specs: list[Union[str, bytes]],
                    metric_ids: Optional[list[str]] = None,
                    metadata_query_id: Optional[str] = None) -> Any:
    args = self.protos.TraceSummaryArgs()
    self._fill_trace_summary_args(args, specs, metric_ids, metadata_query_id)
    byte_data = args.SerializeToString()
    self.conn.request('POST', '/trace_summary', body=byte_data)
    with self.conn.getresponse() as f:
      result = self.protos.TraceSummaryResult()
      result.ParseFromString(f.read())
      return result

  def parse(self, chunk: bytes) -> Any:
    self.conn.request('POST', '/parse', body=chunk)
    with self.conn.getresponse() as f:
      result = self.protos.AppendTraceDataResult()
      result.ParseFromString(f.read())
      return result

  def notify_eof(self) -> bytes:
    self.conn.request('GET', '/notify_eof')
    with self.conn.getresponse() as f:
      return f.read()

  def status(self) -> Any:
    self.conn.request('GET', '/status')
    with self.conn.getresponse() as f:
      result = self.protos.StatusResult()
      result.ParseFromString(f.read())
      return result

  def enable_metatrace(self) -> bytes:
    self.conn.request('GET', '/enable_metatrace')
    with self.conn.getresponse() as f:
      return f.read()

  def disable_and_read_metatrace(self) -> Any:
    self.conn.request('GET', '/disable_and_read_metatrace')
    with self.conn.getresponse() as f:
      result = self.protos.DisableAndReadMetatraceResult()
      result.ParseFromString(f.read())
      return result

  def export(self, output_file: BinaryIO, export_format: str) -> None:
    """Streams an export directly to an open file object."""
    args = self.protos.ExportArgs()
    if export_format == 'perfetto':
      args.format = self.protos.ExportArgs.Format.PERFETTO
    elif export_format == 'arrow_tar':
      args.format = self.protos.ExportArgs.Format.ARROW_TAR
    elif export_format == 'arrow_zstd_tar':
      args.format = self.protos.ExportArgs.Format.ARROW_ZSTD_TAR
    elif export_format == 'sqlite':
      args.format = self.protos.ExportArgs.Format.SQLITE
    else:
      raise ValueError(f'Unknown export format: {export_format}')
    self.conn.request('POST', '/export', body=args.SerializeToString())
    with self.conn.getresponse() as f:
      shutil.copyfileobj(f, output_file, 65536)
