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
import {DetailsShell} from '../../../../widgets/details_shell';

interface OverviewViewAttrs {
  readonly callout?: m.Children;
}
export function OverviewView(): m.Component<OverviewViewAttrs> {
  return {
    view(vnode) {
      const {callout} = vnode.attrs;
      return m(
        DetailsShell,
        {
          title: 'Overview',
          fillHeight: true,
          className: 'pf-hde-tab--padded',
        },
        [
          callout !== undefined &&
            callout !== null &&
            callout !== false &&
            m('.pf-hde-mb-4', callout),
        ],
      );
    },
  };
}
