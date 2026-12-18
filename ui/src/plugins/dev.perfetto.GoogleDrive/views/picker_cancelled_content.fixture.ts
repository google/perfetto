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

// Component harness fixtures for PickerCancelledContent, the content of the
// "Didn't see the file in the picker?" (GoogleDrivePickerCancelled) dialog.
// Only bundled into the component harness (ui/build --enable-component-harness),
// never shipped.

import m from 'mithril';
import type {
  FixtureArgs,
  FixtureModule,
} from '../../../component_harness/registry';
import {PickerCancelledContent} from './picker_cancelled_content';

export default {
  // Default state for external users (without the Googler-only bug link).
  default: (args) => pickerCancelledContent(args, false),

  // With the Googler-only OnePick bug link shown below the Drive link.
  googler: (args) => pickerCancelledContent(args, true),
} satisfies FixtureModule;

function pickerCancelledContent(
  args: FixtureArgs,
  googlerOnlyFeatures: boolean,
): m.Component {
  const fileId = args.fileId ?? 'file_123';
  const resourceKey = args.resourceKey ?? '0-key_9';
  return {
    view: () =>
      m(
        'div',
        {style: {maxWidth: '480px'}},
        m(PickerCancelledContent, {
          fileId,
          resourceKey,
          googlerOnlyFeatures,
        }),
      ),
  };
}
