# Agentic Memscope: product vision

*Status: draft, December 2026. Fourth revision: a restart from first
principles. The app opens on a choice between a live device and opening
traces. Data is organized around processes and snapshots. A canvas is a path
of steps. The sidebar lists the investigations, then the current one's steps,
then where you can go next and the alternatives. A grand view shows the
whole session. The third revision had
already decoupled the conversation from the canvas; that still holds. This
file summarizes the design discussion behind the `memscope-mock/` prototype.
README.md explains how to run the mock and lists the tool contract. This file
explains **what** we are building and **why** each choice was made.*

---

## In one paragraph

Agentic Memscope is a **canvas for investigating an app's memory**. You
start by opening one or more traces, which creates a **session** named after
them. The data is a set of **snapshots**: a process at a timestamp, from one
of the traces. Comparing two snapshots works the same way whether they come
from one trace or two. A session holds a flat list of **investigations**. Each investigation has a **canvas**: a curated set of data
views and notes that a human reads top to bottom. The canvas is organized as a
**path of steps**: *Overview › Java memory › Classes › Class Bitmap › Bitmap
0x12c4a040*. Each step is one page of views and notes about one thing. You
take the next step by clicking something on the canvas, or by picking it in
the sidebar. The sidebar lists the steps, where you can **go deeper** from the
step you are reading, and its **alternatives** (Native memory instead of Java
memory). A **grand view** shows every investigation and every step visited on
one screen. The **conversation** with the AI agent is a few lines at
the bottom of the screen. It drives the canvas but isn't part of it. The
agent's job is to build the same canvas a human would and keep it tidy, like a
custom dashboard for this one investigation.

The short version: **the canvas is the record, the conversation is scratch,
and depth is the organizing axis.**

---

## 1. Who it's for, and what it isn't

| Decision | Choice | Why |
|---|---|---|
| Primary user | **The app developer**: "why is *my app* using so much memory, and what do I fix?" | This is the largest audience and the most actionable question. It also gives every view a natural default scope (one process). System-wide memory analysis is a different product with different defaults, and it will be a separate tool. |
| Input | **The start page offers "Connect to a live device" or "Open one or more traces"**; v1 builds only the second | Live recording is its own experience, with its own UX, and it hands traces over to the same session. Opening traces always starts a new session, auto-named from the files and timestamps. |
| Unit of data | **Snapshots** (process × timestamp × trace), not traces | One trace already holds several snapshots, so "one trace or two" stops mattering. Diffing or aggregating snapshots works the same whether they come from the same trace or from two. |
| Agent placement | **A short conversation strip under the canvas**, not a sidebar and not interleaved with the data | Conversations with an agent are organic and messy. Interleaving them with the data (the v2 notebook) made the canvas a transcript. Keeping them apart lets the canvas be a clean artifact. See P1. |
| Agent host | **Two modes, one skill**: the in-UI agent and the user's own CLI agent | See §6. |
| Design order | **Manual first** | If building the canvas by hand is good, the agent only needs to use the same moves. See P4. |

**Explicitly out of scope for v1:** live capture, live monitors and
system-wide views.

---

## 2. The ethos: principles behind every choice

These are the rules we apply when a new design question comes up.

### P1. The canvas is the record; the conversation is scratch

The canvas is what you share, come back to tomorrow, and paste into a bug. The
conversation is how you got some of it done. It stays in its own strip at the
bottom (the last reply plus an input), with the full history one click away
but never inline. Agent replies point **into** the canvas ("zoomed into
`L2 Bitmap`") instead of repeating it.

*Why:* in the v2 notebook, every exchange added prose between the views, and
the canvas became a log of how the conversation went rather than a picture of
what we know. Separating the two lets the canvas be organized by meaning
(P2), while the conversation stays as loose as conversations are.

**The one piece of reasoning that does belong on the canvas is why a step was
taken.** When the assistant opens a step, it writes a short **prelude** at the
top of that step's card: *"why I opened this step"* (for example, "native is
+460 MB of the +542 MB growth: I start where the growth is"). Scrolling up and
down the canvas then reads as an argument, with each page saying why it is
there. The prelude is collapsible (it folds to one line), it belongs to the
step and not to the chat, and the grand view shows it only on hover, so the
map stays clean. The rest of the conversation stays scratch.

### P2. Depth is the organizing axis: zoom in, leave breadcrumbs

Old memory tools have a sidebar of sections (Native, Java, Objects, Classes,
Maps) that you jump between, and nothing remembers how you got anywhere. In
Memscope you **go one step deeper** from where you are, and every step stays
on the canvas as a breadcrumb: *Overview › Native memory › Flamegraph ›
TileRenderer::render › #1234 allocBuffer*.

- **Every step is reachable from the one above it**, in two equivalent ways:
  click a row, frame, card or tile on the canvas, or pick it in the sidebar's
  *go deeper* list. The sidebar and the canvas show the same options.
- **Each step also has alternatives**: its siblings, the other options of the
  step above it. Native memory is the alternative to Java memory, and
  `Class byte[]` is the alternative to `Class Bitmap`.
- **Notes widen a step.** You add notes and findings to the step they are
  about, so the canvas stays ordered by subject, not by time.

*Why:* this reconciles the two instincts that clashed: "a canvas where you
keep adding things" and "zooming in and leaving breadcrumbs". The canvas *is*
the breadcrumb trail, unrolled vertically, so you can read the whole
investigation top to bottom. The old sidebar sections become the first
options under Overview, so nothing you could reach before is lost.

### P3. Evidence over assertion

Conclusions are **findings**: notes promoted with ★, which live on the step
whose cards back them. The investigation summary lists every finding with a
link to its step. The grand view shows findings under their steps, and the
session description collects them all. Agent-written text is marked ✦.

*Why:* a developer will change code based on these findings. Putting a
finding next to its evidence makes "show me why" a scroll, not a search.

### P4. Human/agent symmetry, designed manual-first

The human and the agent use **the same operations**: go to a step, note,
promote a finding, fold, set the scope, open a new investigation. The agent's changes appear exactly like
the human's, with a ✦ badge, and they can be undone. We design each gesture
for the human first and then expose it as an agent verb.

*Why:* if the manual experience is good, the agent experience is mostly a
matter of calling the same operations. If the human couldn't build the canvas
without the agent, the canvas would only be a chat rendering.

### P5. A step is a typed spec

A step is `{kind, arg}`, for example `{kind: 'class', arg:
'android.graphics.Bitmap'}`. Each step kind defines three things: the
**cards** it shows (views such as tables, trends and flamegraphs), its
**options** (the steps you can take from it), and a one-line **metric** for
its folded form. Every card renders the investigation's **scope**: snapshot
A, optionally compared with snapshot B.

*Why:* one serializable shape serves as the agent's tool argument
(`go(from, kind, arg)`), the human's sidebar, the saved state and the CLI.
Because options are data, the sidebar, the clickable canvas and the agent all
agree on where you can go next.

### P6. One structure the user can hold: investigations and a path of steps

- **Investigations are flat.** An investigation can remember where it was
  copied from, but it has no parent.
- **A canvas is one path of steps**, from Overview down.
- **The path forks only like browser history does.** Taking a different
  option from an earlier step replaces the steps below it. The old steps are
  kept as a **version** (`‹ 1/2 ›` on the connector, ⑂ in the sidebar).
- **The tree exists, but it is drawn in only one place:** the grand view (§8).

*Why:* nobody can keep two graphs in their head. Day to day you see one
path, while the grand view answers "what have we tried so far?" for the
whole session.

### P7. One skill, any host

The agent's knowledge lives in the skills under `ai/`. Whether the agent runs
in the UI or in Claude Code or Gemini CLI, it calls the same verbs with the
same arguments.

*Why:* duplicating skills per host guarantees they drift.

### P8. Restraint

The canvas must stay readable at depth 5. Every new step starts at the top
of the page, and earlier steps stay expanded until the user folds them. The agent writes short notes, and the "tidy up" verb folds,
orders and summarizes but never deletes human work.

*Why:* a canvas nobody can read is worse than a chat. Density is a product
decision.

---

## 3. The model

| Concept | What it is | Why it's shaped this way |
|---|---|---|
| **Session** | Opened traces plus a flat list of investigations. Auto-named from the files (`com.example.app · v1.4.2 vs v1.4.3-rc1`), with a description the assistant keeps current in the background. | The workspace you open, and the unit of sharing. |
| **Trace** | A recorded file (`T1`, `T2`). | Mostly a label on snapshots. |
| **Process** | An app process (`com.example.app`, `com.example.app:media`). | The app developer thinks in processes, not files. |
| **Snapshot** | A process at a timestamp, in one trace (`T1 #6 · 2:10`). | The unit of data. One trace can hold several snapshots. |
| **Scope** | Process + snapshot **A** + optional snapshot **B** to compare with. It is set per investigation, from the header or by clicking the snapshots timeline (click for A, shift-click for B). | "Compare" is one gesture, whether B is from the same trace or another one. |
| **Investigation** | Title (automatic until you rename it), status, scope, origin, a path of steps, and a conversation. | One question. |
| **Step** | `{kind, arg}` plus its notes and, when the assistant took it, a **why** (the prelude). It shows cards and offers options. | One page of the zoom-in. |
| **Options** | The steps reachable from a step: the sidebar's *go deeper* list, and the clickable things on the canvas. | One source for the canvas, the sidebar and the agent. |
| **Alternatives** | The siblings of the step in focus. | "What else could I have looked at here?" |
| **Version** | A sibling path kept when you went somewhere else from an earlier step. | Browser history: nothing is lost. |
| **Canvas** | The summary (text plus findings) followed by the steps. Earlier steps stay expanded; you fold one with ▴ (or ask the assistant to tidy up). | The artifact a human reads. |
| **Conversation** | A few lines under the canvas. | Scratch (P1). |
| **Grand view** | Every investigation and every step visited, as trees, full-screen. | The map of the state of affairs. |

## 4. Steps and their cards

| Step | Cards | Options (go deeper) |
|---|---|---|
| Overview | Same first section as the Memscope plugin: a compact **snapshot timeline** (one row per trace: RSS + swap curve over the snapshot markers), the **billboard** (peak RSS, memory Δ, trend), the **Memory Breakdown** treemap (resident + swap → anonymous / file-backed / graphics, drilling into native callsites and Java classes), then **Composition over time** (stacked areas) with *where the growth went* | Native memory, Java memory, Graphics, Code, Stacks, Other, Memory maps |
| Java memory | As in the plugin's Java section: billboard (heap, live objects, classes, registered native, ART overhead), heap reachability, **top classes by retained size, by instance count and by shallow size**, **largest objects by retained size**, entry tiles | Classes, Dominators, Bitmaps |
| Native memory | Native KPIs, unreleased by thread, entry tiles | Flamegraph, Allocation sites, Libraries |
| Classes / Dominators | Classes table (with Δ columns when B is set) | `Class X` |
| Bitmaps | Bitmaps by dimensions | Class Bitmap |
| Class X | Retained over time (one line per trace), objects table | *Who retains X*, `Object 0x…` |
| Object | Fields and references, path to GC root | Referrer classes |
| Flamegraph / Function | Flamegraph (pivoted on the function); callstacks under it | Functions, `#callstack` |
| Allocation sites / Library | Callstacks table | `#callstack` |
| Callstack | Unreleased over time, allocation sizes, the stack | Functions in the stack |
| Memory maps (category) | Mappings table | — |

When B is set, every card shows a Δ: table columns, KPI deltas, and a second,
dashed line for B's trace on trend charts. The reasoning widgets from v2
(plan card, leads card, question card) belong to the conversation strip,
because they describe the conversation rather than the data.

## 5. Building the canvas by hand

This is the experience we designed first.

1. **Start page.** It offers *Connect to a live device* (later) or *Open one
   or more traces*. Opening traces starts a new session, named from the files
   and timestamps. The session starts with one investigation at **Overview**,
   scoped to the last snapshot vs. the first.
2. **Overview.** It deliberately looks like the Memscope plugin's overview,
   so the new product starts from what people already know. A compact snapshot
   timeline sits on top: one row per trace, an RSS + swap curve over the
   snapshot markers. Click to look at a snapshot (A); shift-click or drag
   across to compare (B), from the same trace or the other one. Below it: the
   billboard, the **Memory Breakdown** treemap (click a block to zoom in; a
   leaf or *Open …* takes the step) and **Composition over time**.
3. **Go deeper by clicking** a card, row, frame or tile, **or by picking** in
   the sidebar's *go deeper* list. A connector says what you went to and from
   which step, and the parent highlights what you picked.
4. **Change your mind** with *alternatives* in the sidebar, or by clicking
   something else on an earlier step. The steps below are replaced and kept as
   a version, and a toast offers *Switch back* or *Undo*.
5. **The step in focus** is the one you are reading: it follows your scroll,
   or the step you clicked in the sidebar or the breadcrumb. The sidebar's
   *go deeper* and *alternatives* lists are always relative to it.
6. **Fold, only when you ask.** Earlier steps stay expanded, so scrolling up
   reads the whole path. ▴ on a step (or its ⋯ menu) folds it to one line
   (name, key number, what you picked under it); click the line to expand it.
   *Tidy up* asks the assistant to fold for you.
7. **Write.** *✎ note* on any step; ★ promotes a note to a finding, and the
   investigation summary lists every finding.
8. **Branch.** Right-click anything and choose *Open it in a new
   investigation*, or use *Copy the steps down to here…* from a step's ⋯ menu.
9. **Grand view** (a small button in the sidebar) to see everything at once, and **⌘Z** to undo.

## 6. Two agent modes, one tool surface

### In-UI agent
It is built on **Intelletto's scaffolding** (model plumbing, tool loop,
skills bundle). Its UX is the conversation strip: one line for the last
reply, suggestion chips, and a history drawer. Right-click *Attach to my next
message* sends a row along with your question.

### Bring your own agent
The developer uses Claude Code, Gemini CLI or another agent. The skill's tools
call a **`memscope` command-line tool**, which drives a Memscope tab attached
over a websocket (the wiring is still to be designed):

```
memscope go --from s3 class android.graphics.Bitmap --why "Bitmap retains 300 MB, ×7.6 since #1"
memscope go --path "native > flamegraph > function:mandel::TileRenderer::render"
memscope options s3                    # what "go deeper" offers, with metrics
memscope read s4/instances --page 2
memscope note s5 --finding "All 1,214 bitmaps share one path…"
memscope scope --a T2#6 --b T1#6
memscope fold s0 s1
memscope inv new --from s2 --title "Bitmaps retained by ImageCache"
memscope session describe "…"          # the background session summary
```

### The verbs

`go` (from a step, or a whole path), `options`, `read_card`, `note`
(`--finding`), `set_scope`, `fold`, `tidy`, `new_investigation`,
`set_status` / `set_title`, `describe_session`, `run_query`.

**Showing is still reading.** `go` returns compact summaries of the new
step's cards, and its options with their metrics, so walking the canvas is
the agent's cheapest way to read the data. `options` is the same list the
human sees in the sidebar.

*Why about ten generic verbs instead of one tool per widget:* a small, stable
tool surface is easier for models to use well. The catalogue grows through
subject kinds and view kinds (data), not tools (API).

---

## 7. Making the skill paint instead of query

The proposal extends the `ai/skills/perfetto` adapter mechanism:

1. **A host adapter, `environment-references/canvas.md`**, with
   `provides: [query, canvas]`. Its rules:
   - Walk steps rather than run raw SQL.
   - Put a finding on the step that has its evidence.
   - Open a new investigation for a new question.
   - Reply in one or two sentences that point at steps.
   - Keep the session description current.
2. **A `steps/` layer.** One entry per step kind: its cards (each a `.sql`
   plus a `present:` hint) and its options query. On the canvas host a step
   is a page. On the CLI host without a UI, the same SQL prints CSV.
3. **Workflows written as step paths**, for example "Overview → Java memory
   → Classes (by Δ) → top class → its biggest object", rather than as SQL
   scripts.
4. **A "canvas hygiene" eval** that measures:
   - findings placed with their evidence;
   - steps vs. raw queries;
   - reply length;
   - one question per investigation;
   - steps the agent opened and never used.

---

## 8. Navigation

| Element | What it does |
|---|---|
| **Start page** | Live device (later) or open traces, plus recent sessions. |
| **Sidebar** | Three flat sections, no nesting. **Investigations**: one line each (status, title, ★ findings, step count), the current one highlighted, at most five, then *… N more investigations*, which opens the grand view; a small **⊞ Grand view** button and **+** (new) in the header. **Current investigation**: its steps (focus highlighted; ⑂ marks steps with versions). Then, after some space, **Go deeper from** the focus (options with Δ vs B) and **Alternatives to** the focus (siblings; ⑂ = visited). Long lists show 6 and *+ N more*. |
| **Header** | Investigation title and status, plus the scope: process, A, and *vs B*. |
| **Breadcrumb** | The same steps as the sidebar, horizontally. It follows the focus. |
| **Canvas** | The summary, then one section per step on a numbered spine, with connectors that show versions (`‹ 1/2 ›`). Steps the assistant took start with a collapsible ✦ *Why I opened this step* prelude. |
| **Grand view** | Full screen: session title, counts and traces, then **one full-width section per investigation**: its title and scope, a one-to-two-line summary written by the assistant, and a horizontally scrolling **tree of step cards joined by wires**, left to right (as Lat's *Full path*). The current path runs along the top row; versions you left branch off below it, dashed. Cards show the kind, the step, its key number or finding, and ✦ / ✎ / ⑂ marks. Click any card to open that step. |
| **Conversation strip** | The last reply, suggestion chips, input and history. |

The browser metaphor still covers every action:

| Browser | Memscope |
|---|---|
| Click a link | Go deeper: click on the canvas, or pick in the sidebar |
| Back, then click something else | An alternative: the steps below are replaced and kept as a version |
| Open in new tab | *Open it in a new investigation* |
| History | The grand view |

## 9. Risks and mitigations

| Risk | Mitigation |
|---|---|
| **Sideways questions** ("compare Bitmap with byte[]") don't fit one path | Use alternatives (versions), two investigations, or the grand view to see both. |
| **Long option lists** (hundreds of classes) | Sort options by Δ vs B, show 6 and *+ N more*. A filter box is next. |
| **Deep paths get long** | Each step starts at the top of the page; fold steps by hand or with *tidy up*; the breadcrumb and the sidebar steps. |
| **The focus moves while you scroll**, so the sidebar changes under you | Focus follows only scrolls you make yourself; clicks and the assistant set it explicitly. |
| **The agent's tidying removes something you cared about** | `tidy` folds and summarizes but never deletes human notes. Everything can be undone. |
| **Hidden versions** | `‹ 1/2 ›` on the connector, ⑂ in the sidebar and breadcrumb, and the grand view. |
| **Mode drift** between UI and CLI agents | One verb set and one skill. |

---

## 10. Future milestones

- **Live device**: the start page's other option. Recordings join the
  session as new traces.
- **Re-record with more detail.** When a trace can't answer a question, the
  agent proposes a recording config, and the new trace joins the session.
- **Aggregating snapshots** (the average over #2–#6), next to comparing two.
- **Parallel investigations by the agent**: one sub-agent per investigation.
- **System-wide memory**, as a separate tool that can share cards.

---

## 11. Open questions

- **Should investigations ever be a tree?** Today they are flat and only
  remember their origin. The grand view would show a tree easily.
- **Scope per investigation or per step?** v4 has one scope per
  investigation. v3 let a level override it for the levels below.
- **Jump.** v3 had ⌘K to jump anywhere while still filling in the steps in
  between. Should v4 bring it back next to the sidebar?
- **Is every filter a step?** v4 treats picking and narrowing as steps, and
  sort and expand as view state. Time-range brushing is the unclear case.
- **Findings policy.** Should the agent be able to promote findings itself, or
  only propose them?
- **Where do plan, question and leads cards live** now that the conversation
  is a strip?

---

## Appendix: decision log

| # | Question | Decision | Decided by |
|---|---|---|---|
| 1 | Primary user | App developer. System-wide goes to a separate tool. | User |
| 2 | Live vs. post-hoc | Post-hoc only. The re-record loop is a future milestone. | User |
| 3 | Where the agent runs | Both: an in-UI agent on Intelletto's scaffolding and a BYO agent through a `memscope` CLI over a websocket | User |
| 4 | Navigation | ~~Tree rail + Map~~ → ~~flat leads + linear trail~~ → flat **investigations** + one **zoom path** per canvas, with browser-style versions | User (revised twice) |
| 5 | Human param edits | ~~Version in place + implicit branch~~ → narrowing zooms (a new level). Lenses (sort, dump) change in place. | User (revised) |
| 5b | Data graph vs. conversation graph | One structure only | User |
| 6 | Agent tool surface | About ten generic verbs. Views and subjects are kinds, not tools. | Proposed |
| 7 | Skill integration | `canvas.md` adapter, `views/` layer with `subject:`, hygiene eval | Proposed |
| 8 | Findings promotion | Notes promoted with ★, collected in the summary. Agent promotion still open. | Open |
| 9 | ~~Findings tab~~ | Superseded: findings live at their level and in the canvas summary | Superseded by 10 |
| 10 | Conversation vs. canvas | **Decoupled.** Session → investigations → canvas (views + text); the conversation is a few lines at the bottom, ephemeral | User |
| 11 | Design order | Manual canvas building first, the agent second | User |
| 12 | Canvas organization | ~~Zoom levels with "+ view"~~ → a path of steps; every step reachable by clicking on the canvas or from the sidebar | User (revised) |
| 13 | Old Memscope sidebar sections | Become the options under Overview (v3's Jump is not in v4) | Proposed |
| 14 | Start of the app | A start page with *Connect to a live device* (later) and *Open one or more traces*. Opening traces creates an auto-named session. | User |
| 15 | Unit of data | Processes, snapshots and timestamps; traces are a label. Same experience whether the two snapshots compared come from one trace or two. | User |
| 16 | Sidebar | ~~Session summary, investigations, current investigation~~ → three flat sections: investigations (max 5, then *more* → grand view), current investigation's steps, go deeper + alternatives. Grand view is a small button. | User (revised) |
| 17 | Grand view | Full-width section per investigation: AI summary + horizontal tree of step cards with wires (Lat's *Full path*) | User (revised) |
| 18 | Scope granularity | Per investigation (A, optional B). v3's per-level dump is dropped for simplicity. | Proposed |
| 19 | Overview and Java memory | Match the Memscope plugin (snapshot timeline, billboard, Memory Breakdown treemap, composition over time; Java billboard, reachability, top-classes and largest-objects tables), so the new product starts from the familiar pages | User |
| 20 | Agent reasoning on the canvas | Each step the assistant opens carries a short, collapsible *why I opened this step* prelude at the top of its card; hidden in the grand view except on hover. The rest of the conversation stays scratch. | User |

