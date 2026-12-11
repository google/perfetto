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

// Whether the browser lets this page access servers on this computer.
export async function getLoopbackPermission(): Promise<
  PermissionState | 'unsupported'
> {
  // Never query the legacy 'local-network-access' name: in older Chrome
  // versions it crashes the renderer, which try/catch cannot prevent.
  try {
    const status = await navigator.permissions.query({
      name: 'loopback-network' as PermissionName,
    });
    return status.state;
  } catch {
    return 'unsupported';
  }
}
