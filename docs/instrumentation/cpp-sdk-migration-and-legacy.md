# Migrating from the C++ SDK to the C SDK

The C++ SDK (`perfetto.h` and `perfetto.cc`) is in maintenance mode with no new features planned. Its docs remain at [C++ SDK quickstart](/docs/getting-started/in-app-tracing.md) and [C++ TrackEvent guide](/docs/instrumentation/track-events.md). C SDK ABI stability is targeted for the end of 27Q1. Teams moving to it can translate C++ calls to the C equivalents below.

## {#api-map} Side-by-side API mapping

| Feature | C++ SDK (`perfetto.h`) to C SDK (`perfetto_c.h`) |
| --- | --- |
| Amalgamated files | C++ `perfetto.h`, `perfetto.cc`<br>C `perfetto_c.h`, `perfetto_c.cc` |
| Initialize backends | C++ `perfetto::Tracing::Initialize(args)` with `perfetto::kInProcessBackend`<br>C `PerfettoProducerInit(args)` with `PERFETTO_PRODUCER_INIT_ARGS_INIT()` and `PERFETTO_BACKEND_IN_PROCESS` |
| Register TrackEvent | C++ `perfetto::TrackEvent::Register()`<br>C `PerfettoTeInit()` + `PERFETTO_TE_REGISTER_CATEGORIES(MY_CATS)` |
| Define categories | C++ `PERFETTO_DEFINE_CATEGORIES(...)` + `PERFETTO_TRACK_EVENT_STATIC_STORAGE()`<br>C `#define MY_CATS(C) C(rendering, "rendering", "desc", "gfx")` + `PERFETTO_TE_CATEGORIES_DEFINE(MY_CATS)` |
| Scoped slice (C++17) | C++ `TRACE_EVENT("rendering", "Draw")`<br>C `PERFETTO_TE_SCOPED(rendering, PERFETTO_TE_SLICE("Draw"))` *(default thread track only)* |
| Manual begin / end | C++ `TRACE_EVENT_BEGIN("rendering", "Draw")` / `TRACE_EVENT_END("rendering")`<br>C `PERFETTO_TE(rendering, PERFETTO_TE_SLICE_BEGIN("Draw"))` / `PERFETTO_TE_SLICE_END()` |
| Instant event | C++ `TRACE_EVENT_INSTANT("rendering", "VSync")`<br>C `PERFETTO_TE(rendering, PERFETTO_TE_INSTANT("VSync"))` |
| Debug arguments | C++ `TRACE_EVENT("cat", "Op", "n", count, "s", str)`<br>C `PERFETTO_TE(cat, PERFETTO_TE_SLICE_BEGIN("Op"), PERFETTO_TE_ARG_UINT64("n", count), PERFETTO_TE_ARG_STRING("s", str))` |
| Dynamic event name | C++ `TRACE_EVENT("cat", perfetto::DynamicString{s})`<br>C `PERFETTO_TE(cat, PERFETTO_TE_SLICE_BEGIN(s), PERFETTO_TE_NO_INTERN())` |
| Dynamic category | C++ `perfetto::DynamicCategory dyn{"foo"}` with `TRACE_EVENT_BEGIN(dyn, "Op")`<br>C `PERFETTO_TE_DYNAMIC_CATEGORY` with `PERFETTO_TE_DYNAMIC_CATEGORY_STRING` (`"foo"`) |
| Category enabled check | C++ `TRACE_EVENT_CATEGORY_ENABLED("rendering")`<br>C `PERFETTO_TE_IS_CATEGORY_ENABLED(rendering)` |
| Category state callback | C++ `perfetto::TrackEvent::AddSessionObserver(...)`<br>C `PerfettoTeCategorySetCallback(&rendering, cb, user_arg)` |
| Counter value | C++ `TRACE_COUNTER("cat", "FPS", 60.0)`<br>C `PERFETTO_TE(cat, PERFETTO_TE_COUNTER(), PERFETTO_TE_REGISTERED_TRACK(&fps), PERFETTO_TE_DOUBLE_COUNTER(60.0))` |
| Counter track with units | C++ `perfetto::CounterTrack("FPS", "fps").set_unit_multiplier(1)`<br>C `PerfettoTeCounterTrackParamsDefault()`, set `p.unit_name = "fps"`, then `PerfettoTeCounterTrackRegister(&fps, "FPS", PerfettoTeProcessTrackUuid(), p)` |
| State track | C++ `perfetto::StateTrack st("State")` + `TRACE_STATE("cat", "RUNNING", st)`<br>C `PerfettoTeStateTrackRegister(...)` + `PERFETTO_TE(cat, PERFETTO_TE_STATE("RUNNING"), PERFETTO_TE_REGISTERED_TRACK(&st))` |
| Async / named track | C++ `perfetto::NamedTrack("Name", id)` (or `perfetto::Track(id)` + `SetTrackDescriptor`)<br>C `PERFETTO_TE_NAMED_TRACK("Name", id, PerfettoTeProcessTrackUuid())` or `PerfettoTeNamedTrackRegister(...)` |
| Process-scoped flow | C++ `perfetto::Flow::ProcessScoped(id)`<br>C `PERFETTO_TE_FLOW` with `PerfettoTeProcessScopedFlow(id)` |
| Named-scope flow | C++ `perfetto::Flow::Global(id, "scope")` / `Flow::ProcessScoped(id, "scope")`<br>C `PERFETTO_TE_FLOW` with `PerfettoTeNamedGlobalFlow(id, "scope")` / `PerfettoTeNamedProcessScopedFlow(id, "scope")` |
| Terminating flow | C++ `perfetto::TerminatingFlow::ProcessScoped(id)`<br>C `PERFETTO_TE_TERMINATING_FLOW` with `PerfettoTeProcessScopedFlow(id)` |
| Custom timestamp | C++ `TRACE_EVENT_INSTANT("cat", "Op", ts_ns)`<br>C `PERFETTO_TE(cat, PERFETTO_TE_INSTANT("Op"), PERFETTO_TE_TIMESTAMP(ts))` |
| Typed proto fields | C++ `TRACE_EVENT("cat", "Op", [&](perfetto::EventContext ctx) { ... })`<br>C `PERFETTO_TE(cat, PERFETTO_TE_INSTANT("Op"), PERFETTO_TE_PROTO_FIELDS(...))` |
| Flush | C++ `perfetto::TrackEvent::Flush()`<br>C `PERFETTO_TE_FLUSH()` or `PerfettoTracingSessionFlushBlocking(session, 5000)` |
| Activate trigger | C++ `perfetto::Tracing::ActivateTriggers({"name"}, 5000)`<br>C `PerfettoProducerActivateTrigger("name", 5000)` |
| Custom data source | C++ `class MyDs : public perfetto::DataSource<MyDs> { ... }`<br>C `static struct PerfettoDs my_ds = PERFETTO_DS_INIT()` + `PerfettoDsRegister(&my_ds, "name", params)` |
| Tracing session | C++ `perfetto::Tracing::NewTrace()`<br>C `PerfettoTracingSessionCreate` with `PERFETTO_BACKEND_IN_PROCESS` |

## {#semantic-diffs} Behavioral differences to check when migrating

Check these six differences before migrating production trace configurations or tests:

1. **Unmatched categories default to disabled.** An empty `track_event_config {}` captures non-slow and non-debug categories in C++, and captures nothing in C. Add `enabled_categories` (or `"*"`) to every configuration. When `disabled_tags` is omitted, both SDKs default it to `["slow", "debug"]`.
2. **Wildcard matching and pass order differ.**
   - `NameMatchesPattern()` in `category_utils.cc` checks only the prefix before the first `'*'`. Characters after it are ignored (`"*net*"` behaves like `"*"`, and `"a.*.b"` behaves like `"a.*"`).
   - The C++ SDK runs 3 passes (exact, prefix glob, `"*"`) and checks `disabled_*` before `enabled_tags`. The C SDK runs `"*"` in the pattern pass with `"net.*"`, and checks `enabled_tags` before `disabled_categories` and `disabled_tags`.
   - As a result, `enabled_categories: "*"` overrides `disabled_categories: "net.*"` in the C SDK. Exact disables like `disabled_categories: "net.debug"` still win in the exact-match pass.
3. `PERFETTO_TE_SCOPED` cannot take a custom track. Passing a track extra starts the slice on the custom track and ends a slice on the thread track. Use paired `PERFETTO_TE_SLICE_BEGIN` and `PERFETTO_TE_SLICE_END` for custom tracks.
4. **Privacy filtering is not yet implemented in the C SDK.** `filter_debug_annotations` and `filter_dynamic_event_names` work only in the C++ SDK today. C SDK support is coming over the next few months.
5. **Other C++-only features.** `TracedValue` nested dicts/arrays, multi-category events (`"cat1,cat2"`), and `enable_thread_time_sampling` work only in the C++ SDK. Structured args and multi-category events are coming to the C SDK soon.
6. **In-process trace readback.** `PerfettoTracingSessionSetup(session, cfg, len)` reads trace bytes via `PerfettoTracingSessionReadTraceBlocking` instead of streaming to a file descriptor (`Setup(cfg, fd)`).

## {#interop} Coexistence and incremental migration

Both SDKs emit `perfetto.protos.TrackEvent` packets and produce compatible flow IDs (`PerfettoTeNamedGlobalFlow` matches `perfetto::Flow::Global` with a named scope). Under the system backend (`traced`), separate processes or shared libraries write into the same trace. You can migrate service by service without changing downstream Trace Processor SQL queries.

Do not initialize both the C++ and C in-process backends inside the same process. Each maintains a separate in-process tracing service instance.

## See also

- [Choosing a tracing SDK](/docs/instrumentation/choosing-an-sdk.md)
- [Recording traces with the C SDK](/docs/getting-started/c-sdk.md)
- [C++ SDK quickstart](/docs/getting-started/in-app-tracing.md)
- [C++ TrackEvent guide](/docs/instrumentation/track-events.md)
