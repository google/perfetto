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

import {assertUnreachable} from '../base/assert';
import {featureFlags} from '../core/feature_flags';
import {OverrideState} from '../public/feature_flag';

export interface FestiveModeContext {
  readonly embedder: {readonly enableFestiveMode?: boolean};
  readonly testingMode: boolean;
}

export const FESTIVE_MODE_FLAG = featureFlags.register({
  id: 'dev.perfetto.FestiveMode',
  name: 'Festive UI theme',
  description: 'Enables seasonal festive logos and favicon.',
  defaultValue: true,
});

// Returns whether festive UI branding should be rendered.
//
// Requires the embedder to opt in via `embedder.enableFestiveMode`. When opted
// in, explicit feature flag overrides win; in Default state it follows the flag
// default except in automated testing mode (?testing=1) so existing screenshot
// tests remain unaffected.
export function isFestiveModeEnabled(app: FestiveModeContext): boolean {
  if (app.embedder.enableFestiveMode !== true) {
    return false;
  }
  const state = FESTIVE_MODE_FLAG.overriddenState();
  switch (state) {
    case OverrideState.TRUE:
      return true;
    case OverrideState.FALSE:
      return false;
    case OverrideState.DEFAULT:
      return !app.testingMode && FESTIVE_MODE_FLAG.defaultValue;
    default:
      assertUnreachable(state);
  }
}
