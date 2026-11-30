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
import {Callout} from '../../../widgets/callout';
import {Checkbox} from '../../../widgets/checkbox';
import {Intent} from '../../../widgets/common';
import {renderSearchableBugLink} from '../dialogs';
import {gdriveViewLink} from '../google/drive_client';
import './auth_access_content.scss';

export interface AuthAccessContentAttrs {
  readonly fileId: string;
  readonly resourceKey?: string;
  readonly dontShowAgain: boolean;
  readonly onDontShowAgainChange: (checked: boolean) => void;
  readonly googlerOnlyFeatures?: boolean;
}

// Body of the "Authorize access to file" (GoogleDriveAuthNeeded) dialog shown
// before opening the Google Drive file picker.
export const AuthAccessContent: m.Component<AuthAccessContentAttrs> = {
  view({attrs}) {
    return [
      m(
        'p',
        'The first time you open a Google Drive file in Perfetto, you need to authorize access to it via the Google Drive picker. Click Authorize File Access to open the picker.',
      ),
      m(
        Callout,
        {
          icon: Icons.Info,
          intent: Intent.None,
          className: 'pf-gdrive-auth-disclaimer',
        },
        [
          "You may not see anything in the picker if you don't have access to the file at all, or if it was shared as link-only and you haven't opened it before. Try ",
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
          ' first, then authorize access.',
          renderSearchableBugLink(
            attrs.googlerOnlyFeatures,
            'pf-gdrive-auth-disclaimer__bug-text',
          ),
        ],
      ),
      m(Checkbox, {
        label:
          "Don't show this again (go straight to the file picker in future)",
        checked: attrs.dontShowAgain,
        onchange: () => attrs.onDontShowAgainChange(!attrs.dontShowAgain),
      }),
    ];
  },
};
