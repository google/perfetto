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
import {FEATURE_ATTRIBUTE, type FeatureName} from '../base/feature_name';

export interface FeatureAreaAttrs {
  // Compile-time fixed feature name created with `featureName()`. Full path
  // within the plugin, e.g. `featureName('estimates_tab/cpu_chart')`.
  readonly name: FeatureName;
}

/**
 * Labels a subtree of a plugin's UI with a sub-feature name for usage
 * attribution. Renders a `display: contents` wrapper carrying `data-feature`,
 * so it adds a label without affecting layout.
 */
export class FeatureArea implements m.ClassComponent<FeatureAreaAttrs> {
  view({attrs, children}: m.CVnode<FeatureAreaAttrs>) {
    return m(
      '',
      {style: {display: 'contents'}, [FEATURE_ATTRIBUTE]: attrs.name},
      children,
    );
  }
}
