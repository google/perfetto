# Cookbook: Recording Android Traces Locally

This page has recipes for recording traces on Android when you can't just press
record at the right moment:

- [Tracing Android boot](#boot-tracing)
- [Capturing a heap dump on OutOfMemoryError](#oom-heap-dump)

You need a host with `adb` access to the device. If you have never recorded a
trace before, start with the
[system tracing tutorial](/docs/getting-started/system-tracing.md). For more
detail on the topics covered here, see:

- [Trace configuration](/docs/concepts/config.md)
- [ART heap dumps](/docs/data-sources/java-heap-profiler.md)
- [Analysing Android traces](/docs/getting-started/android-trace-analysis.md)

## Recipe: Tracing Android boot {#boot-tracing}

Since Android 13 (T), you can tell perfetto to start recording automatically on
the next boot. This is useful for looking at process startup and scheduling
while the device boots.

First, save the following config as `boottrace.pbtxt`. It records process
scheduling and lifecycle events, but you can use any
[trace configuration](/docs/concepts/config.md) as long as it's in text rather
than binary format. There are more examples in [/test/configs/](/test/configs/).

```protobuf
# One buffer allocated within the central tracing binary for the entire trace,
# shared by the two data sources below.
buffers {
  size_kb: 32768
  fill_policy: DISCARD
}

# Ftrace data from the kernel, mainly the process scheduling events.
data_sources {
  config {
    name: "linux.ftrace"
    target_buffer: 0
    ftrace_config {
      ftrace_events: "sched_switch"
      ftrace_events: "sched_waking"
      ftrace_events: "sched_wakeup_new"

      ftrace_events: "task_newtask"
      ftrace_events: "task_rename"

      ftrace_events: "sched_process_exec"
      ftrace_events: "sched_process_exit"
      ftrace_events: "sched_process_fork"
      ftrace_events: "sched_process_free"
      ftrace_events: "sched_process_hang"
      ftrace_events: "sched_process_wait"
    }
  }
}

# Resolve process commandlines and parent/child relationships, to better
# interpret the ftrace events, which are in terms of pids.
data_sources {
  config {
    name: "linux.process_stats"
    target_buffer: 0
  }
}

# 10s trace, but can be stopped prematurely via `adb shell pkill perfetto`.
duration_ms: 10000
```

Push the config to the device. It has to be at this exact path:

```bash
adb push boottrace.pbtxt /data/misc/perfetto-configs/boottrace.pbtxt
```

Enable tracing for the next boot:

```bash
adb shell setprop persist.debug.perfetto.boottrace 1
```

The property is reset during boot, so you need to set it again each time you
want to trace a boot.

Reboot the device:

```bash
adb reboot
```

Once the recording has finished, i.e. after `duration_ms`, pull the trace. The
file doesn't exist until then, unless your config sets `write_into_file: true`,
in which case it is written every `file_write_period_ms`.

```bash
adb pull /data/misc/perfetto-traces/boottrace.perfetto-trace
```

The next boot trace deletes this file, so make sure to pull it first.

You can then open `boottrace.perfetto-trace` in the
[Perfetto UI](https://ui.perfetto.dev). See the
[Android trace analysis cookbook](/docs/getting-started/android-trace-analysis.md)
for how to query it with SQL.

### How early in boot does the trace start?

The trace is started by the `perfetto_trace_on_boot` init service, defined in
[perfetto.rc](/perfetto.rc). Init starts it once persistent properties have been
loaded and `traced` is running. Persistent properties are only loaded after
`/data` is mounted, so the trace doesn't cover the earliest parts of boot, like
kernel init and mounting filesystems.

Init also checks that boot has not completed yet, which is why setting the
property on a running device doesn't start a trace immediately.

## Recipe: Capturing a heap dump on OutOfMemoryError {#oom-heap-dump}

Since Android 14 (U), ART notifies perfetto when a process is about to crash
with a `java.lang.OutOfMemoryError`. You can use this as a trigger to dump the
ART (Java/Kotlin) heap of the process and see what was keeping the memory alive.

### Option A: using the helper script

If you have a perfetto checkout, run `tools/java_heap_dump` with
`--wait-for-oom` and the name of the process to watch (`-n '*'` matches all
processes):

```bash
tools/java_heap_dump --wait-for-oom --oom-wait-seconds 3600 \
  -n 'com.example.myapp' -o oome.pftrace
```

The script waits up to `--oom-wait-seconds` for an `OutOfMemoryError`, then
pulls the heap dump to `oome.pftrace`.

### Option B: using only adb

If you don't have a checkout, you can do the same thing with `adb`:

```bash
cat << EOF | adb shell perfetto -c - --txt -o /data/misc/perfetto-traces/oome.pftrace
buffers: {
    size_kb: 524288
    fill_policy: DISCARD
}

data_sources: {
    config {
        name: "android.java_hprof.oom"
        java_hprof_config {
          process_cmdline: "*"
        }
    }
}

data_source_stop_timeout_ms: 100000

trigger_config {
    trigger_mode: START_TRACING
    trigger_timeout_ms: 3600000
    triggers {
      name: "com.android.telemetry.art-outofmemory"
      stop_delay_ms: 500
    }
}
data_sources {
  config {
    name: "android.packages_list"
  }
}
EOF
```

This waits up to an hour (`trigger_timeout_ms`) for any ART process to hit an
`OutOfMemoryError`. To only watch your own app, replace the `"*"` in
`process_cmdline` with its process name, e.g. `"com.example.myapp"`.

When a process hits the error, its heap is dumped and tracing stops:

```text
[862.335]    perfetto_cmd.cc:1047 Connected to the Perfetto traced service, TTL: 3601s
[871.335]    perfetto_cmd.cc:1210 Wrote 19487866 bytes into /data/misc/perfetto-traces/oome.pftrace
```

Then pull the heap dump:

```bash
adb pull /data/misc/perfetto-traces/oome.pftrace
```

### Analysing the heap dump

Open `oome.pftrace` in the [Perfetto UI](https://ui.perfetto.dev) and click the
chevron marker in the _"ART heap dump"_ track to get a flamegraph of what
retained the memory. See also:

- [Heap Dump Explorer](/docs/visualization/heap-dump-explorer.md) for looking at
  the dominator tree and individual classes.
- [Debugging memory usage](/docs/case-studies/memory.md) for how to investigate
  Android memory issues in general.
- [ART heap dumps](/docs/data-sources/java-heap-profiler.md) for the data source
  reference.
