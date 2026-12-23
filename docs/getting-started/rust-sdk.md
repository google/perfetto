# Recording traces with the Rust SDK

NOTE: The Rust SDK (`contrib/rust-sdk/`, published on crates.io as [`perfetto-sdk`](https://crates.io/crates/perfetto-sdk)) wraps the Perfetto C SDK (`libperfetto_c`). [David Reveman](https://github.com/dreveman) and other Meta engineers maintain it.

In this tutorial, you instrument a small Rust program with `perfetto-sdk` and `#[tracefn]`. You capture slices, counters, and cross-thread flows into `rust_example.pftrace`. Then you inspect the trace in the Perfetto UI and Trace Processor:

![Rust SDK trace in the Perfetto UI](/docs/images/sdk/rust-sdk-tutorial-ui.png)

## Prerequisites

- Rust 1.85+ (edition 2024) and Cargo
- A C++17 compiler (the default `vendored` feature in `perfetto-sdk-sys` uses it to build `perfetto_c`)

## Step 1: Create a Cargo project and add dependencies

Create a new binary crate and add `perfetto-sdk` and `perfetto-sdk-derive` to `Cargo.toml`:

```toml
[package]
name = "rust_game_loop"
version = "0.1.0"
edition = "2024"

[dependencies]
perfetto-sdk = "1"
perfetto-sdk-derive = "1"
```

By default, `perfetto-sdk` enables the `vendored` feature. That feature compiles and statically links the bundled C SDK without external libraries. To link against an external `libperfetto_c`, disable default features and set `PERFETTO_SYS_LIB_DIR` and `PERFETTO_SYS_INCLUDE_DIR`.

## Step 2: Write the instrumented program

Replace `src/main.rs` with the self-contained example below. It registers two categories (`rendering` and `physics`) and instruments `draw_player` with `#[tracefn("rendering")]`. It also links a physics worker thread to `DrawGame` with a flow, reports `Framerate`, and writes `rust_example.pftrace`.

```rust
use perfetto_sdk::{
    heap_buffer::HeapBuffer,
    pb_msg::{PbMsg, PbMsgWriter},
    producer::*,
    protos::config::{
        data_source_config::DataSourceConfig,
        trace_config::{TraceConfig, TraceConfigBufferConfig, TraceConfigDataSource},
        track_event::track_event_config::TrackEventConfig,
    },
    scoped_track_event,
    tracing_session::TracingSession,
    track_event::*,
    track_event_begin, track_event_categories, track_event_counter, track_event_end,
    track_event_instant,
};
use perfetto_sdk_derive::tracefn;
use std::{
    error::Error,
    sync::{Arc, Mutex},
    thread,
    time::Duration,
};

track_event_categories! {
    pub mod game_categories {
        ("rendering", "Frame rendering events", []),
        ("physics", "Physics simulation events", ["sim"]),
    }
}
use game_categories as perfetto_te_ns;

// Automatically emits a "draw_player" slice and captures all parameters as debug args.
#[tracefn("rendering")]
fn draw_player(player_number: u64, x: f64) {
    let _ = (player_number, x);
    thread::sleep(Duration::from_millis(3));
}

fn build_trace_config() -> Vec<u8> {
    let writer = PbMsgWriter::new();
    let hb = HeapBuffer::new(writer.stream_writer());
    let mut msg = PbMsg::new(&writer).unwrap();
    {
        let mut cfg = TraceConfig { msg: &mut msg };
        cfg.set_buffers(|buf: &mut TraceConfigBufferConfig| {
            buf.set_size_kb(1024);
        });
        cfg.set_data_sources(|ds: &mut TraceConfigDataSource| {
            ds.set_config(|ds_cfg: &mut DataSourceConfig| {
                ds_cfg.set_name("track_event");
                ds_cfg.set_track_event_config(|te_cfg: &mut TrackEventConfig| {
                    te_cfg.set_enabled_categories("rendering");
                    te_cfg.set_enabled_categories("physics");
                });
            });
        });
    }
    msg.finalize();
    let size = writer.stream_writer().get_written_size();
    let mut buf = vec![0u8; size];
    hb.copy_into(&mut buf);
    buf
}

fn main() -> Result<(), Box<dyn Error>> {
    let out_path = std::env::args()
        .nth(1)
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| std::env::temp_dir().join("rust_example.pftrace"));

    // 1. Initialize the in-process backend, TrackEvent machinery, and categories.
    Producer::init(
        ProducerInitArgsBuilder::new()
            .backends(Backends::IN_PROCESS)
            .build(),
    );
    TrackEvent::init();
    game_categories::register()?;

    // 2. Register a process-scoped counter track.
    let fps_track = TrackEventTrack::register_counter_track(
        "Framerate",
        TrackEventTrack::process_track_uuid(),
    )?;

    // 3. Start an in-process tracing session.
    let cfg = build_trace_config();
    let mut session = TracingSession::in_process()?;
    session.setup(&cfg);
    session.start_blocking();

    // 4. Simulate 3 frames with a worker thread linked via a flow.
    let fps_values = [58.5_f64, 60.0, 59.2];
    for frame in 1..=3_u64 {
        let flow_id = 1000 + frame;
        let worker = thread::spawn(move || {
            let flow = TrackEventFlow::process_scoped_flow(flow_id);
            track_event_begin!("physics", "UpdatePhysics", |ctx: &mut EventContext| {
                ctx.add_debug_arg("frame_id", TrackEventDebugArg::Uint64(frame));
                ctx.set_flow(&flow);
            });
            thread::sleep(Duration::from_millis(4));
            track_event_end!("physics");
        });
        worker.join().unwrap();

        {
            let flow = TrackEventFlow::process_scoped_flow(flow_id);
            scoped_track_event!("rendering", "DrawGame", |ctx: &mut EventContext| {
                ctx.add_debug_arg("frame_id", TrackEventDebugArg::Uint64(frame));
                ctx.set_terminating_flow(&flow);
            });
            draw_player(1, 12.5 * frame as f64);
            draw_player(2, 24.0 * frame as f64);
            track_event_counter!("rendering", |ctx: &mut EventContext| {
                ctx.set_track(&fps_track);
                ctx.set_counter(TrackEventCounter::Double(
                    fps_values[(frame - 1) as usize],
                ));
            });
        }
        track_event_instant!("rendering", "VSync");
        thread::sleep(Duration::from_millis(3));
    }

    // 5. Flush, stop, and save the trace bytes.
    session.flush_blocking(Duration::from_secs(5));
    session.stop_blocking();

    let trace_data = Arc::new(Mutex::new(Vec::<u8>::new()));
    let trace_data_clone = Arc::clone(&trace_data);
    session.read_trace_blocking(move |chunk, _has_more| {
        trace_data_clone.lock().unwrap().extend_from_slice(chunk);
    });
    let bytes = trace_data.lock().unwrap();
    std::fs::write(&out_path, &*bytes)?;
    println!("Wrote {} bytes to {}", bytes.len(), out_path.display());
    Ok(())
}
```

NOTE: `TrackEventFlow` does not implement `Copy`, so pass the `u64` flow ID across threads and construct `TrackEventFlow::process_scoped_flow(flow_id)` on each side.

## Step 3: Build and run

```bash
cargo run -- rust_example.pftrace
```

Expected output:

```text
Wrote 3635 bytes to rust_example.pftrace
```

## Step 4: Inspect in the Perfetto UI and Trace Processor

Open [https://ui.perfetto.dev](https://ui.perfetto.dev) in your browser and drag `rust_example.pftrace` onto the page. Click any `draw_player` slice to see `debug.player_number` and `debug.x` captured by `#[tracefn("rendering")]`. Click `DrawGame` to see the incoming flow arrow from `UpdatePhysics`, and hover the `VSync` instants after each frame.

Check the same trace from the command line with `trace_processor_shell`:

```bash
trace_processor_shell -Q "
SELECT
  s.name,
  s.category,
  ROUND(s.dur / 1e6, 2) AS dur_ms,
  EXTRACT_ARG(s.arg_set_id, 'debug.player_number') AS player_number,
  EXTRACT_ARG(s.arg_set_id, 'debug.x') AS x
FROM slice s
ORDER BY s.ts;
" rust_example.pftrace
```

Example output (first two of three frames shown):

```text
name           category   dur_ms  player_number  x
UpdatePhysics  physics    4.32    [NULL]         [NULL]
DrawGame       rendering  6.39    [NULL]         [NULL]
draw_player    rendering  3.13    1              12.5
draw_player    rendering  3.13    2              24.0
VSync          rendering  0.00    [NULL]         [NULL]
UpdatePhysics  physics    4.18    [NULL]         [NULL]
DrawGame       rendering  6.32    [NULL]         [NULL]
draw_player    rendering  3.12    1              25.0
draw_player    rendering  3.14    2              48.0
VSync          rendering  0.00    [NULL]         [NULL]
...
```

## Step 5: Optional integrations (`tracing` crate and system mode)

### Bridge existing `tracing` crate spans

If your application already uses the [`tracing`](https://crates.io/crates/tracing) crate, add `tracing-perfetto-sdk` to forward spans and events into Perfetto:

```toml
[dependencies]
tracing = "0.1"
tracing-subscriber = "0.3"
tracing-perfetto-sdk = "1"
```

Initialize the backend and install `PerfettoLayer` on the subscriber registry:

```rust
use tracing_subscriber::prelude::*;

tracing_perfetto_sdk::init_in_process(); // or init_system() for traced
tracing_subscriber::registry()
    .with(tracing_perfetto_sdk::PerfettoLayer::new())
    .init();

let _span = tracing::info_span!("DrawGame", frame = 1).entered();
tracing::info!(player = 1, "drawing player");
```

Spans emit duration slices and events emit instants. Fields become debug annotations, and source locations attach automatically under `"tracing"`.

### GPU event protos and TrackEvent extensions

Add `perfetto-sdk-protos-gpu = "1"` to emit GPU counter, render-stage, or
Vulkan packets inside a custom data source via `TracePacketExt`:

```rust
use perfetto_sdk_protos_gpu::protos::trace::trace_packet::prelude::*;
use perfetto_sdk_protos_gpu::protos::trace::gpu::gpu_counter_event::*;

fn emit_gpu_counter(packet: &mut perfetto_sdk::protos::trace::trace_packet::TracePacket) {
    packet.set_gpu_counter_event(|event: &mut GpuCounterEvent| {
        event.set_counters(|counter: &mut GpuCounterEventGpuCounter| {
            counter.set_counter_id(1);
            counter.set_double_value(42.0);
        });
    });
}
```

The same crate also defines GPU TrackEvent extensions (such as `gpu_api`) that
you can attach through `set_proto_fields`:

```rust
use perfetto_sdk::{track_event::*, track_event_categories, track_event_instant};
use perfetto_sdk_protos_gpu::protos::trace::gpu::gpu_track_event::{
    GpuApi, TrackEventExtFieldNumber,
};

track_event_categories! {
    pub mod perfetto_te_ns {
        ("rendering", "Frame rendering events", []),
    }
}

track_event_instant!("rendering", "cuLaunchKernel", |ctx: &mut EventContext| {
    ctx.set_proto_fields(&TrackEventProtoFields {
        fields: &[TrackEventProtoField::VarInt(
            TrackEventExtFieldNumber::GpuApi as u32,
            GpuApi::GpuApiCuda as u64,
        )],
    });
});
```

### Switch to system tracing

To record your Rust app alongside OS scheduling and counters via `traced` and `perfetto`, change two things. Replace `Backends::IN_PROCESS` with `Backends::SYSTEM` (or `Backends::IN_PROCESS | Backends::SYSTEM`) and remove the `TracingSession` code. See [Recording app and system traces with the C SDK](/docs/getting-started/c-sdk-system-tracing.md).

## Next steps

- Look up all six Rust crates, macros, GPU proto extensions, and `DataSource` APIs in the [Rust SDK API reference](/docs/reference/rust-sdk-api.md).
- Explore cross-language recipes for [slices and annotations](/docs/instrumentation/slices-and-annotations.md), [counters](/docs/instrumentation/counters-and-states.md), [custom tracks and flows](/docs/instrumentation/tracks-flows-and-correlation.md), and [custom data sources](/docs/instrumentation/custom-data-sources-and-protos.md).
- Browse runnable examples in [/contrib/rust-sdk/perfetto/examples](/contrib/rust-sdk/perfetto/examples).
