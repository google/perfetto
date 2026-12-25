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
import {defer} from '../base/deferred';
import {showModal} from '../widgets/modal';

export function parseRefreshedUrl(data: unknown): string | undefined {
  if (typeof data !== 'object' || data === null) return undefined;
  const obj =
    'perfetto' in data &&
    typeof (data as {perfetto?: unknown}).perfetto === 'object' &&
    (data as {perfetto?: unknown}).perfetto !== null
      ? (data as {perfetto: Record<string, unknown>}).perfetto
      : (data as Record<string, unknown>);
  const url = obj.remoteUrl;
  return typeof url === 'string' &&
    (url.startsWith('https://') || url.startsWith('http://'))
    ? url
    : undefined;
}

// Reactively refreshes an expired signed remote trace URL:
//  1. Tries a silent credentialed fetch(refreshUrl) (succeeds invisibly on
//     same-site deployments or whenever cookies are permitted).
//  2. Falls back to a 1-click self-closing first-party popup to |refreshUrl|
//     so the user's SSO cookie mints a fresh signed URL without needing the
//     original dashboard tab to remain open.
export async function refreshRemoteTraceUrl(
  refreshUrl: string,
): Promise<string | undefined> {
  try {
    const resp = await fetch(refreshUrl, {credentials: 'include'});
    if (resp.ok) {
      const url = parseRefreshedUrl(await resp.json());
      if (url !== undefined) return url;
    }
  } catch {
    // Fall through to popup prompt.
  }
  return promptAndRefreshViaPopup(refreshUrl);
}

function promptAndRefreshViaPopup(
  refreshUrl: string,
): Promise<string | undefined> {
  let parsedUrl: URL;
  try {
    parsedUrl = new URL(refreshUrl);
  } catch {
    return Promise.resolve(undefined);
  }

  const result = defer<string | undefined>();
  let settled = false;
  const settle = (url: string | undefined) => {
    if (settled) return;
    settled = true;
    result.resolve(url);
  };

  showModal({
    title: 'Trace session expired',
    content: m(
      'div',
      m(
        'p',
        `Your access token for this remote trace has expired. Click Reconnect to refresh access via ${parsedUrl.host}.`,
      ),
    ),
    buttons: [
      {text: 'Cancel', primary: false, action: () => settle(undefined)},
      {
        text: 'Reconnect',
        primary: true,
        action: () => {
          const popup = window.open(
            refreshUrl,
            'perfetto_trace_reconnect',
            'width=500,height=600',
          );
          if (!popup) {
            settle(undefined);
            return;
          }
          const onMsg = (ev: MessageEvent) => {
            if (ev.origin !== parsedUrl.origin) return;
            const url = parseRefreshedUrl(ev.data);
            if (url === undefined) return;
            window.removeEventListener('message', onMsg);
            clearInterval(pollClosed);
            try {
              popup.close();
            } catch {
              // Ignore cross-origin close restrictions.
            }
            settle(url);
          };
          window.addEventListener('message', onMsg);
          const pollClosed = setInterval(() => {
            if (popup.closed) {
              clearInterval(pollClosed);
              window.removeEventListener('message', onMsg);
              settle(undefined);
            }
          }, 500);
        },
      },
    ],
    onClose: () => settle(undefined),
  });

  return result;
}
