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

import {RangeSharer} from './range_sharer';

describe('RangeSharer', () => {
  const config = {
    yRangeSharingKey: 'shared',
    yMode: 'value' as const,
    yDisplay: 'minmax',
    chartHeightSize: 1 as const,
  };

  it('returns undefined from getRange before any track shares a range', () => {
    const sharer = new RangeSharer();
    expect(sharer.getRange(config)).toBeUndefined();
  });

  it('reads existing shared range without mutating it', () => {
    const sharer = new RangeSharer();
    expect(sharer.getRange(config)).toBeUndefined();
    expect(sharer.share(config, [100, 200])).toEqual([100, 200]);

    const read = sharer.getRange(config);
    expect(read).toEqual([100, 200]);
    if (read !== undefined) {
      read[0] = 0;
    }
    expect(sharer.getRange(config)).toEqual([100, 200]);
  });

  it('returns undefined from getRange when sharing is disabled or unkeyed', () => {
    const sharer = new RangeSharer();
    sharer.share(config, [100, 200]);

    expect(
      sharer.getRange({...config, yRangeSharingKey: undefined}),
    ).toBeUndefined();

    sharer.setEnabled('shared', false);
    expect(sharer.getRange(config)).toBeUndefined();
  });
});
