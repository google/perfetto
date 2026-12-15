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

import type {Embedder} from './embedder';
import {defaultPlugins} from './default_plugins';

/** Embedder implementation for ui.perfetto.dev and localhost development. */
export class PerfettoUiEmbedder implements Embedder {
  readonly analyticsId = 'G-BD89KT2P3C';
  readonly extensionServer = {
    url: 'https://perfetto-gae-internal.googleplex.com/extension_server_assets',
    authType: 'https_sso' as const,
    previousUrls: ['https://perfetto-gae-internal.googleplex.com/'],
  };
  readonly brandingBadge = undefined;
  readonly defaultPlugins = defaultPlugins;
  readonly enableFestiveMode = true;
}
