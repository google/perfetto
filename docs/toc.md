- [Overview](#)

  - [What is Perfetto?](README.md)
  - [What is Tracing?](tracing-101.md)
  - [How do I start using Perfetto?](getting-started/start-using-perfetto.md)
  - [Community and getting help](community.md)

- [Getting Started](#)

  - [Tutorials](#)

    - [System Tracing](getting-started/system-tracing.md) {.tag-android .tag-linux}
    - [C SDK](getting-started/c-sdk.md) {.tag-sdk .tag-linux .tag-android}
    - [Java SDK (Android)](getting-started/java-sdk.md) {.tag-sdk .tag-android}
    - [Rust SDK](getting-started/rust-sdk.md) {.tag-sdk}
    - [C SDK: App and System Tracing](getting-started/c-sdk-system-tracing.md) {.tag-sdk}
    - [In-App Tracing (C++ SDK)](getting-started/in-app-tracing.md) {.tag-sdk}
    - [Memory Profiling](getting-started/memory-profiling.md) {.tag-android .tag-linux}
    - [CPU Profiling](getting-started/cpu-profiling.md) {.tag-android .tag-linux}
    - [Instrumenting with atrace](getting-started/atrace.md) {.tag-android}
    - [Instrumenting with ftrace](getting-started/ftrace.md) {.tag-linux .tag-android}
    - [Recording Chrome Traces](getting-started/chrome-tracing.md) {.tag-chrome}
    - [Importing Other Formats](getting-started/other-formats.md) {.tag-perf}
    - [Converting Data to Perfetto](getting-started/converting.md) {.tag-perf}

  - [Cookbooks](#)

    - [Recording Android Traces Locally](getting-started/local-android-trace-recording.md) {.tag-android}
    - [Analyzing Android Traces](getting-started/android-trace-analysis.md) {.tag-android}
    - [Analyzing Traces from the Command Line](getting-started/command-line-analysis.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Tracing on Linux](getting-started/linux-cookbook.md) {.tag-linux}
    - [Capturing Periodic Trace Snapshots](getting-started/periodic-trace-snapshots.md) {.tag-android .tag-linux}
    - [Using AI with Perfetto](getting-started/using-ai.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

  - [Case Studies](#)

    - [Debugging Memory Usage](case-studies/memory.md) {.tag-android}
    - [Scheduling Blockages](case-studies/scheduling-blockages.md) {.tag-android .tag-linux}

  - [Contributing](#)

    - [Getting Started](contributing/getting-started.md) {.tag-contrib}
    - [Common Tasks](contributing/common-tasks.md) {.tag-contrib}

- [Learning More](#)

  - [Concepts](#)

    - [Service Model](concepts/service-model.md) {.tag-android .tag-linux .tag-sdk}
    - [Buffers and Dataflow](concepts/buffers.md) {.tag-android .tag-linux .tag-sdk .tag-chrome}
    - [Trace Configuration](concepts/config.md) {.tag-android .tag-linux .tag-sdk .tag-chrome}
    - [Clock Synchronization](concepts/clock-sync.md) {.tag-android .tag-linux .tag-sdk .tag-chrome}
    - [Trace merging](concepts/merging-traces.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Concurrent Sessions](concepts/concurrent-tracing-sessions.md) {.tag-android .tag-linux .tag-sdk}

  - [Recording](#)

    - [Tracing in Background](learning-more/tracing-in-background.md) {.tag-android .tag-linux}
    - [Advanced Android Tracing](learning-more/android.md) {.tag-android}
    - [Symbolization and Deobfuscation](learning-more/symbolization.md) {.tag-android .tag-linux}
    - [Tracing across Reboots](data-sources/previous-boot-trace.md) {.tag-android .tag-linux}
    - [Custom Proto Extensions](instrumentation/extensions.md) {.tag-sdk .tag-android .tag-perf}
    - [heapprofd API](instrumentation/heapprofd-api.md) {.tag-sdk}
    - [Multi-machine recording](learning-more/multi-machine-tracing.md) {.tag-android .tag-linux}

  - [Data Sources](#)

    - [System](#)

      - [CPU Scheduling](data-sources/cpu-scheduling.md) {.tag-android .tag-linux}
      - [System Calls](data-sources/syscalls.md) {.tag-android .tag-linux}
      - [CPU Frequency](data-sources/cpu-freq.md) {.tag-android .tag-linux}
      - [Function Graph](data-sources/funcgraph.md) {.tag-android .tag-linux}
      - [GPU](data-sources/gpu.md) {.tag-android .tag-linux .tag-perf}

    - [Memory](#)

      - [Memory Counters](data-sources/memory-counters.md) {.tag-android .tag-linux}
      - [Allocation Profiler](data-sources/native-heap-profiler.md) {.tag-android .tag-linux}
      - [ART Heap Dumps](data-sources/java-heap-profiler.md) {.tag-android}

    - [Android](#)

      - [ATrace](data-sources/atrace.md) {.tag-android}
      - [Logcat](data-sources/android-log.md) {.tag-android}
      - [Frame Timeline](data-sources/frametimeline.md) {.tag-android}
      - [Battery & Power](data-sources/battery-counters.md) {.tag-android}
      - [Android Game Interventions](data-sources/android-game-intervention-list.md) {.tag-android}
      - [Android Aflags](data-sources/android-aflags.md) {.tag-android}
      - [Screen Recording](data-sources/video-frames.md) {.tag-android}

  - [Tracing SDK](#)

    - [Overview](instrumentation/tracing-sdk.md) {.tag-sdk .tag-android .tag-linux}
    - [Choosing an SDK](instrumentation/choosing-an-sdk.md) {.tag-sdk .tag-android .tag-linux}
    - [Slices, Instants, and Callstacks](instrumentation/slices-and-annotations.md) {.tag-sdk}
    - [Counters and State Tracks](instrumentation/counters-and-states.md) {.tag-sdk}
    - [Tracks, Flows, and Correlation](instrumentation/tracks-flows-and-correlation.md) {.tag-sdk}
    - [Typed Protos and Data Sources](instrumentation/custom-data-sources-and-protos.md) {.tag-sdk}
    - [Config, Testing, and Migration](instrumentation/production-and-migration.md) {.tag-sdk}
    - [How the SDKs Work](instrumentation/sdk-architecture.md) {.tag-sdk .tag-contrib}
    - [Migrating from C++ to C SDK](instrumentation/cpp-sdk-migration-and-legacy.md) {.tag-sdk}
    - [Track Events (C++ SDK)](instrumentation/track-events.md) {.tag-sdk .tag-chrome}

  - [Visualization](#)

    - [Perfetto UI](visualization/perfetto-ui.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Merging traces in the UI](visualization/merging-traces.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Data Explorer](visualization/data-explorer.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Flamegraphs and Call Trees](visualization/flamegraphs.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Opening Large Traces](visualization/large-traces.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Lazy Loading with Perfetto Exports](visualization/remote-parquet-traces.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Deep Linking](visualization/deep-linking-to-perfetto-ui.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Embedding the UI](visualization/embedding-the-ui.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Debug Tracks](analysis/debug-tracks.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Heap Dump Explorer](visualization/heap-dump-explorer.md) {.tag-android}
    - [Memscope & Memory Overview](visualization/memscope.md) {.tag-android .tag-linux}
    - [Google Drive Integration](visualization/google-drive.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

    - [Extending the UI](#)

      - [Overview](visualization/extending-the-ui.md) {.tag-android .tag-linux .tag-sdk .tag-perf}
      - [UI Automation](visualization/ui-automation.md) {.tag-android .tag-linux .tag-sdk .tag-perf}
      - [Commands Reference](visualization/commands-automation-reference.md) {.tag-android .tag-linux .tag-sdk .tag-perf}
      - [Extension Servers](visualization/extension-servers.md) {.tag-android .tag-linux .tag-sdk .tag-perf}
      - [Googler Features](visualization/googler-features.md) {.tag-android .tag-linux .tag-sdk .tag-perf}

  - [Trace Analysis](#)

    - [Getting Started](analysis/getting-started.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

    - [PerfettoSQL](#)

      - [Getting Started](analysis/perfetto-sql-getting-started.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Syntax](analysis/perfetto-sql-syntax.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Standard Library](analysis/stdlib-docs.autogen) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Style Guide](analysis/style-guide.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Backwards Compatibility](analysis/perfetto-sql-backcompat.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

    - [Trace Processor](#)

      - [C++ Library](analysis/trace-processor.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Python Library](analysis/trace-processor-python.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Batch Trace Processor](analysis/batch-trace-processor.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

    - [Merging traces from the command line](analysis/merging-traces.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Trace Summarization](analysis/trace-summary.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Converting from Perfetto](quickstart/traceconv.md) {.tag-android .tag-linux .tag-sdk .tag-chrome}

  - [FAQ](faq.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

- [Diving Deep](#)

  - [CLI Tools](#)

    - [trace_processor](reference/trace-processor-cli.md)
    - [perfetto](reference/perfetto-cli.md) {.tag-android .tag-linux}
    - [traced](reference/traced.md) {.tag-android .tag-linux}
    - [traced_probes](reference/traced_probes.md) {.tag-android .tag-linux}
    - [heap_profile](reference/heap_profile-cli.md) {.tag-android .tag-linux}
    - [tracebox](reference/tracebox.md) {.tag-android .tag-linux}

  - [Reference](#)

    - [Protos](#)

      - [Trace Config](reference/trace-config-proto.autogen) {.tag-android .tag-linux .tag-sdk .tag-chrome}
      - [Trace Packet](reference/trace-packet-proto.autogen) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

    - [PerfettoSQL](#)

      - [Prelude Tables](analysis/sql-tables.autogen) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Built-in Functions](analysis/builtin.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
      - [Stats Table](analysis/sql-stats.autogen) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}

    - [Tracing SDK](#)

      - [C SDK API](reference/c-sdk-api.md) {.tag-sdk}
      - [Java SDK API (Android)](reference/java-sdk-api.md) {.tag-sdk}
      - [Rust SDK API](reference/rust-sdk-api.md) {.tag-sdk}
      - [TrackEvent Config & SQL Schema](reference/track-event-config.md) {.tag-sdk}

    - [Synthetic Track Events](reference/synthetic-track-event.md) {.tag-perf}
    - [Kernel Track Events](reference/kernel-track-event.md) {.tag-android .tag-linux}
    - [Trace manifest format](reference/perfetto-manifest.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Perfetto export format](reference/parquet-format.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Extension Server Protocol](visualization/extension-server-protocol.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Embedding API](visualization/embedding-api-reference.md) {.tag-android .tag-linux .tag-sdk .tag-chrome .tag-perf}
    - [Android Version Notes](reference/android-version-notes.md) {.tag-android}

  - [Advanced Topics](#)

    - [Detached Mode](concepts/detached-mode.md) {.tag-android}
    - [Interceptors](instrumentation/interceptors.md) {.tag-sdk}
    - [Legacy (v1) Metrics](analysis/metrics.md) {.tag-android}
    - [Multi-machine architecture](deployment/multi-machine-architecture.md) {.tag-android .tag-linux}
    - [BigTrace (Single Machine)](deployment/deploying-bigtrace-on-a-single-machine.md) {.tag-android .tag-perf}
    - [BigTrace on Kubernetes](deployment/deploying-bigtrace-on-kubernetes.md) {.tag-android .tag-perf}

  - [Contributing](#)

    - [Building](contributing/build-instructions.md) {.tag-contrib}
    - [Testing](contributing/testing.md) {.tag-contrib}

    - [UI Development](#)

      - [Getting Started](contributing/ui-getting-started.md) {.tag-contrib}
      - [Plugins](contributing/ui-plugins.md) {.tag-contrib}

    - [Releases](#)

      - [SDK Release](contributing/sdk-releasing.md) {.tag-contrib}
      - [Python Release](contributing/python-releasing.md) {.tag-contrib}
      - [UI Release](visualization/perfetto-ui-release-process.md) {.tag-contrib}

    - [Become a Committer](contributing/become-a-committer.md) {.tag-contrib}
    - [Chrome Branches](contributing/chrome-branches.md) {.tag-contrib}
    - [SQLite Upgrade](contributing/sqlite-upgrade-guide.md) {.tag-contrib}

  - [Design Documents](#)

    - [Core](#)

      - [API and ABI Surface](design-docs/api-and-abi.md) {.tag-contrib}
      - [Life of a Tracing Session](design-docs/life-of-a-tracing-session.md) {.tag-contrib}
      - [Security Model](design-docs/security-model.md) {.tag-contrib}
      - [Trace Buffer V2](design-docs/trace-buffer.md) {.tag-contrib}

    - [Infrastructure](#)

      - [ProtoZero](design-docs/protozero.md) {.tag-contrib}
      - [LockFreeTaskRunner](design-docs/lock-free-task-runner.md) {.tag-contrib}

    - [Trace Processor](#)

      - [Architecture](design-docs/trace-processor-architecture.md) {.tag-contrib}
      - [Batch Trace Processor](design-docs/batch-trace-processor.md) {.tag-contrib}

    - [UI](#)

      - [Data Explorer Architecture](design-docs/data-explorer-architecture.md) {.tag-contrib}

    - [Profiling](#)

      - [Heapprofd Design](design-docs/heapprofd-design.md) {.tag-contrib}
      - [Heapprofd Wire Protocol](design-docs/heapprofd-wire-protocol.md) {.tag-contrib}
      - [Heapprofd Sampling](design-docs/heapprofd-sampling.md) {.tag-contrib}
      - [pprof Support](design-docs/pprof-support.md) {.tag-contrib}

    - [Other](#)

      - [Statsd Checkpoint Atoms](design-docs/checkpoint-atoms.md) {.tag-contrib}
      - [Perfetto CI](design-docs/continuous-integration.md) {.tag-contrib}
