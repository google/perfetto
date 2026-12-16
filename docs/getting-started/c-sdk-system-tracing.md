# Recording app and system traces with the C SDK

In-process tracing only records events from your own process. The system backend
connects a C SDK app to the OS tracing daemon (`traced`) over a UNIX socket.
Your slices then sit on the same timeline as kernel scheduling (ftrace), CPU
usage, and process memory counters.

```mermaid
flowchart LR
    App["Instrumented App (PERFETTO_BACKEND_SYSTEM)"] -- "TrackEvent packets (UNIX socket + shmem)" --> Traced["traced daemon"]
    Probes["traced_probes (ftrace, /proc, /sys)"] -- "OS events" --> Traced
    CLI["perfetto CLI / tracebox"] -- "TraceConfig & readback" --> Traced
    Traced --> File["combined.pftrace"]
```

## Prerequisites

- Completed [Recording traces with the C SDK](/docs/getting-started/c-sdk.md) with `sdk/perfetto_c.h` and `sdk/perfetto_c.cc`.
- Perfetto system tracing tools (`tracebox`, or `traced`, `traced_probes`, and `perfetto` on Linux). Android 9+ preinstalls `traced` and `perfetto`. See [Recording system traces](/docs/getting-started/system-tracing.md) for installation options.

## Step 1: Switch to the system backend

Compared to the in-process tutorial, only two things change in your application code:

1. Set `args.backends = PERFETTO_BACKEND_SYSTEM`.
2. Remove the `PerfettoTracingSession*` code. The external `perfetto` CLI (or `tracebox`) controls tracing start and stop.

When no tracing session is active, trace points execute one relaxed atomic load. The binary keeps running with almost no overhead.

Create `system_app.c`:

```c
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "perfetto_c.h"

#define APP_CATEGORIES(C) \
  C(rendering, "rendering", "Rendering events")

PERFETTO_TE_CATEGORIES_DEFINE(APP_CATEGORIES)

static volatile sig_atomic_t keep_running = 1;

static void HandleSig(int sig) {
  (void)sig;
  keep_running = 0;
}

static void SleepMs(long ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

static void BusyWork(int iters) {
  volatile uint64_t acc = 0;
  for (int i = 0; i < iters; i++) {
    acc += (uint64_t)i * 2654435761u;
  }
}

int main(void) {
  signal(SIGINT, HandleSig);
  signal(SIGTERM, HandleSig);

  struct PerfettoProducerInitArgs args = PERFETTO_PRODUCER_INIT_ARGS_INIT();
  args.backends = PERFETTO_BACKEND_SYSTEM;
  PerfettoProducerInit(args);
  PerfettoTeInit();
  PERFETTO_TE_REGISTER_CATEGORIES(APP_CATEGORIES);

  uint64_t frame = 0;
  while (keep_running) {
    frame++;
    PERFETTO_TE(rendering, PERFETTO_TE_SLICE_BEGIN("RenderFrame"),
                PERFETTO_TE_ARG_UINT64("frame_id", frame));
    BusyWork(2000000);
    SleepMs(12);
    BusyWork(1000000);
    PERFETTO_TE(rendering, PERFETTO_TE_SLICE_END());
    SleepMs(20);
  }
  return 0;
}
```

TIP: The same 1-line backend switch works in Java (`PerfettoTrace.register(/* isBackendInProcess= */ false)`) and Rust (`ProducerInitArgsBuilder::new().backends(Backends::SYSTEM)`).

Compile `system_app.c`:

```bash
clang++ -std=c++17 -O2 -Isdk -c sdk/perfetto_c.cc -o perfetto_c.o
clang -std=gnu11 -Wall -Wextra -O2 -Isdk -c system_app.c -o system_app.o
clang++ system_app.o perfetto_c.o -lpthread -o system_app
```

## Step 2: Write a combined trace config

Create `combined.pbtx`. It enables system data sources alongside `track_event` for the `"rendering"` category.

```protobuf
buffers {
  size_kb: 8192
}
data_sources {
  config {
    name: "linux.process_stats"
    process_stats_config {
      scan_all_processes_on_start: true
      proc_stats_poll_ms: 40
    }
  }
}
data_sources {
  config {
    name: "linux.sys_stats"
    sys_stats_config {
      stat_period_ms: 40
      stat_counters: STAT_CPU_TIMES
      meminfo_period_ms: 40
      meminfo_counters: MEMINFO_MEM_TOTAL
      meminfo_counters: MEMINFO_MEM_FREE
      meminfo_counters: MEMINFO_MEM_AVAILABLE
    }
  }
}
# Optional: requires root on Linux (works out of the box on Android via adb).
# data_sources {
#   config {
#     name: "linux.ftrace"
#     ftrace_config {
#       ftrace_events: "sched/sched_switch"
#       ftrace_events: "sched/sched_waking"
#     }
#   }
# }
data_sources {
  config {
    name: "track_event"
    track_event_config {
      enabled_categories: "rendering"
    }
  }
}
duration_ms: 2000
```

NOTE: Unlike the C++ SDK, the C, Java, and Rust SDKs disable unmatched categories by default. Always list `enabled_categories` in `track_event_config`. You can also set `"*"` to enable all non-slow and non-debug categories, because omitted `disabled_tags` defaults to `["slow", "debug"]`.

## Step 3: Record the combined trace

<?tabs>

TAB: Linux (local traced or tracebox)

Start `traced` and `traced_probes` (or let `tracebox` manage them), start `./system_app` in another terminal, and run `perfetto`:

```bash
# Terminal 1: start the tracing daemon and system probes
traced &
traced_probes &

# Terminal 2: start your instrumented application
./system_app &
APP_PID=$!

# Terminal 3: record for 2 seconds
perfetto --txt -c combined.pbtx -o combined.pftrace

kill "$APP_PID"
```

To leave the default system socket paths untouched, create a temporary directory. Export two distinct UNIX socket paths in each terminal before starting `traced`, `traced_probes`, `./system_app`, and `perfetto`. Keep each path under 108 bytes on Linux:

```bash
mkdir -p /tmp/pf_socks
export PERFETTO_PRODUCER_SOCK_NAME=/tmp/pf_socks/producer
export PERFETTO_CONSUMER_SOCK_NAME=/tmp/pf_socks/consumer
```

TAB: Android (adb shell perfetto)

On Android 9+, `traced` and `traced_probes` are already running. Push your config and record directly:

```bash
adb shell perfetto --txt -c - -o /data/misc/perfetto-traces/combined.pftrace < combined.pbtx
adb pull /data/misc/perfetto-traces/combined.pftrace .
```

Uncomment `linux.ftrace` in `combined.pbtx` on Android, or as root on Linux, to include `sched_switch` and `sched_waking`.

</tabs?>

## Step 4: Inspect app slices alongside system tracks

Open `combined.pftrace` in [https://ui.perfetto.dev](https://ui.perfetto.dev). Under `./system_app`, your `RenderFrame` slices appear directly above process memory counters (`mem.rss`, `mem.rss.anon`, `mem.rss.file`, `mem.rss.shmem`). They also sit alongside the system-wide `CPU` and `Memory` groups:

![Combined system and app trace in the Perfetto UI showing RenderFrame slices above OS memory counters for ./system_app](/docs/images/sdk/system-app-combined-ui.png)

When `linux.ftrace` scheduling events are enabled, each thread shows a kernel scheduling row (`Running`, `Runnable`, `Sleeping`) above your slice track. You can see whether a slow `RenderFrame` burned CPU or waited to run:

![App slices aligned beneath kernel thread scheduling states in the Perfetto UI](/docs/images/track-timeline.png)

## Step 5: Query app and system data together in SQL

Check both your app's `RenderFrame` slices and the OS counters in a single `trace_processor_shell` session:

```bash
trace_processor_shell -Q "
SELECT
  p.name AS process_name,
  s.name AS slice_name,
  COUNT(*) AS frames,
  ROUND(AVG(s.dur) / 1e6, 2) AS avg_ms
FROM slice s
JOIN thread_track tt ON s.track_id = tt.id
JOIN thread th ON tt.utid = th.utid
JOIN process p ON th.upid = p.upid
GROUP BY p.name, s.name;
" combined.pftrace
```

Example output:

```text
process_name  slice_name   frames  avg_ms
./system_app  RenderFrame  13      23.55
```

When `linux.ftrace` (`sched/sched_switch`) is enabled, use the `slices.cpu_time` module (`thread_slice_cpu_time`). It compares slice wall-clock duration (`s.dur`) against on-CPU execution time (`c.cpu_time`):

```sql
INCLUDE PERFETTO MODULE slices.cpu_time;

SELECT
  c.name,
  ROUND(s.dur / 1e6, 2) AS wall_ms,
  ROUND(c.cpu_time / 1e6, 2) AS cpu_ms
FROM thread_slice_cpu_time c
JOIN slice s ON c.id = s.id
WHERE c.name = 'RenderFrame'
ORDER BY s.ts;
```

## Next steps

- Configure background ring-buffer traces and in-app triggers in [Configuring, testing, shipping, and migrating](/docs/instrumentation/production-and-migration.md#flush-triggers).
- Learn how the producer socket and shared memory buffer work in [How the tracing SDKs work](/docs/instrumentation/sdk-architecture.md#producers-and-backends).
