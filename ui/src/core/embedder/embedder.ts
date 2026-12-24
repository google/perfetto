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

/**
 * Configuration for an embedder-provided default extension server.
 */
export interface EmbedderExtensionServer {
  readonly url: string;
  readonly authType: 'none' | 'https_sso';
  // Old URLs of this server: saved entries pointing at them are removed.
  readonly previousUrls?: ReadonlyArray<string>;
}

/**
 * A small label drawn in the top-right corner of the sidebar header, on top
 * of the sidebar logo.
 */
export interface BrandingBadge {
  /** The text to display, e.g. "BRAND". */
  readonly text: string;
  /** CSS color for the text, e.g. "#e07020". */
  readonly color?: string;
  /** Optional Material icon name to display before the text. */
  readonly icon?: string;
  /**
   * Optional inline image data URI to display before the text (e.g.
   * `data:image/svg+xml;base64,...`). Takes precedence over `icon` when
   * both are specified. Only data URIs are supported; external URLs are not
   * allowed.
   */
  readonly image?: string;
}

/**
 * Embedder customization of the UI's branding. Every field is optional and
 * omitted fields keep the Perfetto default.
 *
 * Logo and favicon values may be either paths relative to the UI root (e.g.
 * 'assets/my-logo.png', bundled with the UI) or inline data URIs (e.g.
 * 'data:image/svg+xml,...'). External URLs are not allowed.
 *
 * Example: a custom sidebar logo with a text badge on top of it:
 *   readonly branding = {
 *     sidebarLogo: 'assets/my-brand.png',
 *     badge: {text: 'BRAND', color: '#e07020'},
 *   };
 */
export interface Branding {
  /** Label drawn on top of the sidebar logo. Default: none. */
  readonly badge?: BrandingBadge;
  /** Logo shown in the sidebar header. Default: 'assets/brand.png'. */
  readonly sidebarLogo?: string;
  /** Logo shown on the home page. Default: 'assets/logo-3d.png'. */
  readonly homePageLogo?: string;
  /** Page favicon. Default: 'assets/favicon.png'. */
  readonly favicon?: string;
  /**
   * Application name used in the browser tab title. Default: the initial
   * document.title from index.html, or 'Perfetto UI'.
   */
  readonly appTitle?: string;
}

/**
 * Interface for embedder-specific behavior. Different implementations allow
 * the UI to adapt to the environment it's running in (e.g. ui.perfetto.dev
 * vs a third-party embedding).
 */
export interface Embedder {
  // Returns the Google Analytics measurement ID, or undefined if analytics
  // should not be enabled for this embedder.
  readonly analyticsId: string | undefined;

  // Returns the default extension server that should be added on startup if
  // not already configured by the user. Undefined means no default.
  readonly extensionServer: EmbedderExtensionServer | undefined;

  // Returns the branding customization, or undefined to use the Perfetto
  // defaults.
  readonly branding: Branding | undefined;

  // Returns the list of plugin IDs that should be enabled by default.
  readonly defaultPlugins: ReadonlyArray<string>;

  // Optional documentation link shown in the support menu.
  readonly documentationUrl?: string;

  // Optional bug report link overriding the default policy URL.
  readonly reportBugUrl?: string;

  // Optional default UI color theme. Defaults to 'light'.
  readonly defaultTheme?: 'light' | 'dark';
}
