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

import './side_panel.scss';
import m from 'mithril';
import type {SidePanelManagerImpl} from '../core/side_panel_manager';
import {SplitPanel} from '../widgets/split_panel';
import {Tabs, type TabsTab} from '../widgets/tabs';
import {OWNER_ATTRIBUTE, withOwner} from '../base/owner_attribute';
import {CORE_OWNER, getOwner} from '../core/ownership';

const MIN_WIDTH_PX = 200;

interface SidePanelContainerAttrs {
  readonly sidePanelMgr: SidePanelManagerImpl;
  readonly pageContent: m.Children;
}

export function SidePanelContainer(): m.Component<SidePanelContainerAttrs> {
  return {
    view(vnode) {
      const {sidePanelMgr, pageContent} = vnode.attrs;
      const openTabs = sidePanelMgr.registeredTabs;
      const hasOpenTabs = openTabs.length > 0 && sidePanelMgr.visible;

      if (!hasOpenTabs) {
        return pageContent;
      }

      const tabs: TabsTab[] = [];
      for (const panel of openTabs) {
        // Label the title and content the plugin provides with its owner.
        const owner = getOwner(panel);
        tabs.push({
          key: panel.uri,
          title: withOwner(owner, panel.title, panel.feature),
          content: withOwner(owner, panel.render(), panel.feature),
          closeButton: false,
          leftIcon: panel.icon,
        });
      }

      const sidePanel = m(
        '.pf-side-panel',
        {[OWNER_ATTRIBUTE]: CORE_OWNER},
        m(Tabs, {
          tabs,
          activeTabKey: sidePanelMgr.currentTabUri,
          className: 'pf-side-panel__tabs',
          onTabChange: (key) => sidePanelMgr.showTab(key),
        }),
      );

      return m(SplitPanel, {
        direction: 'horizontal',
        controlledPanel: 'second',
        split: {pixels: sidePanelMgr.widthPx},
        minSize: MIN_WIDTH_PX,
        firstPanel: pageContent,
        secondPanel: sidePanel,
        onResize: (size: number) => {
          sidePanelMgr.widthPx = size;
        },
      });
    },
  };
}
