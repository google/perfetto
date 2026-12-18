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

import {SourceDataset} from '../trace_processor/dataset';
import {NUM, STR} from '../trace_processor/query_result';
import {buildInstancesQuery} from './distribution_panel';

const inputs = {
  dataset: new SourceDataset({
    src: 'slice',
    schema: {id: NUM, ts: NUM, dur: NUM, name: STR},
  }),
  filter: {col: 'name', eq: 'foo'},
  idColumn: 'id',
  valueColumn: 'dur',
  displayColumns: ['ts'],
};

test('buildInstancesQuery without a brush selects the filtered instances', () => {
  expect(buildInstancesQuery(inputs, undefined)).toEqual(`SELECT * FROM (SELECT
  id,
  dur,
  ts,
  name
FROM (slice)) WHERE name = 'foo'`);
});

test('buildInstancesQuery with a brush keeps only values in the range', () => {
  const unbrushed = buildInstancesQuery(inputs, undefined);
  expect(buildInstancesQuery(inputs, {start: 10, end: 20})).toEqual(
    `SELECT * FROM (${unbrushed}) WHERE dur BETWEEN 10 AND 20`,
  );
});
