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

import {OverrideState} from '../../public/feature_flag';
import {featureFlags} from '../feature_flags';
import type {Branding, Embedder} from './embedder';
import {defaultPlugins} from './default_plugins';

const FESTIVE_MODE_FLAG = featureFlags.register({
  id: 'dev.perfetto.FestiveMode',
  name: 'Festive UI theme',
  description: 'Enables seasonal festive logos and favicon.',
  defaultValue: false,
});

const FESTIVE_BRANDING: Branding = {
  sidebarLogo: 'assets/brand-festive.png',
  homePageLogo: 'assets/logo-3d-festive.png',
  favicon: 'assets/favicon-festive.png',
};

/** Embedder implementation for ui.perfetto.dev and localhost development. */
export class PerfettoUiEmbedder implements Embedder {
  readonly analyticsId = 'G-BD89KT2P3C';
  readonly extensionServer = {
    url: 'https://perfetto-gae-internal.googleplex.com/extension_server_assets',
    authType: 'https_sso' as const,
    previousUrls: ['https://perfetto-gae-internal.googleplex.com/'],
  };
  readonly branding: Branding | undefined;
  readonly defaultPlugins = defaultPlugins;

  constructor(testingMode: boolean) {
    this.branding = isFestiveModeEnabled(testingMode)
      ? FESTIVE_BRANDING
      : undefined;
  }
}

function isFestiveModeEnabled(testingMode: boolean): boolean {
  // Unless explicitly overridden, stay off in testing mode so screenshot tests
  // are unaffected.
  if (FESTIVE_MODE_FLAG.overriddenState() === OverrideState.DEFAULT) {
    return !testingMode && FESTIVE_MODE_FLAG.defaultValue;
  }
  return FESTIVE_MODE_FLAG.get();
}
