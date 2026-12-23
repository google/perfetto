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

// The tree of steps. It is deliberately narrow: it only offers the ways down
// that usually end at code to fix.
//
//   overview
//   ├─ native ─ function ─ stack
//   │     └────────┴─ bitmaps        (pixels belong to Java objects)
//   ├─ java ─┬─ class ─ object ─ object…
//   │        ├─ bitmaps ─ class
//   │        └─ garbage
//   └─ maps                          (files, graphics, stacks, other)

import {fmtHex} from '../../dev.perfetto.Memscope/heap_dump_explorer/format';
import type {Card, Scope} from '../card';
import type {MemoryData} from '../memory_data';
import {classLabel, functionLabel} from '../names';
import type {Step} from '../trail';
import {
  bitmapsCard,
  classCard,
  garbageCard,
  javaCard,
  objectCard,
} from './java';
import {mapsCard} from './mappings';
import {functionCard, nativeCard, stackCard} from './native';
import {overviewCard, regionLabel} from './overview';

// Loads the card for a step, or the overview if there is none.
export function loadCard(
  data: MemoryData,
  scope: Scope,
  step: Step | undefined,
): Promise<Card> {
  const arg = step?.arg ?? '';
  switch (step?.kind) {
    case undefined:
      return overviewCard(data, scope);
    case 'native':
      return nativeCard(data, scope);
    case 'function':
      return functionCard(data, scope, arg);
    case 'stack':
      return stackCard(data, scope, Number(arg));
    case 'java':
      return javaCard(data, scope);
    case 'class':
      return classCard(data, scope, arg);
    case 'object':
      return objectCard(data, scope, Number(arg));
    case 'garbage':
      return garbageCard(data, scope);
    case 'bitmaps':
      return bitmapsCard(data, scope);
    case 'maps':
      return mapsCard(data, scope, arg);
  }
}

// What to call a step, which has to work before its card is loaded.
export function stepLabel(step: Step | undefined): string {
  const arg = step?.arg ?? '';
  switch (step?.kind) {
    case undefined:
      return 'Overview';
    case 'native':
    case 'java':
      return regionLabel(step.kind);
    case 'function':
      return functionLabel(arg);
    case 'stack':
      return 'Call stack';
    case 'class':
      return classLabel(arg);
    case 'object':
      return `Object ${fmtHex(Number(arg))}`;
    case 'garbage':
      return 'Garbage';
    case 'bitmaps':
      return 'Bitmaps';
    case 'maps':
      return arg === 'java' ? 'Java memory maps' : regionLabel(arg);
  }
}

// The full name of something that is called `label`, which can be shortened.
export function fullName(step: Step | undefined, label: string): string {
  return step?.kind === 'class' || step?.kind === 'function'
    ? (step.arg ?? label)
    : label;
}
