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
import type {App} from '../../../public/app';
import {
  alertConnectFailed,
  alertDownloadFailed,
  alertPickerFailed,
  renderSearchableBugLink,
} from '../dialogs';
import type {
  DriveClient,
  GDriveOpenFileRequest,
  PickerResult,
} from '../google/drive_client';
import {gdriveViewLink, parseGDriveStateParam} from '../google/drive_client';
import type {GoogleOAuthClient} from '../google/oauth_client';
import {Anchor} from '../../../widgets/anchor';
import {Callout} from '../../../widgets/callout';
import {Intent} from '../../../widgets/common';
import {promptModal} from '../../../widgets/modal';
import type {Setting} from '../../../public/settings';
import {Checkbox} from '../../../widgets/checkbox';
import {gdriveTraceArgs} from '../trace_args';
import {makeGDriveTraceFileGetter} from './trace_file_getter';

const DRIVE_FILE_SCOPE = 'https://www.googleapis.com/auth/drive.file';

// Opens the file named by Google Drive's "Open with" deep link, given the value
// of its `state` parameter. This is the whole flow, start to finish: each step
// either moves on to the next or tells the user why it could not.
export async function openFileFromDeeplink(
  app: App,
  oauth: GoogleOAuthClient,
  drive: DriveClient,
  state: string,
  hideAuthDialogSetting: Setting<boolean>,
) {
  // Parse the incoming state parameter from the "Open with" deep link.
  const parsed = parseGDriveStateParam(state);
  if (!parsed.ok) {
    // Failed to parse state parameter; ignore.
    return;
  }

  await openFileById(app, oauth, drive, parsed.value, hideAuthDialogSetting, {
    onAuthenticated: removeStateParamFromUrl,
  });
}

// Opens a specific Google Drive file given its file ID and optional resource
// key. Authorizes access via the Drive picker if the app does not yet have
// permission to read the file.
export async function openFileById(
  app: App,
  oauth: GoogleOAuthClient,
  drive: DriveClient,
  file: GDriveOpenFileRequest,
  hideAuthDialogSetting: Setting<boolean>,
  opts?: {onAuthenticated?: () => void},
) {
  const {fileId, resourceKey} = file;

  // Authenticate with the oauth client and obtain an access token. Nothing was
  // clicked to get here, so the browser may block Google's popup. If it does,
  // ask the user to click a button and try again from that click.
  let auth = await oauth.authenticate([DRIVE_FILE_SCOPE]);
  if (!auth.ok && auth.error.type === 'popup_blocked') {
    const choice = await connectGoogleDrivePrompt();
    if (choice !== 'connect') return;

    // Try again. This runs shortly after the click, not inside it: see
    // promptModal() for why the popup is still allowed.
    auth = await oauth.authenticate([DRIVE_FILE_SCOPE]);
  }

  if (!auth.ok) {
    await alertConnectFailed(auth.error);
    return;
  }
  const oauthToken = auth.value;

  opts?.onAuthenticated?.();

  // Attempt to open the file and look up its name in parallel.
  const [fileMetaResult, initialDownloadResult] = await Promise.all([
    drive.getMeta(oauthToken, fileId, resourceKey),
    drive.openFile(oauthToken, fileId, resourceKey),
  ]);

  let fileName = fileMetaResult.ok ? fileMetaResult.value.name : undefined;
  // Remember the file's resource key, for links to it. The deep link carries
  // it when Drive's "Open with" made it; otherwise Drive reports it.
  let knownResourceKey =
    resourceKey ??
    (fileMetaResult.ok ? fileMetaResult.value.resourceKey : undefined);
  let fileDownloadResult = initialDownloadResult;

  // If access is blocked, attempt to open it via the picker instead. The app
  // can only read files the user has opened or picked with it, so picking the
  // file is what authorizes it.
  if (
    !fileDownloadResult.ok &&
    fileDownloadResult.error.type === 'access_denied'
  ) {
    // Explain to the user that the file needs authorization to be accessed and
    // that they are about to see a file picker.
    const choice = await authAccessToFilePrompt(
      hideAuthDialogSetting,
      app.policy.googlerOnlyFeatures,
    );
    if (choice !== 'authorize') return;

    // Show the file picker containing just the file that we are trying to
    // access. All the user needs to do is click on this file to authorize it.
    // If the user cancels (e.g. because the picker was empty for a link-only
    // file they haven't opened in Drive yet), explain what happened with a
    // direct link to open the file in Google Drive and an option to retry.
    let picked: PickerResult;
    while (true) {
      picked = await drive.requestFileAccess(oauthToken, fileId);
      if (picked.ok) break;
      if (picked.error.type !== 'cancelled') {
        await alertPickerFailed(picked.error);
        return;
      }
      const retryChoice = await fileNotShownInPickerPrompt(
        fileId,
        knownResourceKey,
        app.policy.googlerOnlyFeatures,
      );
      if (retryChoice !== 'retry') return;
    }

    // The picker reports the name of the file just authorized, which saves
    // looking it up.
    fileName = picked.value.name;
    knownResourceKey ??= picked.value.resourceKey;

    // Try opening the file again.
    fileDownloadResult = await drive.openFile(oauthToken, fileId, resourceKey);
  }

  if (!fileDownloadResult.ok) {
    await alertDownloadFailed(fileDownloadResult.error, fileName);
    return;
  }

  fileName ??= 'Google Drive file';

  app.openTraceFromStream(fileDownloadResult.value, {
    title: fileName,
    // Lets onTraceLoad() know which Drive file this trace is.
    pluginArgs: gdriveTraceArgs(fileId, knownResourceKey),
    getTraceFile: makeGDriveTraceFileGetter(
      oauth,
      drive,
      fileId,
      knownResourceKey,
    ),
  });
}

// Removes the "Open with" deep link's 'state' query param from the address
// bar.
function removeStateParamFromUrl(): void {
  const url = new URL(window.location.href);
  url.searchParams.delete('state');
  history.replaceState(null, '', url.toString());
}

async function connectGoogleDrivePrompt() {
  return await promptModal({
    key: 'GoogleDriveConnect',
    title: 'Connect to Google Drive',
    content: [
      m(
        'p',
        'Perfetto needs to connect to your Google account to open this trace.',
      ),
      m(
        'p',
        'To skip this step in future, allow pop-ups for this site in your browser settings.',
      ),
    ],
    buttons: [
      {text: 'Connect', value: 'connect', primary: true},
      {text: 'Cancel', value: 'cancel'},
    ],
  });
}

async function authAccessToFilePrompt(
  hideAuthDialogSetting: Setting<boolean>,
  googlerOnlyFeatures?: boolean,
) {
  if (hideAuthDialogSetting.get()) {
    return 'authorize';
  }
  return await promptModal({
    key: 'GoogleDriveAuthNeeded',
    title: 'Authorize access to file',
    content: () => [
      m(
        'p',
        'The first time you open a Google Drive file in Perfetto, you need to authorize access to it via the Google Drive picker. Click Authorize File Access to open the picker.',
      ),
      m(
        Callout,
        {
          icon: Icons.Warning,
          intent: Intent.Warning,
          className: 'pf-gdrive-auth-disclaimer',
        },
        [
          "If you don't see the file in the picker, you may not have searchable access to it (for example, if it was shared as link-only). Cancel the picker for a direct link to open it in Google Drive first.",
          renderSearchableBugLink(googlerOnlyFeatures),
        ],
      ),
      m(Checkbox, {
        label:
          "Don't show this again (go straight to the file picker in future)",
        checked: hideAuthDialogSetting.get(),
        onchange: () => hideAuthDialogSetting.set(!hideAuthDialogSetting.get()),
      }),
    ],
    buttons: [
      {text: 'Authorize File Access', value: 'authorize', primary: true},
      {text: 'Cancel', value: 'cancel'},
    ],
  });
}

async function fileNotShownInPickerPrompt(
  fileId: string,
  resourceKey?: string,
  googlerOnlyFeatures?: boolean,
) {
  return await promptModal({
    key: 'GoogleDrivePickerCancelled',
    title: "Didn't see the file in the picker?",
    content: [
      m(
        'p',
        'Google Drive hides link-shared files from the picker until you have opened them at least once (or if you do not yet have access to the file).',
      ),
      m('p', [
        'Try ',
        m(
          Anchor,
          {
            href: gdriveViewLink(fileId, resourceKey),
            target: '_blank',
            rel: 'noopener',
            icon: Icons.ExternalLink,
          },
          'opening this file in Google Drive',
        ),
        ' first, then click Try Again.',
      ]),
      renderSearchableBugLink(googlerOnlyFeatures),
    ],
    buttons: [
      {text: 'Try Again', value: 'retry', primary: true},
      {text: 'Cancel', value: 'cancel'},
    ],
  });
}
