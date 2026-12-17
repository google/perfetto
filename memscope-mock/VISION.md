# Agentic Memscope: product vision

*Status: draft, December 2026. This summarizes the design discussion behind
the `memscope-mock/` prototype. README.md says how to run the mock and lists
the tool contract. This file explains **what** we are building and **why**
each choice was made.*

---

## In one paragraph

Agentic Memscope is a **canvas for investigating an app's memory**. The app
developer asks a question about a pre-recorded trace, and an AI agent answers
by **painting the canvas**: it adds tables, flamegraphs, charts and finding
cards next to its prose, like a Jupyter notebook that an agent writes. Every
widget the agent adds is one the human could have added, and the human can
edit or extend it. Investigations are not linear chats. They are **trees**: you
can fork at any point, send the agent down several leads in parallel, and
backtrack without losing anything. Conclusions from every branch collect in a
shared **findings ledger**, which is also the report you hand to your team.

The short version: **the UI is the canvas, the agent is the artist, the human
is the art director.**

---

## 1. Who it's for, and what it isn't

| Decision | Choice | Why |
|---|---|---|
| Primary user | **The app developer**: "why is *my app* using so much memory, and what do I fix?" | This is the largest audience and the most actionable question. It also gives every widget a natural default scope (one process). System-wide memory analysis ("where is every page on the device?") is a different product with different defaults, and it will be a separate tool. |
| Input | **A pre-recorded trace only** | Live recording is its own experience, with its own UX (device connection, configs, repro steps). Mixing the two would blur both. Starting from a finished trace keeps the investigation reproducible and shareable. |
| Agent placement | **Blended into the canvas, not a sidebar** | A sidebar makes the data secondary to the chat and hides what the agent looked at. On a canvas, the evidence and the conversation are the same artifact. |
| Agent host | **Two modes, one skill**: the in-UI agent and the user's own CLI agent | See §6. |

**Explicitly out of scope for v1:** live capture, live monitors, repro
checklists, and system-wide views. The "re-record with more detail" feedback
loop is a **future milestone** (see §10).

---

## 2. The ethos: principles behind every choice

These are the rules we apply when a new design question comes up.

### P1. Showing is reading

When the agent opens a widget, the tool call **returns the data that the
widget displays** (top rows, totals, a widget id like `w7`). Showing data is
therefore the agent's *cheapest* way to read it.

*Why:* if a widget tool only returned "OK, rendered", the agent would also run
SQL to see the numbers, and the canvas would become decoration that drifts
from what the agent actually reasoned about. Making the visible path also the
cheapest one keeps the agent's view and the human's view the same by
construction, instead of by prompt discipline.

### P2. Nothing the agent does is hidden

Every tool call leaves a trace on the canvas. Raw SQL is still allowed as an
escape hatch, but it renders as a visible **Query cell**. Widgets the agent
only glanced at collapse to a one-line chip ("▸ Looked at Java classes:
Bitmap 268 MB, byte[] 64 MB…") rather than disappearing.

*Why:* the most common complaint about AI analysis is "what did it actually
look at?" Trust comes from being able to audit the path, not just the answer.
Collapsing rather than hiding keeps the canvas readable without losing that
audit.

### P3. Evidence over assertion

Every number the agent states cites a widget (`[w5]`). Conclusions go into
**finding cards** with explicit evidence and status (confirmed, refuted,
hypothesis). Claims without evidence look visibly different.

*Why:* for memory work, "measured" and "inferred" must never blur. A developer
will change code based on these findings, so each one must trace back to data
they can open and check.

### P4. Human/agent symmetry

The human uses **the same primitives** as the agent. The `/` palette, the
right-click actions and the param chips all create exactly the cells the agent
would create. The agent sees the human's edits on its next turn.

*Why:* if humans and agents had different vocabularies, the human could only
comment on the agent's work, not take it over. Symmetry means you can grab the
pen at any moment, and the agent can continue from wherever you left off. It
also halves the design surface: one catalogue, one schema, one renderer.

### P5. A widget is a typed, immutable spec

A widget is `{id, kind, params}`, for example
`{kind: 'java_objects', cls: 'android.graphics.Bitmap', dump: 'scope'}`. The
same spec serves as:

1. the **agent's tool arguments** (its schema is the tool schema),
2. the **human's insert form** (generated from that schema),
3. the **persisted cell** (what gets saved, forked, shared and replayed).

*Why:* this is the structure that makes everything else fall out cheaply.
Symmetry (P4), branching (P6), CLI parity (§6) and provenance (the SQL
footer) all follow from one serializable shape. It also mirrors the
`MemoryView` union that Memscope's route already uses, so it builds on the
existing code instead of starting fresh.

### P6. Investigations are trees, not threads

Real investigations backtrack and fork constantly: "Is it bitmaps? Native? Or
just GC churn?" The model treats this as a first-class concern rather than
something bolted on.

*Why:* in a linear chat, every dead end pollutes the context and every
alternative means scrolling back or starting over. A tree lets you follow a
lead without fear, because you can always come back. It also lets the agent
explore leads **in parallel**.

### P7. One skill, any host

The agent's knowledge (how to investigate memory) lives in one place: the
skills under `ai/`. Whether the agent runs in the UI or in Claude Code or
Gemini CLI, it calls the same verbs with the same arguments.

*Why:* duplicating skills per host guarantees they drift. A developer who
prefers their own agent should get the same investigation quality as one using
the built-in agent.

### P8. Restraint

An agent can easily produce 25 widgets in a minute. The canvas has to stay
readable: exploration widgets collapse, presentation widgets stay expanded,
and findings are short.

*Why:* a canvas that nobody can read is worse than a chat. Density is a
product decision, not an afterthought.

---

## 3. The model

| Concept | What it is | Why it's shaped this way |
|---|---|---|
| **Widget** | An immutable `{id, kind, params}` spec (P5). Edits create a new version (`w5` → `w5.2`). | Immutability makes forking and replay safe. Old branches never change under you. |
| **Node (turn)** | One prompt plus everything it produced, or a batch of cells the human added. | This is the natural unit of "a step in the investigation". |
| **Branch** | A node that starts a new lane, with a **title** and a **status**: open, confirmed, dead end. | Status turns a tree of chats into a map of what's been ruled in and out. |
| **Path** | Root → current tip. It is what the canvas shows *and* the agent's context. | Forks share a prefix, which maps directly onto prompt caching. Forking is cheap. |
| **Scope** | Process plus dump, inherited down the path. Each widget either follows it (`dump=scope`) or is pinned (`dump=3`). | You can re-scope a whole branch with one click ("now show me dump 2"), while pinned comparisons stay stable. |
| **Findings ledger** | Findings promoted out of their branch. It is the **only state shared across branches**. | Branches stay independent, but conclusions (including "GC churn ruled out") reach every branch. The ledger also doubles as the exported report. |

---

## 4. The widget catalogue

Widgets come in four families. Each one has three common properties:
**provenance** (expand to see the SQL), **selection as context** (select rows
and ask about them), and **follow scope or pinned**.

**A. Scope and context.** These set what the canvas is about.
- Scope bar: process, dumps, and the branch's title and status.
- Composition over time: Memscope's main chart. Clicking a dump re-scopes the
  branch.

**B. Explorers.** These are Memscope's existing views as parametric widgets.
- Java: classes, objects, object inspector, path to GC root, dominators,
  flamegraph, bitmaps, strings and arrays.
- Native: callsite flamegraph or tree (filtered by library, unreleased only,
  time window), and the allocator breakdown.
- Memory maps: the smaps table with a category or mapping filter.
- Query cell: SQL plus results, the visible escape hatch.

**C. Presentation.** The agent uses these to *say* something.
- KPI tiles with deltas, horizontal **breakdown bars** (preferred over pies),
  stack-ranked lists, treemaps, size histograms.
- **Trend card**: one class or callsite across N dumps. This is the
  "is it a leak?" widget.
- Future candidates: diff and waterfall (A vs B), Sankey ("where did the growth
  go?"), class × dump heatmap.

**D. Reasoning and narrative.** These turn a notebook into an investigation.
- **Plan card**: the agent's next steps, ticked off as it goes, so you can
  steer before it spends 20 tool calls.
- **Finding card**: the claim, evidence chips, confidence, status, and an
  optional fix.
- **Leads card**: "3 leads → Fork / Fork all". This is the bridge to
  branching.
- **Question card** (`ask_user`): multiple choice, when the agent needs a
  decision from you.
- **Code pointer card**: from a class or callsite to the source code.
- **Human note**: free text that the agent also reads.

*Why so many presentation types:* the user specifically wanted stack-ranked
breakdowns, trend cards and treemaps. More importantly, presentation widgets
are where the agent *commits* to a story. Exploration widgets show what was
looked at, and presentation widgets show what it means.

---

## 5. Human agency

Can the human override cards, or create new ones without the AI? **Yes, with
the same primitives** (P4). There are four levels:

1. **View tweaks (ephemeral).** Sorting, scrolling and expanding don't create
   versions, and the agent isn't told about them.
2. **Parameter edits.** Changing a filter, class or dump through a param chip
   **creates a new version of the cell in place and an implicit branch** in
   the tree. The original turn stays as a sibling, and the agent gets the diff
   on its next turn.
   - *Why in place:* you're looking at the cell, so the answer should appear
     where you're looking, not at the bottom of the page.
   - *Why also branch:* the agent's later reasoning was based on the old
     parameters. Mutating history would make that reasoning silently wrong.
     The branch keeps both worlds honest, and costs the user nothing.
3. **Creation from interaction.** Right-click a row for *Show objects*,
   *Trend across dumps*, *Path to GC root*, *Use as context* or *Fork & ask
   about this*. This is where most of the value is, because nobody fills in a
   form.
4. **Creation from scratch.** Type `/` for the same catalogue the agent uses,
   with a form generated from each widget's schema.

Humans can also **edit the agent's conclusions**: unpin a finding or mark it
"This is wrong". The agent must treat a disputed finding as a strong signal and
not quietly assert it again.

---

## 6. Two agent modes, one tool surface

### In-UI agent
It is built on **Intelletto's scaffolding** (model plumbing, tool loop,
skills bundle), but with a different UX: no chat sidebar. The conversation
*is* the canvas.

### Bring your own agent
The developer uses Claude Code, Gemini CLI or another agent. The skill's tools
call a **`memscope` command-line tool**, which drives a Memscope UI tab
attached over a websocket (the wiring is still to be designed):

```
memscope canvas add java_objects --cls=android.graphics.Bitmap --dump=scope --branch=n7
memscope canvas read w5 --sort=native_size --page=2
memscope canvas finding --claim "…" --evidence w5,w6 --status confirmed
memscope canvas fork --from n3 --title "Native tile buffers"
```

*Why a CLI rather than only MCP:* every agent can run a shell command, and the
CLI is also scriptable and debuggable by humans. Most importantly, **the verbs
are identical in both modes**, so the skill stays single-source (P7). Every
cell in the mock shows its CLI equivalent in its footer to make that parity
concrete.

### The verbs

`show_view`, `present`, `read_widget`, `finding`, `propose_leads`, `ask_user`,
`set_branch_status` / `set_branch_title`, `run_query`, `get_selection`.
README.md has the full contract.

*Why about eight generic verbs instead of one tool per widget:* a small,
stable tool surface is easier for models to use well and cheaper in context.
The widget catalogue grows through **kinds** (data), not tools (API).

---

## 7. Making the skill paint instead of query

This was the part the user felt least sure how to formalize. The proposal
extends the existing `ai/skills/perfetto` adapter mechanism (host adapters
declare `provides:`, and workflows declare `requires:`):

1. **A new host adapter, `environment-references/canvas.md`**, with
   `provides: [query, canvas]`. It sets the canvas rules: prefer views over
   raw SQL, cite a widget for every number, put conclusions in `finding`.
2. **A new `views/` layer.** One entry per view: a param schema, a `.sql`
   implementation and a `present:` hint. On the canvas host, a view becomes a
   widget. On the CLI host without a UI, the same SQL runs and prints CSV.
   Workflows are written as "open the *retention hotspots* view", not "run
   this SQL", so they work everywhere.
3. **`present:` hints on the existing `triage_*.sql` scripts**, so running a
   skill script paints automatically.
4. **A "canvas hygiene" eval**: the share of claims that cite a widget, and
   view calls vs. raw queries.

*Why this works:* the agent isn't asked to *remember* to visualize. The
views are the knowledge, and showing them is the cheapest way to read the
data (P1). The incentive does the work, not the prompt.

---

## 8. Branching UX

We considered three layouts:

| Option | Verdict |
|---|---|
| Linear notebook plus fork tabs | Rejected. You lose the overview, and tabs are where leads go to die. |
| **Path view plus tree rail** | **Chosen.** Widgets stay full-size and readable, and the shape of the investigation is always visible. |
| Infinite 2D mind-map | Rejected as the primary view. Tables and flamegraphs are unreadable at mind-map zoom, and it turns into a whiteboard tool. **Kept as a zoom-out "Map" mode.** |

How it works in the mock:
- **Tree rail (left):** a git-graph-style lane per branch, with title and
  status. Hover any turn to fork from it.
- **Canvas (center):** the root → tip path as a linear notebook. Turns that
  have siblings say "⑂ N other branches from here".
- **Map:** one card per branch with its status and key finding.
- **Ways to fork:** the ⑂ on any turn or cell, editing a param (implicit
  branch), right-click *Fork & ask*, or the agent's leads card.
- **Fork all & run in parallel:** each lead runs as a sub-agent on its own
  branch. You come back to three branches, each with its own verdict, and the
  ledger already filled in. We think this is the most compelling part of the
  product, because it turns "the agent is slow" into "the agent explored three
  hypotheses while I read the first".
- **Cross-branch citations:** a finding can cite a widget in another branch.
  The citation is shown in a different colour and jumps there.

The user agreed this is a good starting point to refine, not a final answer.

---

## 9. Risks and mitigations

| Risk | Mitigation |
|---|---|
| **Canvas noise**: the agent spews widgets | Exploration widgets collapse to chips. Presentation widgets stay expanded. The skill and evals reward citing over showing. |
| **Stale widgets** after re-scoping | Widgets that follow scope re-run. Pinned widgets keep their value and show which dump they're pinned to. |
| **"Measured vs. inferred" blur** | Findings require evidence. Uncited claims render as hypotheses. |
| **Tree sprawl** | Branch status (dead end, confirmed), auto-titles and the Map. The ledger keeps conclusions even when branches are forgotten. |
| **Mode drift** between UI and CLI agents | One verb set and one skill. The mock shows the CLI form of every cell. |

---

## 10. Future milestones

- **Re-record with more detail.** When the trace can't answer a question
  ("no native allocation stacks for this library"), the agent proposes a
  recording config. That hands off to the live-recording experience, and the
  new trace comes back into the same investigation as a second scope.
- **System-wide memory**, as a separate tool that can share widgets.
- **Comparison across traces** (build A vs. build B) as a first-class scope.

---

## 11. Open questions

- **Ledger policy.** The mock auto-pins confirmed and refuted findings, which
  differs from the original "only explicit promotion" idea, because it made
  parallel forks feel complete. Should humans be the only ones who promote?
- **Merging branches.** Today only the ledger and cross-branch citations
  connect branches. Do we need "bring this widget into this branch"?
- **Is the Map worth keeping**, or is the rail enough?
- **Chip collapse policy.** Who decides that a widget becomes a chip: the
  agent (today), or the UI based on whether the widget is cited?
- **Selection as context.** In the mock, the selection rides along with the
  prompt. Should the agent pull it with `get_selection()` instead?

---

## Appendix: decision log

| # | Question | Decision | Decided by |
|---|---|---|---|
| 1 | Primary user | App developer. System-wide goes to a separate tool. | User |
| 2 | Live vs. post-hoc | Post-hoc only. Re-record loop is a future milestone. | User |
| 3 | Where the agent runs | Both: an in-UI agent on Intelletto's scaffolding (no sidebar) and BYO agent through a `memscope` CLI over a websocket | User |
| 4 | Branching layout | Path view + tree rail, with Map as zoom-out. To be refined. | Proposed, agreed |
| 5 | Human param edits | New version in place **and** an implicit branch | User (refining the proposal) |
| 6 | Agent tool surface | About 8 generic verbs. Widgets are kinds, not tools. | Proposed |
| 7 | Skill integration | `canvas.md` adapter, `views/` layer, `present:` hints, hygiene eval | Proposed |
| 8 | Findings to ledger | Auto-pin in the mock. Still open. | Open |
