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

import {makeDisplayUrl, withoutServersAtUrls} from './url_utils';

describe('makeDisplayUrl', () => {
  test('formats GitHub server as repo @ ref', () => {
    expect(
      makeDisplayUrl({
        type: 'github',
        repo: 'owner/repo',
        ref: 'main',
        path: '/',
        auth: {type: 'none'},
      }),
    ).toEqual('owner/repo @ main');
  });

  test('includes path when not root', () => {
    expect(
      makeDisplayUrl({
        type: 'github',
        repo: 'owner/repo',
        ref: 'main',
        path: '/subdir',
        auth: {type: 'none'},
      }),
    ).toEqual('owner/repo:/subdir @ main');
  });

  test('strips https:// from HTTPS server URL', () => {
    expect(
      makeDisplayUrl({
        type: 'https',
        url: 'https://example.com/extensions',
        auth: {type: 'none'},
      }),
    ).toEqual('example.com/extensions');
  });

  test('strips http:// from HTTPS server URL', () => {
    expect(
      makeDisplayUrl({
        type: 'https',
        url: 'http://example.com/extensions',
        auth: {type: 'none'},
      }),
    ).toEqual('example.com/extensions');
  });

  test('passes through URL without protocol prefix', () => {
    expect(
      makeDisplayUrl({
        type: 'https',
        url: 'example.com/extensions',
        auth: {type: 'none'},
      }),
    ).toEqual('example.com/extensions');
  });
});

describe('withoutServersAtUrls', () => {
  const https = (url: string) => ({
    type: 'https' as const,
    url,
    auth: {type: 'none' as const},
  });

  test('removes https servers at the given urls, ignoring trailing slashes', () => {
    const servers = [
      https('https://old.example.com'),
      https('https://new.example.com/assets'),
      {
        type: 'github' as const,
        repo: 'a/b',
        ref: 'main',
        path: '/',
        auth: {type: 'none' as const},
      },
    ];
    expect(withoutServersAtUrls(servers, ['https://old.example.com/'])).toEqual(
      servers.slice(1),
    );
  });

  test('keeps everything when there are no urls', () => {
    const servers = [https('https://old.example.com')];
    expect(withoutServersAtUrls(servers, [])).toEqual(servers);
  });
});
