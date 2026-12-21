// Copyright (C) 2024 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import type {SerializedAppState} from './state_serialization_schema';
import type {TraceStream} from '../public/stream';

interface CommonTraceProps {
  serializedAppState?: SerializedAppState;
}

export type TraceSource = CommonTraceProps &
  (
    | TraceFileSource
    | TraceArrayBufferSource
    | TraceUrlSource
    | TraceHttpRpcSource
    | TraceMultipleFilesSource
    | TraceStreamSource
  );

export interface TraceFileSource {
  readonly type: 'FILE';
  readonly file: File;
}

export interface TraceMultipleFilesSource {
  readonly type: 'MULTIPLE_FILES';
  readonly files: ReadonlyArray<File>;
}

export interface TraceUrlSource {
  readonly type: 'URL';
  readonly url: string;
  readonly title?: string;
  // Permalink hash (?s=...) when loaded via loadPermalink(), so trace loading
  // and navigation can keep the shareable permalink URL in the address bar.
  readonly permalinkId?: string;
}

export interface TraceStreamSource {
  readonly type: 'STREAM';
  readonly stream: TraceStream;
  readonly title?: string;
  readonly pluginArgs?: {[pluginId: string]: {[key: string]: unknown}};
  readonly getTraceFile?: () => Promise<Blob>;
}

export interface TraceHttpRpcSource {
  readonly type: 'HTTP_RPC';
}

export interface TraceArrayBufferSource {
  readonly type: 'ARRAY_BUFFER';
  readonly buffer: ArrayBuffer;
  readonly title: string;
  readonly fileName?: string;
  readonly url?: string;

  // |uuid| is set only when loading via ?local_cache_key=1234. When set,
  // this matches global.state.traceUuid, with the exception of the following
  // time window: When a trace T1 is loaded and the user loads another trace T2,
  // this |uuid| will be == T2, but the globals.state.traceUuid will be
  // temporarily == T1 until T2 has been loaded (consistently to what happens
  // with all other state fields).
  readonly uuid?: string;

  // Whether the UI may share the trace externally (e.g. upload it to GCS
  // as a permalink) and/or download it to disk. Both default to true when
  // unset. The postMessage handler sets them explicitly to false unless the
  // sender opts in (see post_message_handler.ts). These replace the legacy
  // |localOnly| field.
  readonly shareable?: boolean;
  readonly downloadable?: boolean;

  // Whether the trace may be stored in the cache storage, so that reloading
  // the page (?local_cache_key=...) reopens it. Defaults to true when unset.
  readonly cacheable?: boolean;

  // Allows to pass extra arguments to plugins. This can be read by plugins
  // onTraceLoad() and can be used to trigger plugin-specific-behaviours (e.g.
  // allow dashboards like APC to pass extra data to materialize onto tracks).
  // The format is the following:
  // pluginArgs: {
  //   'dev.perfetto.PluginFoo': { 'key1': 'value1', 'key2': 1234 }
  //   'dev.perfetto.PluginBar': { 'key3': '...', 'key4': ... }
  // }
  readonly pluginArgs?: {[pluginId: string]: {[key: string]: unknown}};
}
