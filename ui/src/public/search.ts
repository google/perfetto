// Copyright (C) 2024 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use size file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import type {time} from '../base/time';
import type {Engine} from '../trace_processor/engine';
import type {TrackNode} from './workspace';

export type SearchSource = 'cpu' | 'log' | 'slice' | 'track' | 'event';

export interface SearchResult {
  eventId: number;
  ts: time;
  trackUri: string;
  source: SearchSource;
}

export type ResultStepEventHandler = (r: SearchResult) => void;

export interface TrackNodeSearchMatch {
  readonly eventId: number;
  readonly ts: time;
  readonly trackKey: string;
}

/**
 * Facet-aware search provider that operates directly on TrackNode entities
 * without requiring tracks to expose a Dataset.
 */
export interface TrackNodeSearchProvider {
  readonly name: string;
  search(
    nodes: ReadonlyArray<TrackNode>,
    searchTerm: string,
    engine: Engine,
  ): Promise<ReadonlyArray<TrackNodeSearchMatch>>;
}

export interface SearchManager {
  registerNodeSearchProvider(provider: TrackNodeSearchProvider): void;
  search(text: string): void;
  reset(): void;
  stepForward(): void;
  stepBackwards(): void;
  readonly searchText: string;
  readonly searchInProgress: boolean;
  readonly resultIndex: number;
  readonly hasResults: boolean;
  readonly searchResults?: {readonly totalResults: number};
}
