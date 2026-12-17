# Agentic Memscope: mock

A standalone, no-build prototype of the agentic Memscope canvas. It's plain
HTML and JS with canned data and a scripted agent. There is no trace processor
and no LLM. It exists to iterate quickly on the UX.

```
open memscope-mock/index.html          # loads a pre-explored investigation
open memscope-mock/index.html?empty    # starts from a freshly loaded trace
```

The left sidebar sets the agent speed: 1×, 3×, or ⚡ (instant).

The product vision, and the reasoning behind each design choice, are in
[VISION.md](VISION.md).

## The product in one paragraph

The user is an **app developer** with a **pre-recorded trace** of their app.
Live recording is out of scope for now and will be a separate experience. The
UI is a **canvas**, not a chat sidebar. The conversation and the data widgets
are interleaved like a notebook. The assistant *paints* the canvas by calling
widget tools instead of running opaque SQL, so you can always see what it
looked at and take over. Investigations are **trees, not threads**: you can
fork at any turn, edit any widget (which forks implicitly), and send
sub-agents down several leads in parallel. Conclusions from every branch
collect in a shared **findings ledger**, which is also the report.

## What to try

- **Read the main line.** The overview turn shows plan, widgets, collapsed
  "looked-at" chips, a finding and a leads card. Citations like `w3` highlight
  their widget on hover. Yellow citations point into another branch.
- **Investigation tree (left).** Click any row to jump to that branch. Hover a
  row and click ⑂ to fork from it.
- **Map** (top right, or ◫ in the sidebar): a zoomed-out 2D view of all
  branches, with their status and key finding.
- **New investigation → "Why is com.example.app using so much memory?"**: watch
  the assistant stream, then press **Fork all & run in parallel**.
- **Right-click table rows, flamegraph frames and path nodes** to get *Show
  objects*, *Trend across dumps*, *Path to GC root*, *Use as context*, and
  *Fork & ask about this…*.
- **Click a param chip** on any cell (e.g. `cls`, `dump`, `sort`). This
  creates a new version of the cell (`w5.2`) on a new branch, and the
  original stays in its own branch.
- **Type `/`** in the composer: the same widget catalogue the assistant uses,
  for adding cells yourself.
- **Cell footer:** *SQL* shows provenance, *What the assistant read* shows the
  compact text the tool returned to the agent, and *CLI* shows the same call
  from a terminal agent.
- **Click a dump on the composition chart**, or use the scope selector: it
  re-scopes every widget whose `dump` is `scope`. Widgets pinned to a dump
  keep their value.
- **Findings ledger (right).** *Export report* builds a markdown report from
  the ledger.
- **Ask "compare…"** to see the `ask_user` question card.

## Core model

| Concept | What it is |
|---|---|
| **Widget** | An immutable typed spec `{id, kind, params}`. The same spec is the agent's tool arguments, the human's insert form (`/` palette, param chips) and the persisted cell. |
| **Node (turn)** | A prompt plus everything it produced, or a batch of cells the human added. |
| **Branch** | A node with `branch: {title, status}` starts a lane. Status is *open*, *confirmed* or *dead end*. |
| **Path** | Root → current tip. It is the agent's context and what the canvas shows. Forks share their prefix, which maps naturally onto prompt caching. |
| **Scope** | Process plus dump, inherited down the path. Widgets either follow it (`dump=scope`) or are pinned (`dump=3`). |
| **Ledger** | Findings promoted out of their branch. It is the only state shared across branches, and it doubles as the report. |

Human edits: changing a widget param **creates a new version of that cell in
place and an implicit branch**. The original turn stays as a sibling. View-only
changes (sort, expand, scroll) do not fork.

## Canvas tools: the contract

These are the verbs the agent gets. `js/agent.js` drives the canvas through
exactly these (as `ctx.*`), and the human UI uses the same primitives.

| Tool | Returns to the agent | Renders |
|---|---|---|
| `show_view(kind, params)` | compact summary of the data shown, plus a widget id | explorer widget (classes, objects, flamegraph, smaps…) |
| `present(kind, params \| data)` | summary + id | chart or card (breakdown, ranked, trend, histogram, treemap, kpis) |
| `read_widget(id, {sort, page, filter})` | more rows of an existing widget | highlights the rows being read |
| `finding(claim, evidence[], confidence, status, fix?)` | id | finding card; promotes to the ledger |
| `propose_leads(leads[])` | — | leads card with Fork / Fork all |
| `ask_user(question, options[])` | the chosen option | question card |
| `set_branch_status(status)` / `set_branch_title(t)` | — | tree + banner |
| `run_query(sql)` | rows | a visible **Query** cell (escape hatch, never hidden) |
| `get_selection()` | what the human selected / right-clicked | — |

The mock does not exercise `read_widget` and `get_selection` as agent calls
(selection is attached to the prompt instead).

Key design rule: **showing is reading**. Every view tool returns the data the
widget displays, so the cheapest way for the agent to get data is also the
visible one, and nothing the agent sees is hidden from the human.

### Same tools from a terminal agent

When the user brings their own agent (Claude Code, Gemini CLI…), the skill
calls a CLI that drives a Memscope tab attached over a websocket:

```
memscope canvas add java_objects --cls=android.graphics.Bitmap --dump=scope --branch=n7
memscope canvas read w5 --sort=native_size --page=2
memscope canvas finding --claim "…" --evidence w5,w6 --status confirmed
memscope canvas fork --from n3 --title "Native tile buffers"
```

The tool surface is identical across hosts, so the skill stays single-source.

## Skill integration (proposal)

This builds on the existing `ai/skills/perfetto` adapter mechanism
(`environment-references/*.md` declares `provides:`, workflows declare
`requires:`):

1. **A new host adapter, `environment-references/canvas.md`**, with
   `provides: [query, canvas]`. It tells the agent to prefer views over raw
   SQL, to cite a widget id for every number, and to put conclusions in
   `finding`.
2. **A new `views/` folder in the skill**, with one entry per view: a param
   schema, a `.sql` implementation and a `present:` hint. On the canvas host
   each view is a widget. On the CLI host the same `.sql` runs and prints CSV.
   Workflows (`heap_dump.md` etc.) say "open the *retention hotspots* view",
   not "run this SQL", so they work on both hosts.
3. **Existing scripts** (`triage_*.sql`) gain a `present:` hint so
   `run_skill_sql` paints automatically on the canvas.
4. **Evals** add a "canvas hygiene" score: the share of claims that cite a
   widget, and views vs. raw queries.

## Files

| File | |
|---|---|
| `js/data.js` | mock trace: 6 dumps, smaps, heap classes and objects, native callsites, GC paths |
| `js/widgets.js` | widget registry: params schema, SQL, data, agent summary, renderer |
| `js/agent.js` | scripted agent (overview, 4 leads, summary, compare, smaps…) + router |
| `js/app.js` | state, branching tree, canvas, ledger, map, composer, palette |
| `style.css` | perfetto.dev / Memscope visual language |

## Open questions to iterate on

- **Ledger policy.** The assistant currently auto-pins confirmed and
  ruled-out findings, and the human can unpin. Alternative: only humans
  promote.
- **Merging branches.** Today the ledger is the only cross-branch channel,
  plus citations into other branches. Do we also need explicit "merge this
  widget into here"?
- **Map vs. rail.** The rail is always present and the map is a zoom-out. Is
  the map useful enough to keep?
- **When an exploration widget becomes a chip.** The agent decides with
  `collapsed`. Should the UI decide from whether the widget is cited?
- **Re-recording with more detail** (future milestone): a "record proposal"
  card that sends the user to the live experience and brings the new trace
  back as a second scope.
