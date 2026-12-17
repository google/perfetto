// Copyright (C) 2025 The Android Open Source Project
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

import './styles.scss';
import m from 'mithril';
import type {PerfettoPlugin} from '../../public/plugin';
import type {Trace} from '../../public/trace';
import {SearchResultsTab} from './search_results_tab';

export default class SearchUtilsPlugin implements PerfettoPlugin {
  static readonly id = 'dev.perfetto.SearchUtils';
  static readonly description =
    'Provides experimental search utilities such as a search results tab.';

  async onTraceLoad(trace: Trace): Promise<void> {
    // Register the Search Results tab.
    // TODO(stevegolton): This should become a standard feature rather than
    // an experimental plugin once it's received a bit more polish.
    trace.tabs.registerTab({
      uri: 'dev.perfetto.SearchResultsTab',
      isEphemeral: false,
      content: {
        getTitle: () => 'Search Results',
        render: () => m(SearchResultsTab, {trace}),
      },
    });
  }
}
