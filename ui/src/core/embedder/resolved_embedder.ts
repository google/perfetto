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

import {assertFalse} from '../../base/assert';
import {assetSrc} from '../../base/assets';
import type {Embedder} from './embedder';

const DEFAULT_SIDEBAR_LOGO = 'assets/brand.png';
const DEFAULT_HOME_PAGE_LOGO = 'assets/logo-3d.png';
const DEFAULT_FAVICON = 'assets/favicon.png';
const DEFAULT_DOCUMENTATION_URL = 'https://perfetto.dev/docs';
const DEFAULT_INTERNAL_BUG_URL = 'https://goto.google.com/perfetto-ui-bug';
const DEFAULT_EXTERNAL_BUG_URL =
  'https://github.com/google/perfetto/issues/new';

function resolveBrandingAsset(value: string): string {
  if (value.startsWith('data:')) {
    return value;
  }
  assertFalse(
    value.startsWith('http://') ||
      value.startsWith('https://') ||
      value.startsWith('//'),
    `Branding asset must be a bundled relative path or data: URI, got: ${value}`,
  );
  return assetSrc(value);
}

/**
 * Resolves an {@link Embedder} implementation once at boot so UI callers read
 * defaults and resolved asset URLs from one place instead of duplicating
 * fallback logic.
 */
export function resolveEmbedder(raw: Embedder) {
  const b = raw.branding;
  return {
    analyticsId: raw.analyticsId,
    extensionServer: raw.extensionServer,
    defaultPlugins: raw.defaultPlugins,
    documentationUrl: raw.documentationUrl ?? DEFAULT_DOCUMENTATION_URL,
    defaultTheme: raw.defaultTheme ?? ('light' as const),
    bugReportUrl(isInternalUser: boolean): string {
      return (
        raw.reportBugUrl ??
        (isInternalUser ? DEFAULT_INTERNAL_BUG_URL : DEFAULT_EXTERNAL_BUG_URL)
      );
    },
    branding: {
      badge: b?.badge,
      sidebarLogoUrl: resolveBrandingAsset(
        b?.sidebarLogo ?? DEFAULT_SIDEBAR_LOGO,
      ),
      homePageLogoUrl: resolveBrandingAsset(
        b?.homePageLogo ?? DEFAULT_HOME_PAGE_LOGO,
      ),
      faviconUrl: resolveBrandingAsset(b?.favicon ?? DEFAULT_FAVICON),
      appTitle: b?.appTitle,
    },
  } as const;
}

export type ResolvedEmbedder = ReturnType<typeof resolveEmbedder>;
