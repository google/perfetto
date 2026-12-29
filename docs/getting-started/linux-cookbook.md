# Cookbook: Tracing on Linux

This page has recipes for profiling and tracing native programs on Linux, both
on a normal Linux machine and on embedded targets (Yocto, QNX and similar). It
covers building your binary so it can be symbolized, recording a few common
kinds of trace, and symbolizing them afterwards.

The recipes only cover the common cases. For more detail see:

- [Recording system traces](/docs/getting-started/system-tracing.md)
- [CPU profiling and perf counters](/docs/getting-started/cpu-profiling.md)
- [Native heap profiling](/docs/data-sources/native-heap-profiler.md)
- [Kernel function graph tracing](/docs/data-sources/funcgraph.md)
- [Symbolization and deobfuscation](/docs/learning-more/symbolization.md)

## Setup: tools and permissions {#setup}

Most recipes on this page use these two tools:

- `tracebox` records traces. It is a statically linked binary containing
  `traced`, `traced_probes` and all the data sources.
  ```bash
  curl -LO https://get.perfetto.dev/tracebox
  chmod +x tracebox
  ```
- `trace_processor` runs on the host. Here we use it to symbolize and convert
  traces. The download is a small Python script which fetches the native binary
  for your platform the first time you run it.
  ```bash
  curl -LO https://get.perfetto.dev/trace_processor
  chmod +x trace_processor
  ```

Recording from ftrace and `perf_event_open` needs elevated privileges. The
easiest thing to do is run `tracebox` as root (`sudo ./tracebox ...`). If you
don't want to do that, you can run the following after each boot instead:

```bash
# ftrace-based data sources (scheduling, function_graph, ...).
sudo chown -R $USER /sys/kernel/tracing

# perf / callstack sampling (linux.perf).
echo -1 | sudo tee /proc/sys/kernel/perf_event_paranoid

# Resolve KERNEL symbol names (kallsyms). Needed for kernel frames in
# callstacks and for the function_graph recipe below.
echo 0  | sudo tee /proc/sys/kernel/kptr_restrict
```

## Building binaries Perfetto can symbolize {#building-with-symbols}

The CPU and heap profilers record native callstacks as raw instruction
addresses. To turn these into function names, files and line numbers, the
machine doing the symbolization needs unstripped ELF binaries with the same
Build ID as the ones which ran on the target. You need to set this up before you
record.

First, compile with `-g`. This adds DWARF debug info without changing the
generated code:

```bash
gcc -g -O2 -o myapp myapp.c        # or clang, same flags
```

We recommend profiling with optimizations on (e.g. `-O2`), as otherwise you are
measuring code which is different from what you ship.

Next, check that the binary has a GNU Build ID. Modern toolchains add one by
default:

```bash
readelf -n ./myapp | grep -A1 'Build ID'
```

Perfetto uses the Build ID to match a binary on disk to the mapping recorded in
the trace. If you rebuild with different code, the Build ID changes and Perfetto
won't use the new binary to symbolize the old trace, as the function names would
be wrong.

The target doesn't need the debug info. If you want to deploy a stripped binary,
split the debug info into a separate file and keep that on your host. The
filenames don't have to match because the lookup is by Build ID:

```bash
gcc -g -O2 -o myapp myapp.c

# Split debug info into a sidecar, linked back by Build ID.
objcopy --only-keep-debug myapp myapp.debug
objcopy --strip-debug --add-gnu-debuglink=myapp.debug myapp

# Deploy the small, stripped `myapp` to the target.
# Keep `myapp.debug` (or the original unstripped binary) on your host.
```

For libraries which come from your distribution, install the matching `-dbg`,
`-dbgsym` or `debuginfo` package on your host. These put the symbols under
`/usr/lib/debug`.

## Recipe: CPU profiling with full symbols {#cpu-profiling}

This recipe gets you a flamegraph of where a process spends its CPU time. The
[CPU profiling guide](/docs/getting-started/cpu-profiling.md) explains the
concepts in more detail.

Start by building your program with symbols as described
[above](#building-with-symbols).

Then save the following config as `cpu.cfg`, changing `target_cmdline` to a
substring of your process name. It samples each CPU 100 times per second,
unwinding only when your process is running, and also records scheduling data:

```protobuf
duration_ms: 10000

buffers {
  size_kb: 65536
  fill_policy: DISCARD
}

# Periodic callstack sampling, scoped to one process.
data_sources {
  config {
    name: "linux.perf"
    perf_event_config {
      timebase {
        counter: SW_CPU_CLOCK
        frequency: 100
        timestamp_clock: PERF_CLOCK_MONOTONIC
      }
      callstack_sampling {
        scope {
          target_cmdline: "myapp"
        }
        # Also unwind into the kernel. Needs kptr_restrict lowered (see Setup).
        kernel_frames: true
      }
    }
  }
}

# Scheduling context on the same timeline.
data_sources {
  config {
    name: "linux.ftrace"
    ftrace_config {
      ftrace_events: "sched/sched_switch"
      ftrace_events: "sched/sched_waking"
    }
  }
}

# Process and thread names.
data_sources {
  config {
    name: "linux.process_stats"
    process_stats_config {
      scan_all_processes_on_start: true
    }
  }
}
```

Record the trace (see [Setup](#setup) for how to get `tracebox` and the
permissions it needs):

```bash
sudo ./tracebox -c cpu.cfg --txt -o /tmp/trace.pftrace
```

Kernel frames are symbolized while recording, using kallsyms. Userspace frames
are still raw addresses at this point.

To symbolize those, use `trace_processor bundle`, which writes a new file
containing both the trace and the symbols. It looks for binaries at the paths
recorded in the trace, so if you recorded on the same machine it should find
them without any extra flags:

```bash
# llvm-symbolizer must be on $PATH, e.g. `sudo apt install llvm`.
./trace_processor bundle /tmp/trace.pftrace /tmp/trace.bundle
```

If your symbols are somewhere else, e.g. in a build directory or an embedded
sysroot, pass the paths explicitly:

```bash
./trace_processor bundle \
  --symbol-paths /path/to/sysroot/usr/lib/debug,/path/to/build/out \
  --verbose \
  /tmp/trace.pftrace /tmp/trace.bundle
```

Open `/tmp/trace.bundle` in the [Perfetto UI](https://ui.perfetto.dev) and
select a time range containing samples to see the flamegraph. If you get "could
not find library" errors or frames are missing names, see the
[symbolization guide](/docs/learning-more/symbolization.md#callstacks).

You can also convert the trace to [pprof](https://github.com/google/pprof)
profiles:

```bash
./trace_processor convert profile --perf /tmp/trace.pftrace
```

## Recipe: Native heap (memory) profiling {#heap-profiling}

This recipe shows which callstacks allocated the most native (malloc) memory. On
Linux, the easiest way to do this is with the `heap_profile` script, which
starts your binary with the profiler preloaded.

Download the script:

```bash
curl -LO https://raw.githubusercontent.com/google/perfetto/main/tools/heap_profile
chmod +x heap_profile
```

Then use it to run your binary:

```bash
python3 heap_profile host -- ./myapp --some-flag
```

The script downloads `tracebox` and `libheapprofd_glibc_preload.so` for you.
When your program exits, or you press `Ctrl-C`, it writes a `raw-trace` file and
one pprof file per process to a directory in `/tmp` and prints the path. There
is no separate symbolization step, as the binaries are already on the machine.

Open `raw-trace` in the [Perfetto UI](https://ui.perfetto.dev) to see the
flamegraph. For other options, such as the sampling interval or using your own
preload library, see
[native heap profiler: Linux support](/docs/data-sources/native-heap-profiler.md#non-android-linux-support).

## Recipe: Kernel function graph tracing {#funcgraph}

This recipe records which kernel functions ran and how long each one took. The
config below traces `__schedule` and the functions it calls, up to 10 levels
deep. Save it as `funcgraph.cfg`:

```protobuf
duration_ms: 10000

buffers {
  size_kb: 65536
  fill_policy: DISCARD
}

data_sources {
  config {
    name: "linux.ftrace"
    ftrace_config {
      # Without this, functions show as hex addresses.
      symbolize_ksyms: true
      enable_function_graph: true
      function_graph_roots: "__schedule"
      function_graph_max_depth: 10
    }
  }
}
```

Record the trace. This one has to be run as root:

```bash
sudo ./tracebox -c funcgraph.cfg --txt -o /tmp/funcgraph.pftrace
```

Open `/tmp/funcgraph.pftrace` in the UI. Each thread has a `Funcgraph` track
with the calls shown as nested slices.

If you see hex addresses instead of function names, check that `symbolize_ksyms`
is set in the config and record again. You can't add these symbols afterwards
with `trace_processor bundle`.

Your kernel needs to be built with `CONFIG_FUNCTION_GRAPH_TRACER`. See the
[function graph data source](/docs/data-sources/funcgraph.md) page for the other
requirements and the filtering options.

## Recipe: Finding why a thread is blocked {#blocked-thread}

This recipe helps you find out why a thread keeps getting descheduled, e.g.
because of lock contention, priority inversion or a blocking syscall.

Sampling on a timer doesn't help much here because a blocked thread isn't
running. Instead, you can use the `sched/sched_switch` tracepoint as the perf
`timebase`, which records a callstack every time a thread is descheduled. You
can do the same with `sched/sched_waking` to see what woke it up.

WARNING: The [Android cookbook](/docs/getting-started/android-trace-analysis.md)
uses the `blocked_function` field for this, which comes from the
`sched/sched_blocked_reason` ftrace event. This is an Android kernel feature and
generally doesn't exist on upstream or desktop Linux kernels.

Save the following config as `blocked.cfg` and change the `comm` filters to
match your process. Without the `filter`, you would get a sample for every
context switch on the machine, which can overrun the sampler:

```protobuf
duration_ms: 10000

buffers {
  size_kb: 102400
  fill_policy: DISCARD
}

data_sources {
  config {
    name: "linux.perf"
    perf_event_config {
      timebase {
        period: 1
        tracepoint {
          name: "sched/sched_switch"
          filter: "prev_comm ~ \"*myapp*\" || next_comm ~ \"*myapp*\""
        }
        timestamp_clock: PERF_CLOCK_MONOTONIC
      }
      callstack_sampling {
        kernel_frames: true
      }
      ring_buffer_pages: 2048
    }
  }
}
```

Record with `sudo ./tracebox -c blocked.cfg --txt -o ...` and symbolize with
`./trace_processor bundle ...`, as in the
[CPU profiling recipe](#cpu-profiling).

The
[scheduling blockages case study](/docs/case-studies/scheduling-blockages.md)
works through a real example of this, using both `sched_switch` and
`sched_waking`, and shows how to interpret the callstacks.
