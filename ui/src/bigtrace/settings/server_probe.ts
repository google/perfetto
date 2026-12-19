// Copyright (C) 2026 The Android Open Source Project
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

import m from 'mithril';
import {
  BigtraceHttpError,
  BigtraceQueryClient,
} from '../query/bigtrace_query_client';
import {normalizeEndpoint} from './endpoint_url';

export type ProbeState = 'checking' | 'online' | 'offline';

const PROBE_TIMEOUT_MS = 4000;

// Whether a backend answers at `endpoint`. Asks for the trace presets, a GET
// that depends on nothing; an HTTP error is an answer too.
export async function probeServer(
  endpoint: string,
  timeoutMs = PROBE_TIMEOUT_MS,
): Promise<boolean> {
  const client = new BigtraceQueryClient(normalizeEndpoint(endpoint));
  try {
    await client.listTracePresets(AbortSignal.timeout(timeoutMs));
    return true;
  } catch (e) {
    return e instanceof BigtraceHttpError;
  }
}

// The latest probe of each endpoint; views read it and are redrawn on changes.
class ServerProbes {
  private readonly states = new Map<string, ProbeState>();

  get(endpoint: string): ProbeState | undefined {
    return this.states.get(normalizeEndpoint(endpoint));
  }

  async refresh(endpoint: string): Promise<void> {
    const key = normalizeEndpoint(endpoint);
    if (this.states.get(key) === 'checking') return;
    this.states.set(key, 'checking');
    this.states.set(key, (await probeServer(key)) ? 'online' : 'offline');
    m.redraw();
  }
}

export const serverProbes = new ServerProbes();
