---
requires: [ui_control]
---
# Perfetto UI (Live Browser Control)

Use the `perfetto-ui` MCP server when the user wants to visually inspect a
trace in Perfetto UI, asks about what they currently have selected or zoomed
to, or wants you to pan/zoom, pin tracks, add notes, or build a Data Explorer
graph live. For heavy batch SQL, multi-trace diffs, or trace recording, prefer
the `trace_processor` CLI.

If the `open_trace` / `call_ui_tool` MCP tools are not present in this session
(for example, a skill-only install), register `$SKILL_ROOT/bin/perfetto_ui_mcp`
as a stdio MCP server (run with `python3`), or fall back to `trace_processor`.

## Workflow

1. **Open or reuse a browser session:**
   - Call `list_sessions` first if a Perfetto tab may already be open in this
     conversation.
   - Otherwise call `open_trace` with `path` (local trace file) or `url`
     (remote trace URL). Pass `session_id` to load a new trace into an existing
     tab instead of opening another browser tab.
   - The MCP server opens a local wrapper page hosting Perfetto UI in an
     `<iframe>` and relays Intelletto tool calls over `postMessage`.

2. **Read what the user is looking at:**
   - Call `get_ui_context` whenever the user refers to "this", "the selected
     slice", or the visible time range. It returns the active trace, page
     route, viewport `[start, end]`, and current selection.

3. **Discover and call native UI tools:**
   - Call `list_ui_tools` (optionally with `filter`, e.g. `"track"`, `"note"`,
     `"select"`, `"graph"`, `"query"`) to fetch the live tool names and JSON
     schemas registered in the open Perfetto tab.
   - Call `call_ui_tool` with `name` and `arguments` to execute SQL
     (`run_query`, `find_sql_objects`, `describe_sql_object`, `show_query`) or
     drive the UI (`select_track_event`, `pan_timeline`, `zoom_timeline`,
     `pin_tracks`, `add_note`, `set_graph`, etc.).

## Tips

- Run `INCLUDE PERFETTO MODULE <module>;` as a separate `run_query` call before
  querying stdlib objects, and use `find_sql_objects` / `describe_sql_object`
  rather than `sqlite_master`.
- Use `show_query` when the user wants to browse a result table themselves in
  the UI rather than having you summarize it.
- On remote hosts (SSH / Cloudtop), run the MCP server with
  `PERFETTO_MCP_PUBLIC_ORIGIN` (or `--public-origin`) and call `open_trace`
  with `open_browser: false`, then give the user the returned `launcher_url`.
