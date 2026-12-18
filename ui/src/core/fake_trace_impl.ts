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

import z from 'zod';
import {Time, timezoneOffsetMap} from '../base/time';
import {EngineBase} from '../trace_processor/engine';
import {createTraceLoadId} from './analytics/analytics_impl';
import {AppImpl} from './app_impl';
import {InMemoryStorage} from './in_memory_storage';
import {SettingsManagerImpl} from './settings_manager';
import {TraceImpl} from './trace_impl';
import type {TraceInfoImpl} from './trace_info_impl';
import {
  DurationPrecision,
  RealtimeTimestampStyle,
  TimestampFormat,
} from '../public/timeline';
import {commandInvocationArraySchema} from './command_manager';

export interface FakeTraceImplArgs {
  // If true suppresses exceptions when trying to issue a query. This is to
  // catch bugs where we are trying to query an empty instance. However some
  // unittests need to do so. Default: false.
  allowQueries?: boolean;
  // Optional overrides applied to the default fake trace info.
  traceInfo?: Partial<TraceInfoImpl>;
}

let appImplInitialized = false;

export function initializeAppImplForTesting(): AppImpl {
  if (!appImplInitialized) {
    appImplInitialized = true;

    const settingsManager = new SettingsManagerImpl(new InMemoryStorage());
    AppImpl.initialize({
      initialRouteArgs: {},
      settingsManager,
      timestampFormatSetting: settingsManager.register({
        id: 'timestampFormat',
        name: 'Timestamp Format',
        description: '',
        defaultValue: TimestampFormat.Timecode,
        schema: z.enum(TimestampFormat),
      }),
      durationPrecisionSetting: settingsManager.register({
        id: 'durationPrecision',
        name: 'Duration Precision',
        description: '',
        defaultValue: DurationPrecision.Full,
        schema: z.enum(DurationPrecision),
      }),
      realtimeTimestampStyleSetting: settingsManager.register({
        id: 'realtimeTimestampStyle',
        name: 'Realtime Timestamp Style',
        description: '',
        defaultValue: RealtimeTimestampStyle.Iso8601,
        schema: z.enum(RealtimeTimestampStyle),
      }),
      timezoneOverrideSetting: settingsManager.register({
        id: 'timezoneOverride',
        name: 'Timezone Override',
        description: 'What timezone to use for displaying timestamps.',
        schema: z.enum(Object.keys(timezoneOffsetMap) as [string, ...string[]]),
        defaultValue: '(UTC+00:00) London, Dublin, Lisbon, Casablanca',
      }),
      analyticsSetting: settingsManager.register({
        id: 'analyticsEnable',
        name: 'Enable UI Telemetry',
        description: '',
        schema: z.boolean(),
        defaultValue: true,
      }),
      startupCommandsSetting: settingsManager.register({
        id: 'startupCommands',
        name: 'Startup Commands',
        description: '',
        schema: commandInvocationArraySchema,
        defaultValue: [],
      }),
      enforceStartupCommandAllowlistSetting: settingsManager.register({
        id: 'enforceStartupCommandAllowlist',
        name: 'Enforce Startup Command Allowlist',
        description: '',
        schema: z.boolean(),
        defaultValue: true,
      }),
    });
  }
  return AppImpl.instance;
}

// For testing purposes only. A loaded trace's details, without loading one.
export function createFakeTraceInfo(): TraceInfoImpl {
  return {
    source: {type: 'URL', url: ''},
    traceLoadId: createTraceLoadId(),
    traceTitle: '',
    traceUrl: '',
    start: Time.fromSeconds(0),
    end: Time.fromSeconds(10),
    unixOffset: Time.ZERO,
    tzOffMin: 0,
    importErrors: 0,
    traceTypes: ['proto'],
    hasFtrace: false,
    uuid: '',
    cached: false,
    shareable: false,
    downloadable: false,
  };
}

// For testing purposes only.
export function createFakeTraceImpl(args: FakeTraceImplArgs = {}) {
  initializeAppImplForTesting();
  AppImpl.instance.closeCurrentTrace();
  const trace = new TraceImpl(
    AppImpl.instance,
    new FakeEngine(args.allowQueries ?? false),
    {...createFakeTraceInfo(), ...args.traceInfo},
  );
  AppImpl.instance.setActiveTrace(trace);
  return trace;
}

class FakeEngine extends EngineBase {
  readonly mode = 'WASM';
  id: string = 'TestEngine';

  constructor(private allowQueries: boolean) {
    super();
  }

  rpcSendRequestBytes(_data: Uint8Array) {
    if (!this.allowQueries) {
      throw new Error(
        'FakeEngine.query() should never be reached. ' +
          'If this is a unittest, try adding {allowQueries: true} to the ' +
          'createFakeTraceImpl() call.',
      );
    }
  }

  [Symbol.dispose]() {}
}
