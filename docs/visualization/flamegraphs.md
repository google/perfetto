# Flamegraphs and call trees

The Perfetto UI shows callstacks from CPU samples, heap profiles and slices in
one panel with three tabs: **Flamegraph**, **Call Tree** and **Functions**. The
measure and the filters apply to all three.

To record the data, see:

- [CPU profiling](/docs/getting-started/cpu-profiling.md)
- [Memory profiling](/docs/getting-started/memory-profiling.md)

## Opening the panel

- **CPU stack samples**: drag over the sample tracks on the timeline to make
  an [area selection](/docs/visualization/perfetto-ui.md#area-selections) and
  open the **Callstack Flamegraph** tab. Clicking a single sample shows its
  callstack.
- **Track event callstacks**: area-select tracks whose events carry
  callstacks and open the **Track Event Callstacks** tab.
- **Slices**: area-select slice tracks and open the **Slice Flamegraph** tab.
  Each stack of nested slices is treated as a callstack.
- **Heap profiles**: click a snapshot on a process's **Native heap profile**
  or **ART allocation profile** track. To combine several snapshots,
  area-select the track of a single process and open the **Native heap
  profile flamegraph** or **ART allocation profile flamegraph** tab.
- **ART heap dumps**: these traces open in the
  [Heap Dump Explorer](/docs/visualization/heap-dump-explorer.md), which is
  the better tool for Java heap dumps. To use this panel instead, go back to
  the timeline and click the snapshot on the **ART heap dump** track.
- **pprof and collapsed-stack files**: open the file and go to **Aggregate
  Profiles** in the sidebar. If the file has nothing to show on the timeline,
  the UI opens that page directly.

![The flamegraph for an area selection over CPU stack sample tracks](/docs/images/flamegraph-overview.png)

## The toolbar

Each tab has the same toolbar:

- **Measure**: the value the stacks are weighted by. Each data source has its
  own measures. CPU samples have one per sampling counter, such as
  `cpu-clock`, plus **Sample Count**. Native heap profiles have
  **Unreleased Malloc Size**, **Total Malloc Count** and others. Slices have
  **Duration** and **Samples**. Track event callstacks can also add numeric
  event args as measures with **Add measure...**.
- **Filters**: a text box that shows the active filters as chips. See
  [Filtering](#filtering).
- **+**: opens a form for adding a filter.
- The copy and trash icons copy the filters as text and remove them all.
- **Top Down** / **Bottom Up**: Top Down starts from entry points such as
  `main` and goes towards the functions they call. Bottom Up starts from the
  functions where the samples were taken and goes towards their callers. In
  the flamegraph, Bottom Up moves the root bar to the bottom.
- **Highlight**: highlights frames matching a name or `/regex/` without
  changing the graph, and shows the number of matches. Flamegraph only.
- **Export**: copies or downloads the current tab as tab-separated values, a
  Markdown table or JSON. When you click a single heap profile or heap dump
  snapshot, **Download** also offers **Pprof profile (.pb)**, which contains
  the whole snapshot with no filters applied.

## Flamegraph

Each bar is a frame. Its width is proportional to the measure summed over all
stacks that pass through it, and its children are the frames it called. The
grey root bar shows the total.

- Hover over a frame to see its name, its **Cumulative** and **Self** values
  as a share of the whole profile and of the parent frame, and properties
  such as the library the frame belongs to.
- Click a frame to pin the tooltip so you can use its action menus.
- Double-click a frame to zoom into it. Double-click an empty area to zoom
  back out.

Frames too narrow to draw are combined into a **(merged)** bar. Use filters
or zoom in to see them.

![The pinned tooltip of a frame with its Focus menu open](/docs/images/flamegraph-frame-menu.png)

The action menus are:

- **Focus**
  - **Zoom in**: enlarges the frame's subtree. Nothing is removed.
  - **Show from this frame**: adds a Show From Frame filter for this frame.
  - **Pivot on this frame**: adds a [Pivot](#pivot) filter for this frame.
- **Filter**: **Keep stacks matching name**, **Hide stacks matching name** and
  **Merge matching frames into caller** add a Show Stack, Hide Stack or Hide
  Frame filter for this frame's exact name.
- **Copy**
  - **Copy stack**: copies the stack between the root and this frame, one
    frame per line, outermost caller first.
  - **Copy stack with details**: copies the same stack as a Markdown table
    with each frame's values and properties.

## Call Tree

The call tree shows the same stacks as an indented table with **Total**,
**Self** and **% of total** columns. **Total** is the flamegraph's
**Cumulative**. The call tree is easier to read than the flamegraph when names
are long or stacks are deep.

To sort siblings by a column, use the arrow that appears when you hover over
its header. The buttons above the table expand or collapse all rows.

![The call tree with a few nodes expanded](/docs/images/flamegraph-call-tree.png)

## Functions

The functions tab is a flat table with one row per function name, like
pprof's `top` command:

- **Self** sums the function's self value over every place it appears.
- **Total** sums its cumulative value, counting a function only once per
  stack, so recursion does not count the same samples twice.

Top Down and Bottom Up do not apply to this tab.

![The functions tab sorted by self value](/docs/images/flamegraph-functions.png)

## Filtering

There are five kinds of filter:

| Filter | Short form | What it does |
|---|---|---|
| **Show Stack** | `SS` | Keeps only the stacks that contain a matching frame. |
| **Hide Stack** | `HS` | Removes the stacks that contain a matching frame. |
| **Show From Frame** | `SFF` | Makes matching frames the roots and drops their callers. |
| **Hide Frame** | `HF` | Removes matching frames and merges their children into the caller. |
| **Pivot** | `P` | Shows the callers and callees of matching frames. |

Other profilers call Hide Stack "drop function", Show From Frame "focus on
subtree" and Hide Frame "merge function".

To add a filter, type it into the filter box and press Enter, use **+**, or use
a frame's **Filter** menu. In the filter box, start with the short or full name
of the filter and a colon, for example `HF: /^art_quick/`. Text without a
prefix is a Show Stack filter. Double-click a chip to edit it.

Patterns match the frame name and its mapping, which is the library or binary
the frame belongs to:

- Plain text matches if the name contains it, ignoring case. Characters such
  as `(`, `[` and `$` match literally.
- `/.../` is a case-sensitive regex, for example `/^main$/`.
- `/.../i` is a case-insensitive regex.

To type several filters at once, give each its own prefix, for example
`SS: HandleRequest HF: /.*alloc.*/i`. A stack must match every Show Stack
filter to be kept. Only one Show From Frame or Pivot filter can be active at a
time. Adding either replaces the existing one.

![A Hide Frame filter applied, with the form for adding another filter open](/docs/images/flamegraph-filters.png)

### Pivot

The matching frame appears on both sides of the grey root bar. Above the bar, the frame sits at
the bottom with its callers stacked on top of it. Below the bar is everything
the frame called.

While a Pivot or Show From Frame filter is active, neither Top Down nor Bottom
Up is selected. Picking one removes the filter.

![The flamegraph pivoted on binder_transaction](/docs/images/flamegraph-pivot.png)
