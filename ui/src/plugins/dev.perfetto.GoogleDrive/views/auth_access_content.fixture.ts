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

// Component harness fixtures for AuthAccessContent, the content of the
// "Authorize access to file" (GoogleDriveAuthNeeded) dialog. Only bundled into
// the component harness (ui/build --enable-component-harness), never shipped.

import m from 'mithril';
import {
  type FixtureArgs,
  type FixtureModule,
  record,
} from '../../../component_harness/registry';
import {AuthAccessContent} from './auth_access_content';

export default {
  // Default state for external users (without the Googler-only bug link).
  default: (args) => authAccessContent(args, false),

  // With the Googler-only OnePick bug link shown in the warning callout.
  googler: (args) => authAccessContent(args, true),
} satisfies FixtureModule;

function authAccessContent(
  args: FixtureArgs,
  googlerOnlyFeatures: boolean,
): m.Component {
  const fileId = args.fileId ?? 'file_123';
  const resourceKey = args.resourceKey ?? '0-key_9';
  let dontShowAgain = args.dontShowAgain === 'true';
  return {
    view: () =>
      m(
        'div',
        {style: {maxWidth: '480px'}},
        m(AuthAccessContent, {
          fileId,
          resourceKey,
          dontShowAgain,
          onDontShowAgainChange: (checked) => {
            dontShowAgain = checked;
            record({dontShowAgain: checked});
          },
          googlerOnlyFeatures,
        }),
      ),
  };
}
