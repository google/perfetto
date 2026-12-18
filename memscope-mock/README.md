# Agentic Memscope: mock

A standalone, no-build prototype of the agentic Memscope canvas. It's plain
HTML and JS with canned data and a scripted assistant. There is no trace
processor and no LLM. It exists to iterate quickly on the UX.

```
open memscope-mock/index.html          # v4: start page → open traces → session
open memscope-mock/index.html?fresh    # v4: skip the start page, new session
open memscope-mock/index.html?demo     # v4: an explored session (3 investigations)
open memscope-mock/zoom.html           # v3: zoom canvas
open memscope-mock/notebook.html       # v2: conversation-blended notebook
```

The product vision, and the reasoning behind each design choice, are in
[VISION.md](VISION.md).

## The product in one paragraph (v4)

The app opens on a choice: **Connect to a live device** (later) or **Open one
or more traces**. Opening traces starts a **session**, auto-named from the
files. The data is organized as **processes × snapshots**: two traces of
`com.example.app` (v1.4.2 and v1.4.3-rc1) give 2 processes and 16 snapshots.
An investigation's **scope** is snapshot A, optionally compared with B, from
the same trace or the other one: it works the same way. Each investigation
is a **path of steps** (*Overview › Java memory › Classes › Class Bitmap ›
Bitmap 0x12c4a040*). You take each step by clicking on the canvas or by
picking it in the sidebar. The **sidebar** has three flat sections: the
investigations (at most five, then *… more*, which opens the grand view), the
current investigation's steps, and *go deeper* / *alternatives* from the step
in focus. The **grand view** shows every investigation as a
full-width section with a summary and its steps as a horizontal tree of cards.
Overview and Java memory reuse the Memscope plugin's layout. The **conversation** is a strip at the bottom: scratch,
not part of the canvas.

## What to try (v4)

- **Start page → Open one or more traces.** The file dialog is skipped: two
  mock traces open, and you land on Overview in a new session.
- **Overview** looks like the Memscope plugin. In the compact snapshot
  timeline at the top, click to look at a snapshot (A), shift-click or drag
  across to compare (B), from either trace. The header's *A / vs B* selectors
  do the same. The **Memory Breakdown** treemap zooms on click (Anonymous →
  Native → callsites); a leaf or *⤵ Open …* takes the step. Below it is
  **Composition over time**.
- **Java memory**: billboard, reachability, top classes by retained size /
  instance count / shallow size, largest objects. Click a row to go to the
  class or the object.
- **Go deeper** by clicking a card (*Native memory*), a tile (*Flamegraph*), a
  row (a class, a callstack) or a frame. You can also pick from **Go deeper
  from…** in the sidebar.
- **Alternatives** in the sidebar: pick *Java memory* while on Native memory.
  The steps below are replaced and kept as a version (`‹ 1/2 ›`, ⑂), and the
  toast offers *Switch back*.
- **Scroll the canvas.** The step you are reading becomes the focus, and the
  sidebar's lists follow it. Click a step in the sidebar or the breadcrumb to
  jump back up.
- **Compare across traces.** Set A = `T2 #6`, B = `T1 #6`, then go to Native
  memory › Allocation sites: TileRenderer drops by 181 MB, and bitmaps are
  unchanged.
- **⊞ Grand view** (sidebar): one full-width section per investigation, with
  an assistant-written summary and its steps as a horizontal tree of cards
  joined by wires (current path on top, versions dashed below). Click any card
  to open that step.
- **Ask the assistant** "Where is the memory going?": every step it opens
  starts with a ✦ *Why I opened this step* prelude (click to collapse). In the
  grand view, hover a card to read it.
- **Notes and findings:** *✎ note* on a step, and ★ to promote one. Each
  investigation's one-to-two-line summary in the grand view is rewritten from
  its findings.
- **Right-click** anything clickable: *Open it in a new investigation*, or
  *Attach to my next message*.
- **Assistant:** *Where is the memory going?*, *Why are bitmaps growing?*,
  *Did v1.4.3-rc1 fix it?* (it opens a new investigation for a new question),
  *Tidy up and summarise*.
- **⌘Z** undoes any change, and ⌂ goes back to the start page.

## Core model (v4)

| Concept | What it is |
|---|---|
| **Session** | Opened traces plus investigations; auto-named; description kept current by the assistant |
| **Snapshot** | Process × timestamp × trace (`T1 #6 · 2:10`) |
| **Scope** | Process + A + optional B, per investigation |
| **Investigation** | Title (automatic until renamed), status, scope, a path of steps, a conversation |
| **Step** | `{kind, arg}` + notes. It shows cards and offers options (*go deeper*). Its siblings are its alternatives. |
| **Version** | The previous steps kept when you take a different option from an earlier step |

## Canvas tools: the contract (v4)

| Tool | Returns to the agent | Effect |
|---|---|---|
| `go(from_step, kind, arg, why)` / `go(path)` | step id, compact summaries of its cards, its options | takes a step (or walks a path); replaces the steps below, keeping them as a version. `why` (required for the agent) becomes the step's *Why I opened this step* prelude |
| `options(step)` | the sidebar's *go deeper* list, with metrics and Δ | — |
| `read_card(step, card, {page})` | more rows | — |
| `note(step, text, finding?)` | id | a note or finding on a step |
| `set_scope(a, b?, process?)` | — | every step of the investigation |
| `fold(steps)` / `tidy()` | — | folds and writes the summary; never deletes human notes |
| `new_investigation(from_step?, title)` | id | copies the steps down to `from_step` |
| `describe_session(text)` | — | the session summary (grand view) |
| `set_status` / `set_title`, `run_query(sql)` | — | — |

```
memscope go --from s3 class android.graphics.Bitmap --why "Bitmap retains 300 MB, ×7.6 since #1"
memscope options s3
memscope note s5 --finding "All 1,214 bitmaps share one path…"
memscope scope --a T2#6 --b T1#6
memscope inv new --from s2 --title "Bitmaps retained by ImageCache"
```

## Files

| File | |
|---|---|
| `index.html`, `session.css`, `js/session.js` | **v4**: start page, session, snapshots, steps, sidebar, grand view, assistant |
| `zoom.html`, `canvas.css`, `js/canvas.js` | v3 zoom canvas (`canvas.css` is also used by v4) |
| `notebook.html`, `js/app.js`, `js/agent.js` | v2 notebook (leads & trails) |
| `js/data.js` | mock data: dumps, smaps, classes, objects, native callsites, GC paths. v4 derives the second trace and the media process from it. |
| `js/widgets.js` | v2/v3 widget registry. v4 uses only its DOM helpers. |
| `style.css` | perfetto.dev / Memscope visual language (shared) |

## Open questions

See VISION.md §11. The main ones:
- trees of investigations;
- scope per investigation or per step;
- bringing back v3's Jump (⌘K);
- whether every filter is a step.
