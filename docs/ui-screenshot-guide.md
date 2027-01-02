# Capturing Before/After UI Screenshots

Use `tools/ui_screenshot_diff.py` to generate a single auto-cropped, highlighted
`BEFORE` / `AFTER` PNG for UI pull requests or local reviews.

## When to capture screenshots

Capture a screenshot diff when a change affects rendered UI (layout, widgets,
panels, tracks, tables, themes, or component fixtures). Skip screenshots for
non-visual changes (unit tests, refactors, build configs, telemetry, or
embedder-gated features that are disabled in `DefaultEmbedder`).

## Step 1: Capture `before.png` and `after.png`

Both screenshots must use the same viewport size (default `1440x900`) and the
same UI state (same trace, route, selection, or fixture).

**Option A: Local dev server or component harness**

Start the UI dev server (with `--enable-component-harness` for fixtures):

```sh
ui/run-dev-server --enable-component-harness
```

Capture a static URL directly with headless Chromium:

```sh
tools/ui_screenshot_diff.py capture \
  --url "http://127.0.0.1:10000/component_harness.html?fixture=widgets/popup/open" \
  --out /tmp/after.png
```

For interactive states (loading a trace, clicking a track, opening a menu or
details tab), drive the page with Playwright (`ui/pnpm exec playwright`) and
save `before.png` (on the base commit) and `after.png` (on your branch).

**Option B: CI preview builds for an existing PR**

Perfetto CI publishes static UI builds for PRs and `main` at:

```text
https://storage.googleapis.com/perfetto-ci-artifacts/gh-<run_id>-<attempt>-ui/ui/index.html
```

Use the PR's CI preview URL for `after.png` and the closest prior `main` CI
preview URL for `before.png`.

## Step 2: Diff, auto-crop, and highlight

Run `compare` to compute a masked pixel diff (ignoring the bottom-left version
SHA box), crop to the changed area with surrounding context, highlight the
changed region on `AFTER`, and write a single side-by-side PNG:

```sh
tools/ui_screenshot_diff.py compare \
  --before /tmp/before.png \
  --after /tmp/after.png \
  --out /tmp/before_after.png
```

Check the JSON output:

- If `pixel_diff.gate_passed` is `false` (fewer than `0.002%` unmasked pixels
  changed), the change was not visibly reproduced. Do not post an unchanged
  screenshot.
- For component harness screenshots, pass `--mode component_harness` and the
  `.harness-frame` bounding box via `--harness-rect x,y,w,h` so the crop frames
  the component plus any overflowing popups or tooltips.
- For a brand-new fixture or view with no `BEFORE` state, omit `--before` to
  render a single-panel `AFTER` image.
