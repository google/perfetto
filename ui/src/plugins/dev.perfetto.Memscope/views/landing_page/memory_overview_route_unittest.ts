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

import {describe, expect, it} from 'vitest';
import {
  extractHeapDynamicTab,
  extractViewSubpage,
  formatSnapshotSelection,
  isJavaRoute,
  matchMemoryOverviewSubpage,
  MEMORY_ROUTES,
  memoryOverviewHref,
  parseLeadingSnap,
  parseLeadingUpid,
  parseSnapshotSelection,
  retargetSubpageForProcess,
  retargetSubpageForSnapshot,
} from './memory_overview_route';

describe('memory_overview_route', () => {
  it('returns undefined for empty, invalid-upid, invalid-snap, invalid dynamic params, or unknown subpages', () => {
    expect(matchMemoryOverviewSubpage(undefined)).toBeUndefined();
    expect(matchMemoryOverviewSubpage('')).toBeUndefined();
    expect(matchMemoryOverviewSubpage('/')).toBeUndefined();
    expect(matchMemoryOverviewSubpage('/12/1')).toBeUndefined();
    expect(matchMemoryOverviewSubpage('/upid/12/1')).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/notanumber/snapshot/1/smaps'),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage(
        '/upid/999999999999999999999999/snapshot/1/smaps',
      ),
    ).toBeUndefined();
    expect(matchMemoryOverviewSubpage('/upid/12/snapshot/0')).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/12/snapshot/notanumber'),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/12/snapshot/0..2'),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/12/snapshot/1..2..3'),
    ).toBeUndefined();
    expect(matchMemoryOverviewSubpage('/upid/12/smaps')).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/12/snapshot/1/unknown'),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/12/snapshot/1/java/unknown'),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage('/upid/12/snapshot/1/java/object/notanid'),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage(
        '/upid/12/snapshot/1/java/object/0xffffffffffffffffffff',
      ),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage(
        '/upid/12/snapshot/1/java/flamegraph_objects/2/10%2C20',
      ),
    ).toBeUndefined();
    expect(
      matchMemoryOverviewSubpage(
        '/upid/12/snapshot/1/java/flamegraph_objects/1/1)%3B%20DROP%20TABLE%20x%3B--',
      ),
    ).toBeUndefined();
  });

  it('matches upid-only, summary, smaps, and bare java routes with single and diff selections', () => {
    expect(matchMemoryOverviewSubpage('upid/5')).toEqual({
      upid: 5,
      snap: undefined,
      pattern: MEMORY_ROUTES.upidOnly,
      cacheKey: 'memory/upid/5',
      params: {upid: '5'},
      query: {},
    });
    expect(matchMemoryOverviewSubpage('/upid/42/snapshot/3/')).toEqual({
      upid: 42,
      snap: {id: 3},
      pattern: MEMORY_ROUTES.summary,
      cacheKey: 'memory/upid/42/snapshot/3',
      params: {upid: '42', snap: '3'},
      query: {},
    });
    expect(matchMemoryOverviewSubpage('/upid/42/snapshot/1..3')).toEqual({
      upid: 42,
      snap: {baseId: 1, id: 3},
      pattern: MEMORY_ROUTES.summary,
      cacheKey: 'memory/upid/42/snapshot/1..3',
      params: {upid: '42', snap: '1..3'},
      query: {},
    });
    expect(matchMemoryOverviewSubpage('/upid/12/snapshot/2/smaps')).toEqual({
      upid: 12,
      snap: {id: 2},
      pattern: MEMORY_ROUTES.smaps,
      cacheKey: 'memory/upid/12/snapshot/2/smaps',
      params: {upid: '12', snap: '2'},
      query: {},
    });
    expect(matchMemoryOverviewSubpage('/upid/12/snapshot/1..2/smaps')).toEqual({
      upid: 12,
      snap: {baseId: 1, id: 2},
      pattern: MEMORY_ROUTES.smaps,
      cacheKey: 'memory/upid/12/snapshot/1..2/smaps',
      params: {upid: '12', snap: '1..2'},
      query: {},
    });
    expect(matchMemoryOverviewSubpage('/upid/7/snapshot/1/java')).toEqual({
      upid: 7,
      snap: {id: 1},
      pattern: MEMORY_ROUTES.javaDefault,
      cacheKey: 'memory/upid/7/snapshot/1/java',
      params: {upid: '7', snap: '1'},
      query: {},
    });
  });

  it('matches all static Java views and parses ; matrix params', () => {
    expect(
      matchMemoryOverviewSubpage('/upid/7/snapshot/1/java/overview')?.pattern,
    ).toBe(MEMORY_ROUTES.javaOverview);
    expect(
      matchMemoryOverviewSubpage('/upid/7/snapshot/1..3/java/flamegraph')
        ?.pattern,
    ).toBe(MEMORY_ROUTES.javaFlamegraph);
    expect(
      matchMemoryOverviewSubpage('/upid/7/snapshot/1/java/dominators')?.pattern,
    ).toBe(MEMORY_ROUTES.javaDominators);
    expect(
      matchMemoryOverviewSubpage('/upid/7/snapshot/1/java/callstack')?.pattern,
    ).toBe(MEMORY_ROUTES.javaCallstack);

    expect(
      matchMemoryOverviewSubpage(
        '/upid/3/snapshot/2/java/classes;root=android.view.View',
      ),
    ).toEqual({
      upid: 3,
      snap: {id: 2},
      pattern: MEMORY_ROUTES.javaClasses,
      cacheKey: 'memory/upid/3/snapshot/2/java/classes',
      params: {upid: '3', snap: '2'},
      query: {root: 'android.view.View'},
    });
    expect(
      matchMemoryOverviewSubpage(
        '/upid/3/snapshot/1..2/java/objects;class=java.lang.String%5B%5D;match=exact',
      ),
    ).toEqual({
      upid: 3,
      snap: {baseId: 1, id: 2},
      pattern: MEMORY_ROUTES.javaObjects,
      cacheKey: 'memory/upid/3/snapshot/1..2/java/objects',
      params: {upid: '3', snap: '1..2'},
      query: {class: 'java.lang.String[]', match: 'exact'},
    });
    expect(
      matchMemoryOverviewSubpage(
        '/upid/3/snapshot/2/java/bitmaps;id=0x2a;fk=hash1;dimensions=1080x2400',
      ),
    ).toEqual({
      upid: 3,
      snap: {id: 2},
      pattern: MEMORY_ROUTES.javaBitmaps,
      cacheKey: 'memory/upid/3/snapshot/2/java/bitmaps',
      params: {upid: '3', snap: '2'},
      query: {id: '0x2a', fk: 'hash1', dimensions: '1080x2400'},
    });
    expect(
      matchMemoryOverviewSubpage(
        '/upid/3/snapshot/2/java/strings;q=a%2Fb%3Bc%3Dd',
      ),
    ).toEqual({
      upid: 3,
      snap: {id: 2},
      pattern: MEMORY_ROUTES.javaStrings,
      cacheKey: 'memory/upid/3/snapshot/2/java/strings',
      params: {upid: '3', snap: '2'},
      query: {q: 'a/b;c=d'},
    });
    expect(
      matchMemoryOverviewSubpage('/upid/3/snapshot/2/java/arrays;ah=deadbeef'),
    ).toEqual({
      upid: 3,
      snap: {id: 2},
      pattern: MEMORY_ROUTES.javaArrays,
      cacheKey: 'memory/upid/3/snapshot/2/java/arrays',
      params: {upid: '3', snap: '2'},
      query: {ah: 'deadbeef'},
    });
  });

  it('matches dynamic Java object and flamegraph-objects routes', () => {
    const objMatch = matchMemoryOverviewSubpage(
      '/upid/9/snapshot/2/java/object/0x1a',
    );
    expect(objMatch).toEqual({
      upid: 9,
      snap: {id: 2},
      pattern: MEMORY_ROUTES.javaObject,
      cacheKey: 'memory/upid/9/snapshot/2/java/object/0x1a',
      params: {upid: '9', snap: '2', id: '0x1a'},
      query: {},
    });
    expect(
      objMatch !== undefined ? extractHeapDynamicTab(objMatch) : undefined,
    ).toEqual({
      kind: 'object',
      id: 0x1a,
    });

    const fgDomMatch = matchMemoryOverviewSubpage(
      '/upid/9/snapshot/1..2/java/flamegraph_objects/1/10%2C20',
    );
    expect(fgDomMatch).toEqual({
      upid: 9,
      snap: {baseId: 1, id: 2},
      pattern: MEMORY_ROUTES.javaFlamegraphObjects,
      cacheKey: 'memory/upid/9/snapshot/1..2/java/flamegraph_objects/1/10%2C20',
      params: {upid: '9', snap: '1..2', dom: '1', hashes: '10,20'},
      query: {},
    });
    expect(
      fgDomMatch !== undefined ? extractHeapDynamicTab(fgDomMatch) : undefined,
    ).toEqual({
      kind: 'flamegraph-objects',
      pathHashes: '10,20',
      isDominator: true,
    });
  });

  it('distinguishes Java routes from summary and smaps routes', () => {
    expect(isJavaRoute(MEMORY_ROUTES.upidOnly)).toBe(false);
    expect(isJavaRoute(MEMORY_ROUTES.summary)).toBe(false);
    expect(isJavaRoute(MEMORY_ROUTES.smaps)).toBe(false);
    expect(isJavaRoute(MEMORY_ROUTES.javaDefault)).toBe(true);
    expect(isJavaRoute(MEMORY_ROUTES.javaOverview)).toBe(true);
    expect(isJavaRoute(MEMORY_ROUTES.javaObject)).toBe(true);
    expect(isJavaRoute(MEMORY_ROUTES.javaFlamegraphObjects)).toBe(true);
  });

  it('parses leading upids, snapshot selections, and view subpages strictly', () => {
    expect(parseLeadingUpid('upid/0')).toBe(0);
    expect(parseLeadingUpid('/upid/42/snapshot/1/smaps/')).toBe(42);
    expect(parseLeadingUpid('upid/5;foo=1/bar')).toBe(5);
    expect(parseLeadingUpid(undefined)).toBeUndefined();
    expect(parseLeadingUpid('42/snapshot/1')).toBeUndefined();
    expect(parseLeadingUpid('/upid/notanumber/snapshot/1')).toBeUndefined();

    expect(parseSnapshotSelection('1')).toEqual({id: 1});
    expect(parseSnapshotSelection('1..4')).toEqual({baseId: 1, id: 4});
    expect(parseSnapshotSelection('4..1')).toEqual({baseId: 4, id: 1});
    expect(parseSnapshotSelection('2..2')).toEqual({baseId: 2, id: 2});
    expect(parseSnapshotSelection('0')).toBeUndefined();
    expect(parseSnapshotSelection('abc')).toBeUndefined();

    expect(formatSnapshotSelection({id: 3})).toBe('3');
    expect(formatSnapshotSelection({baseId: 1, id: 3})).toBe('1..3');
    expect(formatSnapshotSelection({baseId: 3, id: 3})).toBe('3..3');

    expect(parseLeadingSnap('upid/5/snapshot/3/smaps')).toEqual({id: 3});
    expect(parseLeadingSnap('/upid/5/snapshot/1..3/java/classes')).toEqual({
      baseId: 1,
      id: 3,
    });
    expect(parseLeadingSnap('upid/5')).toBeUndefined();
    expect(parseLeadingSnap('upid/5/3/smaps')).toBeUndefined();
    expect(parseLeadingSnap('upid/5/snapshot/bad/smaps')).toBeUndefined();

    expect(extractViewSubpage('upid/5/snapshot/3')).toBe('');
    expect(extractViewSubpage('upid/5/snapshot/3;default_callout=1')).toBe(
      ';default_callout=1',
    );
    expect(extractViewSubpage('/upid/5/snapshot/1..3/')).toBe('');
    expect(extractViewSubpage('upid/5/snapshot/3/smaps')).toBe('smaps');
    expect(
      extractViewSubpage('upid/5/snapshot/1..3/java/objects;class=Foo'),
    ).toBe('java/objects;class=Foo');
  });

  it('retargets subpages when changing snapshots or switching processes', () => {
    expect(
      retargetSubpageForSnapshot({
        match: matchMemoryOverviewSubpage('/upid/5/snapshot/3'),
        upid: 5,
        nextSnap: {baseId: 1, id: 3},
        preserveDynamicTab: false,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/5/snapshot/1..3');
    expect(
      retargetSubpageForSnapshot({
        match: matchMemoryOverviewSubpage('/upid/5/snapshot/3/smaps'),
        upid: 5,
        nextSnap: {baseId: 1, id: 3},
        preserveDynamicTab: false,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/5/snapshot/1..3/smaps');
    expect(
      retargetSubpageForSnapshot({
        match: matchMemoryOverviewSubpage(
          '/upid/5/snapshot/3/java/objects;class=Foo;match=exact',
        ),
        upid: 5,
        nextSnap: {id: 2},
        preserveDynamicTab: false,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/5/snapshot/2/java/objects');
    expect(
      retargetSubpageForSnapshot({
        match: matchMemoryOverviewSubpage(
          '/upid/5/snapshot/3/java/object/0x2a',
        ),
        upid: 5,
        nextSnap: {baseId: 1, id: 3},
        preserveDynamicTab: true,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/5/snapshot/1..3/java/object/0x2a');
    expect(
      retargetSubpageForSnapshot({
        match: matchMemoryOverviewSubpage(
          '/upid/5/snapshot/3/java/object/0x2a',
        ),
        upid: 5,
        nextSnap: {id: 2},
        preserveDynamicTab: false,
        defaultHeapView: 'flamegraph',
      }),
    ).toBe('upid/5/snapshot/2/java/flamegraph');

    expect(
      retargetSubpageForProcess({
        match: matchMemoryOverviewSubpage('/upid/5/snapshot/1..3'),
        newUpid: 8,
        targetSnap: {id: 2},
        targetHasSmaps: true,
        targetHasJava: true,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/8/snapshot/2');
    expect(
      retargetSubpageForProcess({
        match: matchMemoryOverviewSubpage('/upid/5/snapshot/1..3/smaps'),
        newUpid: 8,
        targetSnap: {id: 2},
        targetHasSmaps: true,
        targetHasJava: false,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/8/snapshot/2/smaps');
    expect(
      retargetSubpageForProcess({
        match: matchMemoryOverviewSubpage('/upid/5/snapshot/1..3/smaps'),
        newUpid: 8,
        targetSnap: {id: 2},
        targetHasSmaps: false,
        targetHasJava: true,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/8/snapshot/2');
    expect(
      retargetSubpageForProcess({
        match: matchMemoryOverviewSubpage(
          '/upid/5/snapshot/2/java/objects;class=Foo',
        ),
        newUpid: 8,
        targetSnap: {id: 4},
        targetHasSmaps: false,
        targetHasJava: true,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/8/snapshot/4/java/objects');
    expect(
      retargetSubpageForProcess({
        match: matchMemoryOverviewSubpage(
          '/upid/5/snapshot/2/java/objects;class=Foo',
        ),
        newUpid: 8,
        targetSnap: {id: 4},
        targetHasSmaps: true,
        targetHasJava: false,
        defaultHeapView: 'overview',
      }),
    ).toBe('upid/8/snapshot/4');
    expect(
      retargetSubpageForProcess({
        match: matchMemoryOverviewSubpage(
          '/upid/5/snapshot/2/java/object/0x2a',
        ),
        newUpid: 8,
        targetSnap: {id: 4},
        targetHasSmaps: true,
        targetHasJava: true,
        defaultHeapView: 'flamegraph',
      }),
    ).toBe('upid/8/snapshot/4/java/flamegraph');
  });

  it('builds hrefs with #!/memory root, cluster selections, and encoded params', () => {
    expect(memoryOverviewHref.root()).toBe('#!/memory');
    expect(memoryOverviewHref.subpage('')).toBe('#!/memory');
    expect(memoryOverviewHref.subpage('/upid/5/snapshot/2/smaps/')).toBe(
      '#!/memory/upid/5/snapshot/2/smaps',
    );
    expect(memoryOverviewHref.upid(5)).toBe('#!/memory/upid/5');
    expect(memoryOverviewHref.summary(5, {id: 3})).toBe(
      '#!/memory/upid/5/snapshot/3',
    );
    expect(memoryOverviewHref.summary(5, {baseId: 1, id: 3})).toBe(
      '#!/memory/upid/5/snapshot/1..3',
    );
    expect(memoryOverviewHref.smaps(5, {id: 3})).toBe(
      '#!/memory/upid/5/snapshot/3/smaps',
    );
    expect(memoryOverviewHref.smaps(5, {baseId: 1, id: 3})).toBe(
      '#!/memory/upid/5/snapshot/1..3/smaps',
    );
    expect(memoryOverviewHref.javaView(5, {id: 2}, 'classes')).toBe(
      '#!/memory/upid/5/snapshot/2/java/classes',
    );
    expect(
      memoryOverviewHref.javaClassObjects(
        5,
        {baseId: 1, id: 2},
        'java.lang.String[]',
      ),
    ).toBe(
      '#!/memory/upid/5/snapshot/1..2/java/objects;class=java.lang.String%5B%5D;match=exact',
    );
    expect(
      memoryOverviewHref.javaClassObjects(
        5,
        {baseId: 1, id: 2},
        'String',
        'contains',
      ),
    ).toBe('#!/memory/upid/5/snapshot/1..2/java/objects;class=String');
    expect(memoryOverviewHref.javaBitmaps(5, {id: 2})).toBe(
      '#!/memory/upid/5/snapshot/2/java/bitmaps',
    );
    expect(
      memoryOverviewHref.javaBitmaps(5, {id: 2}, {filterKey: 'hash1'}),
    ).toBe('#!/memory/upid/5/snapshot/2/java/bitmaps;fk=hash1');
    expect(
      memoryOverviewHref.javaBitmaps(
        5,
        {id: 2},
        {dimensions: {width: 1080, height: 2400}},
      ),
    ).toBe('#!/memory/upid/5/snapshot/2/java/bitmaps;dimensions=1080x2400');
    expect(
      memoryOverviewHref.javaBitmaps(5, {id: 2}, {dimensions: {width: 1080}}),
    ).toBe('#!/memory/upid/5/snapshot/2/java/bitmaps;dimensions=1080x');
    expect(
      memoryOverviewHref.javaBitmaps(5, {id: 2}, {dimensions: {height: 2400}}),
    ).toBe('#!/memory/upid/5/snapshot/2/java/bitmaps;dimensions=x2400');
    expect(memoryOverviewHref.javaObject(5, {id: 2}, 0x2a)).toBe(
      '#!/memory/upid/5/snapshot/2/java/object/0x2a',
    );
    expect(
      memoryOverviewHref.javaFlamegraphObjects(5, {id: 2}, '10,20', true),
    ).toBe('#!/memory/upid/5/snapshot/2/java/flamegraph_objects/1/10%2C20');
    expect(
      memoryOverviewHref.java(
        5,
        {baseId: 1, id: 2},
        {
          view: 'strings',
          params: {q: 'a/b;c=d'},
        },
      ),
    ).toBe('#!/memory/upid/5/snapshot/1..2/java/strings;q=a%2Fb%3Bc%3Dd');
  });
});
