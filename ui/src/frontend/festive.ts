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
import {assertUnreachable} from '../base/assert';
import {featureFlags} from '../core/feature_flags';
import {OverrideState} from '../public/feature_flag';

// Active from December 1 through January 2 (inclusive) in the user's local
// calendar.
export function isFestiveSeason(now: Date = new Date()): boolean {
  const month = now.getMonth();
  const day = now.getDate();
  return month === 11 || (month === 0 && day <= 2);
}

export const FESTIVE_MODE_FLAG = featureFlags.register({
  id: 'dev.perfetto.FestiveMode',
  name: 'Festive UI theme',
  description:
    'Enables seasonal festive accents (logo hat, favicon, and loading bar). ' +
    'When set to Default, automatically activates from December 1 to January 2.',
  defaultValue: isFestiveSeason(),
});

// Returns whether festive UI accents should be rendered.
//
// When the feature flag is overridden to Enabled or Disabled, that override
// always wins. Otherwise (Default), festive mode activates automatically during
// Dec 1 - Jan 2, except in automated testing mode (?testing=1) so screenshot
// tests remain deterministic year-round.
export function isFestiveModeEnabled(
  testingMode: boolean,
  now: Date = new Date(),
): boolean {
  const state = FESTIVE_MODE_FLAG.overriddenState();
  switch (state) {
    case OverrideState.TRUE:
      return true;
    case OverrideState.FALSE:
      return false;
    case OverrideState.DEFAULT:
      return !testingMode && isFestiveSeason(now);
    default:
      assertUnreachable(state);
  }
}

export function renderFestiveBrandHat(): m.Children {
  return m(
    'svg.pf-sidebar__festive-hat',
    {
      'viewBox': '0 0 36 26',
      'fill': 'none',
      'aria-hidden': 'true',
    },
    m('path', {
      d: 'M5 19 C7 7, 19 2, 29 9 C24 9.5, 19 13, 18.5 19 Z',
      fill: '#D93025',
    }),
    m('path', {
      'd': 'M9 17 C11 9, 19 5.5, 25 8.5',
      'stroke': '#F28B82',
      'stroke-width': '1.2',
      'stroke-linecap': 'round',
      'opacity': '0.55',
    }),
    m('rect', {
      x: '3.5',
      y: '17.2',
      width: '17',
      height: '4.4',
      rx: '2.2',
      fill: '#F8F9FA',
    }),
    m('circle', {
      cx: '30',
      cy: '9.8',
      r: '3',
      fill: '#FFFFFF',
    }),
  );
}
