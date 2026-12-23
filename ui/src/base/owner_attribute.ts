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
import {FEATURE_ATTRIBUTE, type FeatureName} from './feature_name';

// The DOM attribute that names the owner of an area of the screen. When labels
// are nested, the innermost one wins. Core writes it wherever it draws
// registered UI. Placing it here in base/ so that widgets, which can't import
// core/, can write it too.
export const OWNER_ATTRIBUTE = 'data-owner';

// Marks an element drawn above the rest of the page (a popup, dialog backdrop,
// or cookie banner), so ownership attribution treats it as covering whatever
// sits behind it.
export const OWNER_IS_OVERLAY_ATTRIBUTE = 'data-owner-is-overlay';

/**
 * Wraps `children` in an element that names their owner (and optional
 * sub-feature). The element uses display: contents, so it doesn't affect
 * layout.
 */
export function withOwner(
  owner: string | undefined,
  children: m.Children,
  feature?: FeatureName,
): m.Vnode {
  return m(
    '',
    {
      style: {display: 'contents'},
      [OWNER_ATTRIBUTE]: owner,
      [FEATURE_ATTRIBUTE]: owner ? feature : undefined,
    },
    children,
  );
}
