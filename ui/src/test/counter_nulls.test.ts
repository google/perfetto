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

import {expect, test, type Locator, type Page} from '@playwright/test';
import {ensureExists} from '../base/assert';
import type {time} from '../base/time';
import {PerfettoTestHelper} from './perfetto_ui_test_helper';

let pth: PerfettoTestHelper;
let page: Page;

test.beforeAll(async ({browser}) => {
  page = await browser.newPage();
  pth = new PerfettoTestHelper(page);
  await pth.openTraceFile('counter_nulls.pftrace');
});

async function trackCanvasPoint(track: Locator, fraction: number) {
  await track.scrollIntoViewIfNeeded();
  const box = ensureExists(await track.boundingBox());
  const shellBox = ensureExists(
    await track.locator('.pf-track__shell').boundingBox(),
  );
  const canvasLeft = box.x + shellBox.width;
  const canvasWidth = box.width - shellBox.width;
  return {
    x: canvasLeft + canvasWidth * fraction,
    y: box.y + box.height / 2,
  };
}

async function hoverTrackAtFraction(track: Locator, fraction: number) {
  const {x, y} = await trackCanvasPoint(track, fraction);
  await page.mouse.move(x, y);
  await pth.waitForPerfettoIdle();
}

async function clickTrackAtFraction(track: Locator, fraction: number) {
  const {x, y} = await trackCanvasPoint(track, fraction);
  await page.mouse.click(x, y);
  await pth.waitForPerfettoIdle();
}

function detailValue(label: string): Locator {
  return page
    .locator('.pf-details-shell .pf-tree-node', {
      has: page.locator('.pf-tree-left', {
        hasText: new RegExp(`^${label}$`),
      }),
    })
    .locator('.pf-tree-right');
}

async function selectCounterArea(
  trackNames: ReadonlyArray<string>,
  startNs: number,
  endNs: number,
) {
  await page.evaluate(
    async ({trackNames, startNs, endNs}) => {
      const trace = self.app.trace!;
      const res = await trace.engine.query(`
        SELECT id, name FROM counter_track
      `);
      const nameToId = new Map<string, number>();
      for (const it = res.iter({}); it.valid(); it.next()) {
        nameToId.set(String(it.get('name')), Number(it.get('id')));
      }
      const trackUris = trackNames.map((name) => {
        const trackId = nameToId.get(name);
        if (trackId === undefined) {
          throw new Error(`Counter track '${name}' not found`);
        }
        const track = trace.tracks
          .getAllTracks()
          .find((t) => t.tags?.trackIds?.includes(trackId));
        if (!track) {
          throw new Error(`Registered track for '${name}' not found`);
        }
        return track.uri;
      });
      trace.selection.selectArea({
        start: BigInt(startNs) as time,
        end: BigInt(endNs) as time,
        trackUris,
      });
      self.app.raf.scheduleFullRedraw();
    },
    {trackNames, startNs, endNs},
  );
  await pth.waitForPerfettoIdle();
}

test('counter tracks handle NULL gaps and trailing NULLs', async () => {
  const group = pth.locateTrack('Global Track Events');
  await pth.expandTrackGroup(group);

  const endingEarly = pth.locateTrack(
    'Global Track Events/Counter ending early',
  );
  const withGaps = pth.locateTrack('Global Track Events/Counter with gaps');
  const tooltip = page.locator('.pf-cursor-tooltip');

  await pth.step('hover counter ending early', async () => {
    await hoverTrackAtFraction(endingEarly, 0.1);
    await expect(tooltip).toHaveText('40');

    await hoverTrackAtFraction(endingEarly, 0.3);
    await expect(tooltip).toHaveText('80');

    await hoverTrackAtFraction(endingEarly, 0.5);
    await expect(tooltip).toHaveText('50');

    await hoverTrackAtFraction(endingEarly, 0.8);
    await expect(tooltip).toBeHidden();
  });

  await pth.step('hover counter with gaps', async () => {
    await hoverTrackAtFraction(withGaps, 0.1);
    await expect(tooltip).toHaveText('30');

    await hoverTrackAtFraction(withGaps, 0.3);
    await expect(tooltip).toBeHidden();

    await hoverTrackAtFraction(withGaps, 0.5);
    await expect(tooltip).toHaveText('90');

    await hoverTrackAtFraction(withGaps, 0.7);
    await expect(tooltip).toBeHidden();

    await hoverTrackAtFraction(withGaps, 0.9);
    await expect(tooltip).toHaveText('60');
  });

  await pth.step('select samples on counter ending early', async () => {
    await clickTrackAtFraction(endingEarly, 0.1);
    await expect(detailValue('Name')).toHaveText('Counter ending early');
    await expect(detailValue('Value')).toHaveText('40');
    await expect(detailValue('Delta')).toHaveText('40 \u0394');
    await expect(detailValue('Rate')).toHaveText('200 \u0394/s');

    // Sample immediately preceding a trailing NULL.
    await clickTrackAtFraction(endingEarly, 0.5);
    await expect(detailValue('Value')).toHaveText('50');
    await expect(detailValue('Delta')).toHaveText('N/A (next sample is NULL)');
    await expect(detailValue('Rate')).toHaveText('N/A (next sample is NULL)');

    // Clicking a trailing NULL gap does not select it and clears selection.
    await clickTrackAtFraction(endingEarly, 0.8);
    await expect(page.locator('.pf-details-shell')).toBeHidden();
  });

  await pth.step('select samples on counter with gaps', async () => {
    // Sample immediately preceding a NULL gap.
    await clickTrackAtFraction(withGaps, 0.1);
    await expect(detailValue('Name')).toHaveText('Counter with gaps');
    await expect(detailValue('Value')).toHaveText('30');
    await expect(detailValue('Delta')).toHaveText('N/A (next sample is NULL)');
    await expect(detailValue('Rate')).toHaveText('N/A (next sample is NULL)');

    // Clicking a NULL gap does not select it and clears selection.
    await clickTrackAtFraction(withGaps, 0.3);
    await expect(page.locator('.pf-details-shell')).toBeHidden();

    // Sample after gaps.
    await clickTrackAtFraction(withGaps, 0.9);
    await expect(detailValue('Value')).toHaveText('60');
    await expect(detailValue('Delta')).toHaveText('0 \u0394');
    await expect(detailValue('Rate')).toHaveText('0 \u0394/s');
  });

  await pth.step('programmatically select a NULL sample', async () => {
    await page.evaluate(async () => {
      const trace = self.app.trace!;
      const res = await trace.engine.query(`
        SELECT c.id, c.track_id
        FROM counter c
        JOIN counter_track t ON c.track_id = t.id
        WHERE t.name = 'Counter with gaps' AND typeof(c.value) = 'null'
        ORDER BY c.ts
        LIMIT 1
      `);
      const it = res.iter({});
      if (!it.valid()) {
        throw new Error('Expected a NULL counter sample');
      }
      const id = Number(it.get('id'));
      const trackId = Number(it.get('track_id'));
      const track = trace.tracks
        .getAllTracks()
        .find((t) => t.tags?.trackIds?.includes(trackId));
      if (!track) {
        throw new Error(`Track ${trackId} not found`);
      }
      await trace.selection.selectTrackEvent(track.uri, id);
      self.app.raf.scheduleFullRedraw();
    });
    await pth.waitForPerfettoIdle();
    await expect(detailValue('Name')).toHaveText('Counter with gaps');
    await expect(detailValue('Value')).toHaveText('NULL');
    await expect(detailValue('Delta')).toHaveText('N/A');
    await expect(detailValue('Rate')).toHaveText('N/A');
  });

  await pth.step('area selection excludes NULL intervals', async () => {
    const dataGrid = page.locator('.pf-data-grid');
    const dataRows = dataGrid.getByRole('row').filter({
      has: page.getByRole('cell'),
    });

    // Single track: half non-null (50 on [1.4s, 1.6s)) + half NULL ([1.6s, 1.8s]).
    // Weighted avg should be 50, not 25.
    await selectCounterArea(
      ['Counter ending early'],
      1_400_000_000,
      1_800_000_000,
    );
    await expect(dataRows).toHaveCount(1);
    await expect(dataRows.nth(0).locator('.pf-grid-cell__content')).toHaveText([
      'Counter ending early',
      '0',
      '0',
      '50',
      '1',
      '50',
      '50',
      '50',
      '50',
    ]);

    // Single track: entirely inside trailing NULL gap.
    await selectCounterArea(
      ['Counter ending early'],
      1_650_000_000,
      1_950_000_000,
    );
    await expect(dataRows).toHaveCount(0);
    await expect(dataGrid.locator('.pf-empty-state__title')).toHaveText(
      'No data available',
    );

    // Multi-track across the full trace [1.0s, 2.0s].
    await selectCounterArea(
      ['Counter ending early', 'Counter with gaps'],
      1_000_000_000,
      2_000_000_000,
    );
    await expect(dataRows).toHaveCount(2);
    await expect(dataRows.nth(0).locator('.pf-grid-cell__content')).toHaveText([
      'Counter with gaps',
      '30',
      '30',
      '60',
      '4',
      '30',
      '60',
      '30',
      '90',
    ]);
    await expect(dataRows.nth(1).locator('.pf-grid-cell__content')).toHaveText([
      'Counter ending early',
      '10',
      '10',
      '56.67',
      '3',
      '40',
      '50',
      '40',
      '80',
    ]);

    // Multi-track where one track is in a NULL gap ([1.25s, 1.35s]).
    await selectCounterArea(
      ['Counter ending early', 'Counter with gaps'],
      1_250_000_000,
      1_350_000_000,
    );
    await expect(dataRows).toHaveCount(1);
    await expect(dataRows.nth(0).locator('.pf-grid-cell__content')).toHaveText([
      'Counter ending early',
      '0',
      '0',
      '80',
      '1',
      '80',
      '80',
      '80',
      '80',
    ]);

    // Multi-track where both tracks are in NULL gaps ([1.65s, 1.75s]).
    await selectCounterArea(
      ['Counter ending early', 'Counter with gaps'],
      1_650_000_000,
      1_750_000_000,
    );
    await expect(dataRows).toHaveCount(0);
    await expect(dataGrid.locator('.pf-empty-state__title')).toHaveText(
      'No data available',
    );
  });
});

// Minimal protobuf wire-format helpers for building synthetic TrackEvent
// counter traces in memory without needing a committed binary trace file.
function encodeVarint(value: number | bigint): Uint8Array {
  let v = typeof value === 'bigint' ? value : BigInt(value);
  const out: number[] = [];
  do {
    let byte = Number(v & 0x7fn);
    v >>= 7n;
    if (v !== 0n) byte |= 0x80;
    out.push(byte);
  } while (v !== 0n);
  return Uint8Array.from(out);
}

function concatBytes(parts: ReadonlyArray<Uint8Array>): Uint8Array {
  let total = 0;
  for (const part of parts) {
    total += part.length;
  }
  const out = new Uint8Array(total);
  let offset = 0;
  for (const part of parts) {
    out.set(part, offset);
    offset += part.length;
  }
  return out;
}

function protoVarint(field: number, value: number | bigint): Uint8Array {
  return concatBytes([encodeVarint((field << 3) | 0), encodeVarint(value)]);
}

function protoFixed64Double(field: number, value: number): Uint8Array {
  const buf = new ArrayBuffer(8);
  new DataView(buf).setFloat64(0, value, true);
  return concatBytes([encodeVarint((field << 3) | 1), new Uint8Array(buf)]);
}

function protoBytes(field: number, payload: Uint8Array): Uint8Array {
  return concatBytes([
    encodeVarint((field << 3) | 2),
    encodeVarint(payload.length),
    payload,
  ]);
}

function protoString(field: number, value: string): Uint8Array {
  return protoBytes(field, new TextEncoder().encode(value));
}

interface SyntheticCounterTrackSpec {
  readonly uuid: number;
  readonly name: string;
  readonly yAxisShareKey?: string;
  readonly samples: ReadonlyArray<{
    readonly tsNs: bigint;
    readonly value: number;
  }>;
}

function buildSyntheticCounterTrace(
  tracks: ReadonlyArray<SyntheticCounterTrackSpec>,
): Buffer {
  const packets: Uint8Array[] = [];
  const sequenceId = 1;

  for (const [i, track] of tracks.entries()) {
    const counterDesc =
      track.yAxisShareKey !== undefined
        ? protoString(7, track.yAxisShareKey)
        : new Uint8Array(0);
    const trackDesc = concatBytes([
      protoVarint(1, track.uuid),
      protoString(2, track.name),
      protoBytes(8, counterDesc),
    ]);
    const packetFields: Uint8Array[] = [
      protoVarint(8, 0), // timestamp
      protoVarint(10, sequenceId), // trusted_packet_sequence_id
    ];
    if (i === 0) {
      packetFields.push(protoVarint(41, 1)); // incremental_state_cleared
    }
    packetFields.push(protoBytes(60, trackDesc)); // track_descriptor
    packets.push(protoBytes(1, concatBytes(packetFields)));
  }

  for (const track of tracks) {
    for (const sample of track.samples) {
      const trackEvent = concatBytes([
        protoVarint(9, 4), // TYPE_COUNTER
        protoVarint(11, track.uuid), // track_uuid
        protoFixed64Double(44, sample.value), // double_counter_value
      ]);
      const packet = concatBytes([
        protoVarint(8, sample.tsNs), // timestamp
        protoVarint(10, sequenceId), // trusted_packet_sequence_id
        protoBytes(11, trackEvent), // track_event
      ]);
      packets.push(protoBytes(1, packet));
    }
  }

  return Buffer.from(concatBytes(packets));
}

async function openTraceBuffer(
  targetPage: Page,
  targetPth: PerfettoTestHelper,
  name: string,
  buffer: Buffer,
) {
  await targetPage.goto('/?testing=1');
  const file = await targetPage.waitForSelector('input.trace_file', {
    state: 'attached',
  });
  await targetPage.evaluate(() =>
    localStorage.setItem('dismissedPanningHint', 'true'),
  );
  await ensureExists(file).setInputFiles({
    name,
    mimeType: 'application/octet-stream',
    buffer,
  });
  await targetPth.waitForPerfettoIdle();
  await targetPage.mouse.move(0, 0);
}

async function setTrackDisplayMinMax(
  targetPage: Page,
  targetPth: PerfettoTestHelper,
  track: Locator,
) {
  await track.scrollIntoViewIfNeeded();
  await track.locator('.pf-track__shell').first().hover();
  await track.getByTitle('Track options', {exact: true}).click();
  await targetPage
    .getByText('Display (currently: zero)', {exact: true})
    .click();
  await targetPage.getByText('Min/Max', {exact: true}).click();
  await targetPth.waitForPerfettoIdle();
}

async function readTrackYAxisLabels(
  targetPage: Page,
  track: Locator,
): Promise<string[]> {
  await track.scrollIntoViewIfNeeded();
  const box = ensureExists(await track.boundingBox());
  const shellBox = ensureExists(
    await track.locator('.pf-track__shell').boundingBox(),
  );
  const canvasLeft = box.x + shellBox.width;
  return await targetPage.evaluate(
    async ({top, bottom, canvasLeft}) => {
      const labels: string[] = [];
      const origFillText = CanvasRenderingContext2D.prototype.fillText;
      CanvasRenderingContext2D.prototype.fillText = function (
        text: string,
        x: number,
        y: number,
        maxWidth?: number,
      ) {
        const canvas = this.canvas;
        const rect = canvas.getBoundingClientRect();
        if (rect.width > 0 && rect.height > 0) {
          const m = this.getTransform();
          const scaleX = canvas.width / rect.width;
          const scaleY = canvas.height / rect.height;
          const pageX = rect.left + (m.a * x + m.c * y + m.e) / scaleX;
          const pageY = rect.top + (m.b * x + m.d * y + m.f) / scaleY;
          // Top labels sit at y=0 (baseline='top') and bottom labels sit at
          // y=trackHeight (baseline='bottom'). Nudge 2px inward along the
          // baseline direction so adjacent tracks sharing a border never
          // match each other's labels.
          const effectiveY =
            this.textBaseline === 'top'
              ? pageY + 2
              : this.textBaseline === 'bottom'
                ? pageY - 2
                : pageY;
          if (
            effectiveY >= top &&
            effectiveY <= bottom &&
            pageX >= canvasLeft - 2 &&
            pageX <= canvasLeft + 80
          ) {
            labels.push(text);
          }
        }
        return maxWidth === undefined
          ? origFillText.call(this, text, x, y)
          : origFillText.call(this, text, x, y, maxWidth);
      };
      try {
        await new Promise<void>((resolve) => {
          const sub = self.app.raf.addCanvasRedrawCallback(() => {
            sub[Symbol.dispose]();
            resolve();
          });
          self.app.raf.scheduleFullRedraw();
        });
      } finally {
        CanvasRenderingContext2D.prototype.fillText = origFillText;
      }
      return labels;
    },
    {top: box.y, bottom: box.y + box.height, canvasLeft},
  );
}

test('shared counter y-axis ignores all-NULL tracks', async ({browser}) => {
  const sharedPage = await browser.newPage();
  const sharedPth = new PerfettoTestHelper(sharedPage);
  try {
    // 'All NULL counter' sorts before 'Positive counter', so it renders first
    // and would pollute RangeSharer with [0, 0] if NULL-only tracks contributed
    // a synthetic zero range.
    const traceBuffer = buildSyntheticCounterTrace([
      {
        uuid: 1,
        name: 'All NULL counter',
        yAxisShareKey: 'shared_null_test',
        samples: [
          {tsNs: 1_000_000_000n, value: Number.NaN},
          {tsNs: 1_500_000_000n, value: Number.NaN},
          {tsNs: 2_000_000_000n, value: Number.NaN},
        ],
      },
      {
        uuid: 2,
        name: 'Positive counter',
        yAxisShareKey: 'shared_null_test',
        samples: [
          {tsNs: 1_000_000_000n, value: 100},
          {tsNs: 1_400_000_000n, value: Number.NaN},
          {tsNs: 1_800_000_000n, value: 200},
          {tsNs: 2_000_000_000n, value: 200},
        ],
      },
    ]);

    await openTraceBuffer(
      sharedPage,
      sharedPth,
      'shared_counter_nulls.pftrace',
      traceBuffer,
    );

    const group = sharedPth.locateTrack('Global Track Events');
    await sharedPth.expandTrackGroup(group);

    const allNullTrack = sharedPth.locateTrack(
      'Global Track Events/All NULL counter',
    );
    const positiveTrack = sharedPth.locateTrack(
      'Global Track Events/Positive counter',
    );
    await expect(allNullTrack).toBeVisible();
    await expect(positiveTrack).toBeVisible();

    // Switch the all-NULL track to Min/Max first so it enters the shared
    // minmax RangeSharer bucket before the positive track.
    await setTrackDisplayMinMax(sharedPage, sharedPth, allNullTrack);
    await setTrackDisplayMinMax(sharedPage, sharedPth, positiveTrack);

    // Positive counter must keep its [100, 200] range (not pulled to [0, 200]),
    // and the all-NULL sibling adopts the shared [100, 200] range.
    expect(await readTrackYAxisLabels(sharedPage, positiveTrack)).toEqual([
      '200',
      '100',
    ]);
    expect(await readTrackYAxisLabels(sharedPage, allNullTrack)).toEqual([
      '200',
      '100',
    ]);
  } finally {
    await sharedPage.close();
  }
});
