# Recording traces with the C SDK

In this tutorial, you build a small C program with the 2-file amalgamated Perfetto C SDK. The program instruments a simulated 3-frame game loop. By the end, you will have a `.pftrace` file with slices, debug args, counters, state tracks, and cross-thread flows:

![C SDK trace in the Perfetto UI showing game loop tracks](/docs/images/sdk/c-sdk-tutorial-ui.png)

## Prerequisites

- A C11 compiler (`clang` or `gcc`) and a C++17 compiler (`clang++` or `g++`) to compile `perfetto_c.cc`
- CMake 3.16 or newer (optional, direct compiler commands work too)
- Linux or macOS (on Windows, compile the C code as C++17 because MSVC lacks C11 atomics)

## Step 1: Get the amalgamated C SDK

Download `perfetto-c-sdk-src.zip` from the latest [Perfetto GitHub release](https://github.com/google/perfetto/releases/latest). Extract it into an `sdk/` folder inside a new project directory.

TIP: If you build from a Perfetto git checkout, run `tools/gen_amalgamated --sdk c --output sdk/perfetto` to generate the same two files.

Your project directory must contain:

```text
c-sdk-example/
├── sdk/
│   ├── perfetto_c.h
│   └── perfetto_c.cc
└── game_loop.c
```

`perfetto_c.h` exposes the public C API, macros, and generated configuration and trace proto helpers. `perfetto_c.cc` is a self-contained C++17 implementation. It compiles into a static library and depends only on pthreads on POSIX systems.

## Step 2: Declare categories, initialize Perfetto, and register tracks

Start a new `game_loop.c` file by including `perfetto_c.h`. Declare your tracing categories with an X-macro list. `InitTracing` initializes the in-process backend. It also registers the `Framerate` counter track (`"fps"` units) and the `GameState` state track.

```c
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "perfetto_c.h"

// Declare tracing categories using an X-macro list.
// Format: C(variable_name, "category_name", "description"[, "tag1", ...])
#define GAME_CATEGORIES(C)                            \
  C(rendering, "rendering", "Frame rendering events") \
  C(physics, "physics", "Physics simulation", "sim")

PERFETTO_TE_CATEGORIES_DEFINE(GAME_CATEGORIES)

static struct PerfettoTeRegisteredTrack framerate_track;
static struct PerfettoTeRegisteredTrack game_state_track;

static void InitTracing(void) {
  struct PerfettoProducerInitArgs init_args = PERFETTO_PRODUCER_INIT_ARGS_INIT();
  init_args.backends = PERFETTO_BACKEND_IN_PROCESS;
  PerfettoProducerInit(init_args);
  PerfettoTeInit();
  PERFETTO_TE_REGISTER_CATEGORIES(GAME_CATEGORIES);

  struct PerfettoTeCounterTrackParams fps_params =
      PerfettoTeCounterTrackParamsDefault();
  fps_params.track.is_name_static = true;
  fps_params.unit_name = "fps";
  PerfettoTeCounterTrackRegister(&framerate_track, "Framerate",
                                 PerfettoTeProcessTrackUuid(), fps_params);

  struct PerfettoTeStateTrackParams state_params =
      PerfettoTeStateTrackParamsDefault();
  state_params.track.is_name_static = true;
  PerfettoTeStateTrackRegister(&game_state_track, "GameState",
                               PerfettoTeProcessTrackUuid(), state_params);
}
```

## Step 3: Emit slices, debug arguments, counters, and flows

Append the instrumented game functions to `game_loop.c`. `DrawPlayer` records a nested slice with typed debug arguments. `PhysicsWorker` starts a cross-thread flow on a worker thread. `DrawGame` terminates that flow on the main thread and plots a `Framerate` counter sample.

```c
static void SleepMs(long ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  nanosleep(&ts, NULL);
}

static void DrawPlayer(uint64_t player_number, const char* name) {
  PERFETTO_TE(rendering, PERFETTO_TE_SLICE_BEGIN("DrawPlayer"),
              PERFETTO_TE_ARG_UINT64("player_number", player_number),
              PERFETTO_TE_ARG_STRING("player_name", name));
  SleepMs(3);
  PERFETTO_TE(rendering, PERFETTO_TE_SLICE_END());
}

struct PhysicsJob {
  uint64_t frame_id;
  uint64_t flow_id;
};

static void* PhysicsWorker(void* arg) {
  struct PhysicsJob* job = (struct PhysicsJob*)arg;
  PERFETTO_TE(physics, PERFETTO_TE_SLICE_BEGIN("UpdatePhysics"),
              PERFETTO_TE_ARG_UINT64("frame_id", job->frame_id),
              PERFETTO_TE_FLOW(PerfettoTeProcessScopedFlow(job->flow_id)));
  SleepMs(5);
  PERFETTO_TE(physics, PERFETTO_TE_SLICE_END());
  return NULL;
}

static void DrawGame(uint64_t frame_id, uint64_t flow_id, double fps) {
  PERFETTO_TE(
      rendering, PERFETTO_TE_SLICE_BEGIN("DrawGame"),
      PERFETTO_TE_ARG_UINT64("frame_id", frame_id),
      PERFETTO_TE_TERMINATING_FLOW(PerfettoTeProcessScopedFlow(flow_id)));
  DrawPlayer(1, "Alice");
  DrawPlayer(2, "Bob");
  PERFETTO_TE(rendering, PERFETTO_TE_COUNTER(),
              PERFETTO_TE_REGISTERED_TRACK(&framerate_track),
              PERFETTO_TE_DOUBLE_COUNTER(fps));
  PERFETTO_TE(rendering, PERFETTO_TE_SLICE_END());
}
```

TIP: In C++17 code, you can replace matching `PERFETTO_TE_SLICE_BEGIN` and `PERFETTO_TE_SLICE_END` calls on the thread track with `PERFETTO_TE_SCOPED(rendering, PERFETTO_TE_SLICE("DrawPlayer"), ...)`.

## Step 4: Configure and save an in-process tracing session

Append two session helpers to `game_loop.c`. `StartTracingSession` encodes a `TraceConfig` protobuf with a 1 MiB buffer. That configuration enables `"rendering"` and `"physics"`. `StopAndSaveTrace` stops the session and writes the bytes to disk.

```c
static void WriteTraceChunk(struct PerfettoTracingSessionImpl* session,
                            const void* data,
                            size_t size,
                            bool has_more,
                            void* user_arg) {
  (void)session;
  (void)has_more;
  FILE* f = (FILE*)user_arg;
  if (size > 0) {
    fwrite(data, 1, size, f);
  }
}

static struct PerfettoTracingSessionImpl* StartTracingSession(void) {
  struct PerfettoPbMsgWriter writer;
  struct PerfettoHeapBuffer* hb = PerfettoHeapBufferCreate(&writer);
  struct perfetto_protos_TraceConfig cfg;
  PerfettoPbMsgInit(&cfg.msg, &writer);
  {
    struct perfetto_protos_TraceConfig_BufferConfig buf;
    perfetto_protos_TraceConfig_begin_buffers(&cfg, &buf);
    perfetto_protos_TraceConfig_BufferConfig_set_size_kb(&buf, 1024);
    perfetto_protos_TraceConfig_end_buffers(&cfg, &buf);
  }
  {
    struct perfetto_protos_TraceConfig_DataSource ds;
    perfetto_protos_TraceConfig_begin_data_sources(&cfg, &ds);
    {
      struct perfetto_protos_DataSourceConfig ds_cfg;
      perfetto_protos_TraceConfig_DataSource_begin_config(&ds, &ds_cfg);
      perfetto_protos_DataSourceConfig_set_cstr_name(&ds_cfg, "track_event");
      {
        struct perfetto_protos_TrackEventConfig te_cfg;
        perfetto_protos_DataSourceConfig_begin_track_event_config(&ds_cfg,
                                                                  &te_cfg);
        perfetto_protos_TrackEventConfig_set_cstr_enabled_categories(
            &te_cfg, "rendering");
        perfetto_protos_TrackEventConfig_set_cstr_enabled_categories(&te_cfg,
                                                                     "physics");
        perfetto_protos_DataSourceConfig_end_track_event_config(&ds_cfg,
                                                                &te_cfg);
      }
      perfetto_protos_TraceConfig_DataSource_end_config(&ds, &ds_cfg);
    }
    perfetto_protos_TraceConfig_end_data_sources(&cfg, &ds);
  }
  size_t cfg_size = PerfettoPbMsgWriterGetWrittenSize(&writer);
  uint8_t* cfg_buf = (uint8_t*)malloc(cfg_size);
  PerfettoHeapBufferCopyInto(hb, &writer, cfg_buf, cfg_size);
  PerfettoHeapBufferDestroy(hb, &writer);

  struct PerfettoTracingSessionImpl* session =
      PerfettoTracingSessionCreate(PERFETTO_BACKEND_IN_PROCESS);
  PerfettoTracingSessionSetup(session, cfg_buf, cfg_size);
  free(cfg_buf);
  PerfettoTracingSessionStartBlocking(session);
  return session;
}

static int StopAndSaveTrace(struct PerfettoTracingSessionImpl* session,
                            const char* out_path) {
  PerfettoTracingSessionStopBlocking(session);
  FILE* f = fopen(out_path, "wb");
  if (!f) {
    perror("fopen");
    PerfettoTracingSessionDestroy(session);
    return 1;
  }
  PerfettoTracingSessionReadTraceBlocking(session, WriteTraceChunk, f);
  long total = ftell(f);
  fclose(f);
  PerfettoTracingSessionDestroy(session);
  printf("Wrote %ld bytes to %s\n", total, out_path);
  return 0;
}
```

## Step 5: Run the game loop in `main()`

Finish `game_loop.c` with `main()`. It records `LOADING`, `RUNNING`, and `PAUSED` transitions on `GameState` around three simulated frames. It then passes `NULL` with `PERFETTO_TE_FLUSH()` to clear the state track and flush the thread buffer. Finally, it saves `example.pftrace` and unregisters the tracks.

```c
int main(int argc, char** argv) {
  const char* out_path = argc > 1 ? argv[1] : "example.pftrace";
  InitTracing();
  struct PerfettoTracingSessionImpl* session = StartTracingSession();

  PERFETTO_TE(rendering, PERFETTO_TE_STATE("LOADING"),
              PERFETTO_TE_REGISTERED_TRACK(&game_state_track));
  SleepMs(8);

  PERFETTO_TE(rendering, PERFETTO_TE_STATE("RUNNING"),
              PERFETTO_TE_REGISTERED_TRACK(&game_state_track));
  const double fps_values[3] = {58.5, 60.0, 59.2};
  for (uint64_t frame = 1; frame <= 3; frame++) {
    uint64_t flow_id = 1000 + frame;
    struct PhysicsJob job = {frame, flow_id};
    pthread_t worker;
    pthread_create(&worker, NULL, PhysicsWorker, &job);
    pthread_join(worker, NULL);
    SleepMs(2);
    DrawGame(frame, flow_id, fps_values[frame - 1]);
    SleepMs(4);
  }

  PERFETTO_TE(rendering, PERFETTO_TE_STATE("PAUSED"),
              PERFETTO_TE_REGISTERED_TRACK(&game_state_track));
  SleepMs(6);
  PERFETTO_TE(rendering, PERFETTO_TE_STATE(NULL),
              PERFETTO_TE_REGISTERED_TRACK(&game_state_track),
              PERFETTO_TE_FLUSH());

  int rc = StopAndSaveTrace(session, out_path);
  PerfettoTeRegisteredTrackUnregister(&framerate_track);
  PerfettoTeRegisteredTrackUnregister(&game_state_track);
  return rc;
}
```

## Step 6: Build and run

Compile `perfetto_c.cc` with a C++17 compiler and `game_loop.c` with a C11 compiler, then link them together.

NOTE: When compiling C files that include `perfetto_c.h` on Linux with glibc, pass `-std=gnu11` or `-std=c11 -D_GNU_SOURCE`. This flag exposes `syscall(__NR_gettid)` in `<unistd.h>`.

<?tabs>

TAB: Direct compiler commands

```bash
clang++ -std=c++17 -O2 -Isdk -c sdk/perfetto_c.cc -o perfetto_c.o
clang -std=gnu11 -Wall -Wextra -O2 -Isdk -c game_loop.c -o game_loop.o
clang++ game_loop.o perfetto_c.o -lpthread -o game_loop
./game_loop example.pftrace
```

TAB: CMake

Create `CMakeLists.txt` next to `game_loop.c`:

```cmake
cmake_minimum_required(VERSION 3.16)
project(PerfettoCSdkTutorial LANGUAGES C CXX)

find_package(Threads REQUIRED)

add_library(perfetto_c STATIC sdk/perfetto_c.cc)
target_include_directories(perfetto_c PUBLIC sdk)
target_compile_features(perfetto_c PRIVATE cxx_std_17)

add_executable(game_loop game_loop.c)
target_link_libraries(game_loop PRIVATE perfetto_c Threads::Threads)
if(UNIX AND NOT APPLE)
  target_compile_definitions(game_loop PRIVATE _GNU_SOURCE)
endif()
set_target_properties(game_loop PROPERTIES C_STANDARD 11)
```

Then build and run:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/game_loop example.pftrace
```

</tabs?>

When `./game_loop` finishes, you see output similar to:

```text
Wrote 3656 bytes to example.pftrace
```

## Step 7: Explore the trace in the Perfetto UI

Open [https://ui.perfetto.dev](https://ui.perfetto.dev) in your browser and drag `example.pftrace` onto the page. Expand the `./game_loop` process group to see all six tracks:

- The main thread track holds three `DrawGame` slices, each enclosing two `DrawPlayer` slices.
- Three worker thread tracks each run one `UpdatePhysics` slice before `DrawGame`. Each `pthread_create` call spawns a new thread.
- The `Framerate` counter track (`60 fps`) plots the three framerate samples (`58.5`, `60.0`, `59.2`).
- The `GameState` track shows `LOADING`, `RUNNING`, and `PAUSED`. Passing `NULL` clears it back to idle.

Click `UpdatePhysics` or `DrawGame` to see the red causal flow arrow between threads. Click `DrawPlayer` to inspect `debug.player_number` and `debug.player_name` in the bottom details panel:

![Perfetto UI walkthrough clicking slices and state track](/docs/images/sdk/c-sdk-tutorial-walkthrough.gif)

## Step 8: Query the trace with Trace Processor

You can query the trace with `trace_processor_shell` or the **Query (SQL)** page in the Perfetto UI.

Inspect slices and debug annotations:

```bash
trace_processor_shell -Q "
SELECT
  s.name,
  s.category,
  ROUND(s.dur / 1e6, 2) AS dur_ms,
  EXTRACT_ARG(s.arg_set_id, 'debug.player_number') AS player_number,
  EXTRACT_ARG(s.arg_set_id, 'debug.player_name') AS player_name
FROM slice s
ORDER BY s.ts;
" example.pftrace
```

Example output from running `./game_loop`:

```text
name           category   dur_ms  player_number  player_name
UpdatePhysics  physics    5.16    [NULL]         [NULL]
DrawGame       rendering  6.25    [NULL]         [NULL]
DrawPlayer     rendering  3.10    1              Alice
DrawPlayer     rendering  3.11    2              Bob
UpdatePhysics  physics    5.15    [NULL]         [NULL]
DrawGame       rendering  6.23    [NULL]         [NULL]
DrawPlayer     rendering  3.10    1              Alice
DrawPlayer     rendering  3.11    2              Bob
UpdatePhysics  physics    5.13    [NULL]         [NULL]
DrawGame       rendering  6.26    [NULL]         [NULL]
DrawPlayer     rendering  3.10    1              Alice
DrawPlayer     rendering  3.13    2              Bob
```

Query the `Framerate` counter track, `GameState` state track, and cross-thread flows:

```sql
-- Counter values and unit
SELECT t.name, t.unit, c.value
FROM counter c
JOIN counter_track t ON c.track_id = t.id
ORDER BY c.ts;

-- State transitions and durations
SELECT t.name AS track_name, s.value, s.category, ROUND(s.dur / 1e6, 2) AS dur_ms
FROM state s
JOIN track t ON s.track_id = t.id
ORDER BY s.ts;

-- Causal flow links
SELECT s_out.name AS from_slice, s_in.name AS to_slice
FROM flow f
JOIN slice s_out ON f.slice_out = s_out.id
JOIN slice s_in ON f.slice_in = s_in.id;
```

Example outputs:

```text
name       unit  value
Framerate  fps   58.500000
Framerate  fps   60.000000
Framerate  fps   59.200000

track_name  value    category   dur_ms
GameState   LOADING  rendering  8.24
GameState   RUNNING  rendering  53.88
GameState   PAUSED   rendering  6.15

from_slice     to_slice
UpdatePhysics  DrawGame
UpdatePhysics  DrawGame
UpdatePhysics  DrawGame
```

## Next steps

- Overlay your app events onto OS counters and scheduling data in [Recording app and system traces with the C SDK](/docs/getting-started/c-sdk-system-tracing.md).
- Browse copy-paste recipes for [slices and annotations](/docs/instrumentation/slices-and-annotations.md), [counters and states](/docs/instrumentation/counters-and-states.md), and [custom tracks and flows](/docs/instrumentation/tracks-flows-and-correlation.md).
- Look up every C macro and struct in the [C SDK API and macro reference](/docs/reference/c-sdk-api.md).
