# Cookbook: Using AI with Perfetto

NOTE: **Googlers**: use [go/perfetto-ai-skills](http://go/perfetto-ai-skills)
and
[go/perfetto-ai-skills-android-memory](http://go/perfetto-ai-skills-android-memory)
instead of this page.

The Perfetto AI skill is a [skill](https://agentskills.io) for coding agents
such as Claude Code, Codex, OpenCode, Antigravity and Cursor. With it installed,
you can ask your agent questions about a trace and it will load the trace into
`trace_processor`, write the PerfettoSQL and tell you what it found. It can also
record traces, and has specific workflows for Android memory and GPU analysis.
You don't need to install `trace_processor` separately.

## Quick start

### 1. Install the skill

| Agent | Install |
| ----- | ------- |
| Claude Code | `/plugin marketplace add google/perfetto@ai-agents`, then `/plugin install perfetto@perfetto` |
| Codex | `codex plugin marketplace add google/perfetto --ref ai-agents`, then install `perfetto` from the plugin list |
| OpenCode | Add to `opencode.json`: `"skills": { "urls": ["https://raw.githubusercontent.com/google/perfetto/ai-agents/plugins/perfetto/skills"] }` |
| Other (Antigravity, Cursor, ...) | Use the fallback installer (below) |

For any other agent, use the fallback installer, which needs Python 3:

```bash
# macOS / Linux: into an agent's default directory
curl -fsSL https://get.perfetto.dev/agents-install | python3 - --agent <claude|codex|opencode|antigravity|pi>

# macOS / Linux: into any skills directory, e.g. one committed to your repo
curl -fsSL https://get.perfetto.dev/agents-install | python3 - --target <path>
```

```powershell
# Windows (use curl.exe, not the PowerShell curl alias)
curl.exe -fsSL https://get.perfetto.dev/agents-install | python - --target <path>
```

To share the setup with your team, point `--target` at a per-agent directory
in your repo (for example `.claude/`) and commit the result.

### 2. Ask about a trace

Include the path to the trace in your question:

```
> Investigate object retention and potential leaks in heap_dump.pftrace.
```

If you don't have a trace, you can ask the agent to record one:

```
> Record a Java heap dump of com.example.app from my connected device and
  find what is keeping memory alive.
```

You don't need to mention the skill. The agent should use it whenever you ask
about a trace or a performance problem. In Claude Code you can also invoke it
explicitly with `/perfetto:perfetto`.

## Example prompts

### Memory leaks and heap dumps

The skill has workflows for leaks, OOMs, churn and finding the code which
allocates the most.

```
> Investigate object retention and potential leaks in heap_dump.pftrace.

> Why does com.example.app's Java heap keep growing? Compare before.pftrace
  and after.pftrace.

> Analyze native heap allocations and find memory growth hot paths in
  native_heap.pftrace.

> Which code paths allocate the most short-lived objects in
  java_alloc.pftrace?

> Here are 40 heap dumps of com.example.app in ~/dumps/. Cluster them and
  find the common root causes.
```

The skill includes SQL for extracting dominator paths, native callstacks and
allocation summaries. The agent then looks for the classes involved in your
workspace to find what needs fixing. See
[Using AI in the Android cookbook](android-trace-analysis.md#using-ai) for more.

### Ad-hoc trace analysis

You can ask anything which can be answered with PerfettoSQL.

```
> Load ~/traces/startup.pftrace and tell me which threads used the most CPU
  in the first two seconds.

> Why is app startup slow in startup.pftrace? Break down the main thread.

> Find the top causes of uninterruptible sleep for com.example.myapp in
  trace.pftrace.

> Which frames were janky in jank.pftrace and what was the UI thread doing?
```

The agent looks up which tables and standard library modules to use, and keeps
the trace loaded between queries.

### Recording

The agent can record from a connected Android device or the local Linux machine.

```
> Record a 10 second trace of com.example.app starting up on my connected
  device, then tell me what took the longest.
```

It starts from one of the example configs in the skill, records the trace and
then analyses it.

### GPU performance

The skill can help you work out whether a workload is GPU-bound or host-bound,
and why. Counter support is currently best for NVIDIA/CUDA.

```
> Is this workload GPU-bound or host-bound? The trace is at game.pftrace.

> The GPU looks busy but the workload is slow. Was the clock throttled or
  slow to ramp in gpu.pftrace?

> Which kernels dominate this CUDA trace, and are they compute-bound or
  memory-bound?
```

The agent looks at when the GPU was idle and what the host was doing at the
time, and checks for DVFS ramp and thermal throttling. For compute workloads, it
also compares each kernel to the compute and memory limits of the hardware.

## Offline install {#offline-install}

If the machine can't reach github.com, download `perfetto-ai-skill.zip` from a
[GitHub release](https://github.com/google/perfetto/releases) on another
machine, copy it across and unzip it into your agent's skills directory (for
example `.claude/skills/`). It contains a single `perfetto/` folder with
`SKILL.md` inside.

The bundled `bin/trace_processor` wrapper downloads the native
`trace_processor` binary on first use and caches it in
`~/.local/share/perfetto/prebuilts/` under the name
`trace_processor_shell-<first 16 hex chars of its sha256>`. On a fully
offline machine, seed that cache yourself: download your platform's prebuilt
zip from the same release page (for example `linux-amd64.zip`, containing
`trace_processor_shell`), then run:

```sh
mkdir -p ~/.local/share/perfetto/prebuilts
SHA=$(sha256sum trace_processor_shell | cut -c1-16)
cp trace_processor_shell ~/.local/share/perfetto/prebuilts/trace_processor_shell-$SHA
```

The wrapper trusts any file already present under that name, so the binary
must come from the same release. On Windows the cache directory is
`%USERPROFILE%\.local\share\perfetto\prebuilts` and the file is
`trace_processor_shell-<sha256 prefix>.exe`.

## Updating

How you update depends on how you installed the skill:

| Installed via | Update by |
| ------------- | --------- |
| Claude Code marketplace | Claude Code's normal plugin update flow (`/plugin` → manage/update, which pulls the latest `ai-agents` branch). |
| Codex marketplace | Codex's plugin update mechanism. |
| OpenCode `skills.urls` | Nothing to do. The URL always serves the latest published skill. |
| Fallback installer | Re-run the same `curl ... agents-install` command. It detects the existing install and asks before replacing it (pass `--yes` to skip the prompt). |

New skill versions are published with each Perfetto release. The fallback
installer installs the latest release by default; pass `--version vX.Y` to
pin a specific one.

## Design

The design is described in
[RFC-0025](https://github.com/google/perfetto/discussions/5763) and
[RFC-0026](https://github.com/google/perfetto/discussions/5892).

## Contributing

To author or modify a skill, see
[`ai/skills/CONTRIBUTING.md`](https://github.com/google/perfetto/blob/main/ai/skills/CONTRIBUTING.md).
