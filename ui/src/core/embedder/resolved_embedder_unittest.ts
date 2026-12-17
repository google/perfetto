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

import {assetSrc} from '../../base/assets';
import type {Embedder} from './embedder';
import {ResolvedEmbedder} from './resolved_embedder';

function makeEmbedder(overrides: Partial<Embedder> = {}): Embedder {
  return {
    analyticsId: undefined,
    extensionServer: undefined,
    branding: undefined,
    defaultPlugins: ['dev.perfetto.Example'],
    ...overrides,
  };
}

describe('ResolvedEmbedder', () => {
  test('provides default branding assets when omitted', () => {
    const resolved = new ResolvedEmbedder(makeEmbedder());
    expect(resolved.defaultPlugins).toEqual(['dev.perfetto.Example']);
    expect(resolved.documentationUrl).toBe('https://perfetto.dev/docs');
    expect(resolved.defaultTheme).toBe('light');
    expect(resolved.bugReportUrl(false)).toBe(
      'https://github.com/google/perfetto/issues/new',
    );
    expect(resolved.bugReportUrl(true)).toBe(
      'https://goto.google.com/perfetto-ui-bug',
    );
    expect(resolved.branding).toEqual({
      badge: undefined,
      sidebarLogoUrl: assetSrc('assets/brand.png'),
      homePageLogoUrl: assetSrc('assets/logo-3d.png'),
      faviconUrl: assetSrc('assets/favicon.png'),
      appTitle: undefined,
    });
  });

  test('forwards custom branding assets and embedder fields', () => {
    const badge = {text: 'DEV', color: '#ff0000'};
    const resolved = new ResolvedEmbedder(
      makeEmbedder({
        analyticsId: 'G-TEST',
        documentationUrl: 'https://example.com/docs',
        reportBugUrl: 'https://example.com/bugs',
        defaultTheme: 'dark',
        branding: {
          badge,
          appTitle: 'Custom Tool',
          sidebarLogo: 'assets/custom-brand.png',
          homePageLogo: 'assets/custom-home.png',
          favicon: 'assets/custom-favicon.png',
        },
      }),
    );
    expect(resolved.analyticsId).toBe('G-TEST');
    expect(resolved.documentationUrl).toBe('https://example.com/docs');
    expect(resolved.bugReportUrl(false)).toBe('https://example.com/bugs');
    expect(resolved.bugReportUrl(true)).toBe('https://example.com/bugs');
    expect(resolved.defaultTheme).toBe('dark');
    expect(resolved.branding).toEqual({
      badge,
      appTitle: 'Custom Tool',
      sidebarLogoUrl: assetSrc('assets/custom-brand.png'),
      homePageLogoUrl: assetSrc('assets/custom-home.png'),
      faviconUrl: assetSrc('assets/custom-favicon.png'),
    });
  });

  test('passes through inline data URIs and rejects external branding URLs', () => {
    const svgUri = 'data:image/svg+xml,%3Csvg%3E%3C/svg%3E';
    const resolved = new ResolvedEmbedder(
      makeEmbedder({
        branding: {
          sidebarLogo: svgUri,
          homePageLogo: svgUri,
          favicon: svgUri,
        },
      }),
    );
    expect(resolved.branding.sidebarLogoUrl).toBe(svgUri);
    expect(resolved.branding.homePageLogoUrl).toBe(svgUri);
    expect(resolved.branding.faviconUrl).toBe(svgUri);

    for (const bad of [
      'https://example.com/logo.png',
      'http://example.com/logo.png',
      '//example.com/logo.png',
    ]) {
      const invalid = new ResolvedEmbedder(
        makeEmbedder({branding: {sidebarLogo: bad}}),
      );
      expect(() => invalid.branding).toThrow(/data: URI/);
    }
  });
});
