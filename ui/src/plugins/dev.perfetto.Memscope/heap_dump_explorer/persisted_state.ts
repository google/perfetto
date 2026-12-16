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

import {z} from 'zod';
import {TREE_EXPLORER_STATE_SCHEMA} from '../../../widgets/tree_explorer';

// Schema for the slice of Heap Dump Explorer state that cannot live in the URL
// and survives in a shared permalink. Navigation (process, dump ts, active
// view, dynamic object/flamegraph-objects targets) lives in the `/memory/...`
// URL instead.
export const HDE_STATE_SCHEMA = z
  .object({
    // Filter / pivot / view state of the main Flamegraph tab.
    flamegraphPanelState: TREE_EXPLORER_STATE_SCHEMA.optional(),
    // Filter / pivot / view state of the Callstack tab.
    callstackPanelState: TREE_EXPLORER_STATE_SCHEMA.optional(),
  })
  .readonly();

export type HdeState = z.infer<typeof HDE_STATE_SCHEMA>;

export const DEFAULT_HDE_STATE: HdeState = {};
