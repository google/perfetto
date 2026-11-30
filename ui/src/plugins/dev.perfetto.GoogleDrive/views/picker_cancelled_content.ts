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
import {Icons} from '../../../base/semantic_icons';
import {Anchor} from '../../../widgets/anchor';
import {renderSearchableBugLink} from '../dialogs';
import {gdriveViewLink} from '../google/drive_client';

export interface PickerCancelledContentAttrs {
  readonly fileId: string;
  readonly resourceKey?: string;
  readonly googlerOnlyFeatures?: boolean;
}

// Body of the "Didn't see the file in the picker?" (GoogleDrivePickerCancelled)
// dialog shown when the user cancels the Google Drive file picker.
export const PickerCancelledContent: m.Component<PickerCancelledContentAttrs> =
  {
    view({attrs}) {
      return [
        m(
          'p',
          "You won't see anything in the picker if you don't have access to the file at all, or if it was shared as link-only and you haven't opened it before.",
        ),
        m('p', [
          'Try ',
          m(
            Anchor,
            {
              href: gdriveViewLink(attrs.fileId, attrs.resourceKey),
              target: '_blank',
              rel: 'noopener',
              icon: Icons.ExternalLink,
            },
            'opening this file in Google Drive',
          ),
          ' first, then click Try Again.',
        ]),
        renderSearchableBugLink(attrs.googlerOnlyFeatures),
      ];
    },
  };
