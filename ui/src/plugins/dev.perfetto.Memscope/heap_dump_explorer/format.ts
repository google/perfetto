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

import {formatBytesIec} from '../../../base/bytes_format';

export function fmtSize(n: number): string {
  return formatBytesIec(n);
}

export function fmtHex(id: number): string {
  return '0x' + id.toString(16).padStart(8, '0');
}

// Formats a signed 64-bit decimal hash string (e.g. from SQLite INT64) as an
// unsigned 16-digit lowercase hex string ("0x...").
export function fmtHashHex(raw: string): string {
  try {
    const u64 = BigInt.asUintN(64, BigInt(raw));
    return '0x' + u64.toString(16).padStart(16, '0');
  } catch {
    return raw;
  }
}
