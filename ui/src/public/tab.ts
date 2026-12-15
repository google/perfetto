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

import type m from 'mithril';
import type {FeatureName} from '../base/feature_name';
import type {DrawerPanelVisibility} from '../widgets/drawer_panel';

export interface TabManager {
  registerTab(tab: TabDescriptor): void;
  showTab(uri: string): void;
  hideTab(uri: string): void;
  addDefaultTab(uri: string): void;
  readonly currentTabUri: string;
  readonly openTabsUri: ReadonlyArray<string>;
  readonly tabs: ReadonlyArray<TabDescriptor>;
  readonly tabPanelVisibility: DrawerPanelVisibility;
  setTabPanelVisibility(visibility: DrawerPanelVisibility): void;
  toggleTabPanelVisibility(): void;
}

export interface Tab {
  render(): m.Children;
  getTitle(): string;
}

export interface TabDescriptor {
  uri: string; // TODO(stevegolton): Maybe optional for ephemeral tabs.
  content: Tab;
  isEphemeral?: boolean; // Defaults false
  // Optional sub-feature name for usage attribution, created with featureName().
  readonly feature?: FeatureName;
  onHide?(): void;
  onShow?(): void;
}
