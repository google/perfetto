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

// Shared smaps category taxonomy: the SQL path → category and file-bucket
// classifiers, display metadata (labels / colors), and the detail-tree path
// classifier. Used by the composition-over-time chart, the memory map, and the
// Memory Mappings detail tree.

import {sqliteString} from '../../../../base/string_utils';

// Top-level group in the Memory Mappings detail tree.
export type SmapsGroup = 'anon' | 'file' | 'gfx';

// Matches unversioned or strictly numeric-versioned .so names so paths such as
// "libfoo.so.1.json" or "lib.so.1." are not classified as shared libraries.
// Shared with SMAPS_FILE_BUCKET_CASE_SQL (matched against lower(s.path)).
const SO_RE = /\.so(\.[0-9]+)*$/i;

// Matches resolved archive mappings ("<archive>!/<entry>") for the container
// extensions emitted by SmapsConfig.archive_resolution. Checked before broad
// "dmabuf" and "dalvik" rules so archive entries like
// "base.apk!/libdmabufheap.so" or "base.apk!/assets/dalvik/foo" stay
// file-backed.
const ARCHIVE_ENTRY_RE = /^\/.*\.(apk|zip|jar|apex)!\//i;

// Path → category classification. Keys match SMAPS_CATEGORIES. Expects the
// profiler_smaps row to be aliased `s` in the query.
export const SMAPS_CATEGORY_CASE_SQL = `
  CASE
    WHEN lower(s.path) GLOB '/*.apk!/*'
      OR lower(s.path) GLOB '/*.zip!/*'
      OR lower(s.path) GLOB '/*.jar!/*'
      OR lower(s.path) GLOB '/*.apex!/*'
      THEN 'file'
    WHEN s.path GLOB '*dalvik*' OR s.path GLOB '/dev/ashmem/dalvik*'
      THEN 'java'
    WHEN s.path GLOB '[anon:scudo*' OR s.path GLOB '[anon:libc_malloc*'
      OR s.path GLOB '[anon:jemalloc*' OR s.path GLOB '[anon:GWP-ASan*'
      OR s.path = '[heap]'
      THEN 'native'
    WHEN s.path = '[stack]' OR s.path GLOB '[anon:stack*'
      THEN 'stack'
    WHEN s.path GLOB '/dev/kgsl*' OR s.path GLOB '/dev/mali*'
      OR s.path GLOB '/dev/dri*' OR s.path GLOB '*dmabuf*'
      THEN 'graphics'
    WHEN s.path GLOB '/*'
      THEN 'file'
    ELSE 'other'
  END
`;

// File-backed mapping → bucket classification, for breaking the File-backed
// block down by path. Keys match FILE_BUCKETS. Expects the profiler_smaps row
// to be aliased `s`.
//
// Bucket precedence: .so > Java entry (.jar/.oat/.odex/.vdex/.art/.dex) >
// Resources entry (.apk/.arsc/.ttf/.otf/.dat) > container fallbacks
// (.jar!/* -> java_code, .apk!/* -> resources) > other_file. Keep in sync with
// classifyFileSub() below (for example, .jar!/resources.arsc lands in
// resources, while .jar!/[zip_cd] falls back to java_code).
export const SMAPS_FILE_BUCKET_CASE_SQL = `
  CASE
    WHEN lower(s.path) REGEXP ${sqliteString(SO_RE.source)} THEN 'so'
    WHEN lower(s.path) GLOB '*.jar'
      OR lower(s.path) GLOB '*.oat' OR lower(s.path) GLOB '*.odex'
      OR lower(s.path) GLOB '*.vdex' OR lower(s.path) GLOB '*.art'
      OR lower(s.path) GLOB '*.dex' THEN 'java_code'
    WHEN lower(s.path) GLOB '*.apk'
      OR lower(s.path) GLOB '*.arsc' OR lower(s.path) GLOB '*.ttf'
      OR lower(s.path) GLOB '*.otf' OR lower(s.path) GLOB '*.dat'
      THEN 'resources'
    WHEN lower(s.path) GLOB '*.jar!/*' THEN 'java_code'
    WHEN lower(s.path) GLOB '*.apk!/*' THEN 'resources'
    ELSE 'other_file'
  END
`;

// Display metadata for the smaps categories, in stack/legend order. The keys
// match the `category` values produced by SMAPS_CATEGORY_CASE_SQL.
export const SMAPS_CATEGORIES = [
  {key: 'native', label: 'Native', color: '#4285f4'},
  {key: 'java', label: 'Java', color: '#f4b400'},
  {key: 'file', label: 'File-backed', color: '#34a853'},
  {key: 'graphics', label: 'Graphics', color: '#a142f4'},
  {key: 'stack', label: 'Thread stacks', color: '#26c6da'},
  {key: 'other', label: 'Other', color: '#9aa0a6'},
];

export const MEMMAP_GREY = '#9aa0a6';

// Color for a smaps category key, falling back to grey for unknown keys.
export function smapsCategoryColor(key: string): string {
  return SMAPS_CATEGORIES.find((c) => c.key === key)?.color ?? MEMMAP_GREY;
}

// Mirrors SMAPS_FILE_BUCKET_CASE_SQL precedence (entry extensions before
// container fallbacks), using 'so_libs' for the detail-tree key and retaining
// the detail-tree '/fonts/' prefix check.
function classifyFileSub(path: string): string {
  if (SO_RE.test(path)) return 'so_libs';
  if (/\.(jar|dex|oat|odex|vdex|art)$/i.test(path)) {
    return 'java_code';
  }
  if (/\.(apk|arsc|ttf|otf|dat)$/i.test(path) || path.startsWith('/fonts/')) {
    return 'resources';
  }
  if (/\.jar!\//i.test(path)) return 'java_code';
  if (/\.apk!\//i.test(path)) return 'resources';
  return 'other_file';
}

// Classifies one smaps path into a (group, sub) of SMAPS_TREE. Order matters:
// resolved archive paths before broad 'dmabuf' matching, graphics devices
// before the generic file-backed '/' check, and dalvik heap spaces before the
// generic dalvik bucket.
export function classifyMapping(path: string): {
  group: SmapsGroup;
  sub: string;
} {
  if (ARCHIVE_ENTRY_RE.test(path)) {
    return {group: 'file', sub: classifyFileSub(path)};
  }
  if (/dmabuf|^\/dev\/ashmem/.test(path)) {
    return {group: 'gfx', sub: 'ashmem'};
  }
  if (/^\/dev\/(kgsl|mali|dri)/.test(path)) {
    return {group: 'gfx', sub: 'gpu'};
  }
  if (path.startsWith('/')) {
    return {group: 'file', sub: classifyFileSub(path)};
  }
  if (
    /^\[anon:dalvik-(main|large object|zygote|non moving|free list)/.test(path)
  ) {
    return {group: 'anon', sub: 'java_heap'};
  }
  if (/dalvik|\.art\]$/.test(path)) return {group: 'anon', sub: 'java_other'};
  if (/^\[stack\]|^\[anon:stack/.test(path)) {
    return {group: 'anon', sub: 'stacks'};
  }
  if (
    /^\[anon:(scudo|libc_malloc|jemalloc|GWP-ASan|partition_alloc|\.bss)/.test(
      path,
    ) ||
    path === '[heap]'
  ) {
    return {group: 'anon', sub: 'native_heap'};
  }
  return {group: 'anon', sub: 'other_anon'};
}
