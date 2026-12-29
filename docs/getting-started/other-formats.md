# Visualizing external trace formats with Perfetto

Perfetto can open traces recorded by a number of other tools, not just its own
format. This page lists the formats it supports, what gets imported for each one
and how to record a trace in that format.

You can open all of these in the [Perfetto UI](https://ui.perfetto.dev) or query
them with SQL using [Trace Processor](/docs/analysis/getting-started.md).

If you have your own timestamped data and are choosing a format to convert it
to, we recommend Perfetto's
[native TrackEvent protobuf format](/docs/reference/synthetic-track-event.md)
over any of the formats on this page. See
[Converting arbitrary timestamped data to Perfetto](/docs/getting-started/converting.md)
for how to do this.

## Chrome JSON format

This is the JSON format originally developed for `chrome://tracing`. Chrome
itself has mostly moved on to Perfetto's own format, but lots of other tools and
libraries still write JSON because it's so simple. You can also get a file in
this format from the "Performance" panel in Chrome DevTools, using "Save
profile...".

Perfetto supports all the common event types: slices, instants, counters, flows
and process/thread names. Some of the
[more obscure features](/docs/faq.md#why-does-perfetto-not-support-some-obscure-json-format-feature)
are not supported.

If you want to write this format yourself, see the
[Trace Event Format specification](https://docs.google.com/document/d/1CvAClvFfyA5R-PhYUmn5OOQtYMH4h6I0nSsKchNAySU/preview).

## {#firefox-json-format} Firefox Profiler JSON format

This is the format used by the
[Firefox Profiler](https://profiler.firefox.com/). It can contain CPU samples
with callstacks and "markers", which are similar to slices and instants.
Perfetto imports both.

You can get a profile in this format from Firefox itself (e.g. using
`about:profiling`), but several other profilers can also write it or be
converted to it. The tabs below show how to do this for some of them:

<?tabs>

TAB: perf

Use this for CPU profiles recorded with `perf` on Linux.

1.  Record a profile with `perf record`:

    ```bash
    # Example: Profile at 99Hz for 1 seconds with DWARF call graphs
    sudo perf record -F 99 -g --call-graph dwarf --output perf.data --  find ~ -name 'foo'
    ```

    See `man perf-record` for the other options. The debug symbols for your
    binaries need to be available for the profile to be symbolized.

    If you want to merge the profile with a Perfetto trace, pass `-k mono` or
    `-k boot` so that the clocks are compatible. The
    [Perf textual](#perf-textual-format) section has more details.

    ```bash
    sudo perf record -k mono -F 99 -g --call-graph dwarf --output perf.data -- find ~ -name 'foo'
    ```

2.  Convert `perf.data` to the Firefox Profiler format:

    ```bash
    sudo perf script report gecko --save-only my_linux_profile.json
    ```

    If your version of `perf` doesn't have `report gecko`, check whether your
    distribution has a separate package for the `perf` scripts.

3.  Open `my_linux_profile.json` in the [Perfetto UI](https://ui.perfetto.dev).
    Select a single CPU sample, or a range of time containing samples, to get a
    flamegraph:

    ![](/docs/images/perf-profile-in-ui.png)

TAB: simpleperf

Use this for CPU profiles of Android apps. You will need the NDK and the
`simpleperf` scripts from AOSP.

1.  Download the scripts:

    ```bash
    git clone https://android.googlesource.com/platform/system/extras --depth=1
    ```

    They are in the `extras/simpleperf/scripts` directory. You also need a
    `simpleperf` binary to record with, but there is usually one on the device
    already and `app_profiler.py` will find it.

2.  Record a profile. This runs `simpleperf` on the device for 10 seconds and
    pulls the result to your machine with ADB:

    ```bash
    # Replace <your.app.package.name>
    python extras/simpleperf/scripts/app_profiler.py \
        --app <your.app.package.name> \
        -r "-g --duration 10" \
        -o perf.data
    ```

    `-g` records DWARF callstacks. The script writes the profile to `perf.data`
    and the symbols to `binary_cache/`. See the
    [simpleperf documentation](https://android.googlesource.com/platform/system/extras/+/refs/heads/main/simpleperf/doc/README.md)
    for the other options.

3.  Convert the profile to the Firefox Profiler format:

    ```bash
    python extras/simpleperf/scripts/gecko_profile_generator.py \
        --symfs binary_cache \
        -i perf.data \
        > gecko_profile.json
    ```

4.  Open `gecko_profile.json` in the [Perfetto UI](https://ui.perfetto.dev).
    Select a single CPU sample, or a range of time containing samples, to get a
    flamegraph:

    ![](/docs/images/perf-profile-in-ui.png)

TAB: samply

[samply](https://github.com/mstange/samply) is a sampling CPU profiler for
native binaries on Linux, macOS and Windows.

1.  Install it with `cargo install --locked samply` or download one of the
    prebuilt binaries linked from the project's README.

2.  Record a profile. `--save-only` writes the file without opening the browser:

    ```bash
    samply record --save-only -o profile.json -- ./your-binary your-args
    ```

    If you leave out `-o`, samply writes to `profile.json.gz`. Perfetto can open
    that too.

3.  Open the file in the [Perfetto UI](https://ui.perfetto.dev).

TAB: Python

Python 3.15 added a sampling profiler to the standard library, in the
[`profiling.sampling`](https://docs.python.org/3.15/library/profiling.sampling.html)
module. With `--gecko`, it writes the Firefox Profiler format, including markers
for the GIL, GC and (with `--opcodes`) individual bytecodes.

1.  Run a script under the profiler:

    ```bash
    python -m profiling.sampling run --gecko -o profile.json script.py
    ```

    Or attach to a running interpreter:

    ```bash
    python -m profiling.sampling attach --gecko -o profile.json <pid>
    ```

2.  Open the file in the [Perfetto UI](https://ui.perfetto.dev). The markers are
    shown as slices on each Python thread.

</tabs?>

### What gets imported

CPU samples are shown as flamegraphs and markers are shown as slices, with the
marker's data available as args. Both the
[legacy](https://github.com/firefox-devtools/profiler/blob/main/docs-developer/gecko-profile-format.md)
and
[preprocessed](https://github.com/firefox-devtools/profiler/blob/main/docs-developer/processed-profile-format.md)
versions of the format are supported, but markers are only imported from the
preprocessed one.

If markers with the same name partially overlap on a thread, only the first one
is kept.

## Android systrace format

Systrace was the system-wide tracing tool for Android before Perfetto was
introduced in Android 9 (Pie). It records kernel events with `ftrace` and
userspace events with [ATrace](/docs/data-sources/atrace.md), and writes an HTML
file with the trace embedded as text.

Perfetto can open these files so that you can still look at old traces.

WARNING: Systrace is deprecated. On Android 9 and newer,
[record a Perfetto trace](/docs/getting-started/system-tracing.md) instead. It
has more data sources and lower overhead.

Systrace files were recorded either by old versions of Android Studio or by the
`systrace.py` script in the Android SDK Platform Tools:

```bash
# python <sdk>/platform-tools/systrace/systrace.py -a <your.app.package.name> -o mytrace.html sched freq idle am wm
```

See the
[Systrace command-line reference](https://developer.android.com/topic/performance/tracing/command-line)
for its options.

## {#perf-textual-format} Perf textual format (from `perf script`)

This is the text which `perf script` prints when you run it on a `perf.data`
file. It is also what tools like Brendan Gregg's
[FlameGraph](https://github.com/brendangregg/FlameGraph) scripts take as input.

Perfetto shows the CPU samples as flamegraphs. Support for other types of
events, such as raw tracepoints, is limited.

The output of `perf script` depends a lot on the arguments you pass to it.
Perfetto expects something close to the default, so heavily customized output
(e.g. with `-F`) might not be parsed correctly. If you have problems with this,
try converting `perf.data` to the
[Firefox Profiler JSON format](#firefox-json-format) instead.

To record a trace in this format:

1.  Record a profile with `perf record`:

    ```bash
    # Example: Profile at 99Hz for 1 seconds with DWARF call graphs
    sudo perf record -F 99 -g --call-graph dwarf --output perf.data --  find ~ -name 'foo'
    ```

    See `man perf-record` for the other options. The debug symbols for your
    binaries need to be available for `perf script` to symbolize the profile.

    If you want to merge the profile with a Perfetto trace, you should also
    choose the clock. With perf's default clock, the samples can appear offset
    from the rest of the trace. Use `-k mono` for `CLOCK_MONOTONIC` or `-k boot`
    for `CLOCK_BOOTTIME`, depending on which one the Perfetto trace uses:

    ```bash
    sudo perf record -k mono -F 99 -g --call-graph dwarf --output perf.data -- find ~ -name 'foo'
    ```

2.  Convert it to text with `perf script`:

    ```bash
    # Default output
    sudo perf script -i perf.data > my_perf_output.txt
    ```

    You can also choose which fields to print:

    ```bash
    perf script -i perf.data -F comm,pid,tid,cpu,time,event,ip,sym,dso,trace > my_perf_output_detailed.txt
    ```

    See the
    [`perf-script` man page](https://man7.org/linux/man-pages/man1/perf-script.1.html)
    for all the formatting options.

3.  Open `my_perf_output.txt` in the [Perfetto UI](https://ui.perfetto.dev).
    Select a single CPU sample, or a range of time containing samples, to get a
    flamegraph:

    ![](/docs/images/perf-profile-in-ui.png)

For more about `perf`, see the
[perf wiki](https://perf.wiki.kernel.org/index.php/Main_Page), the
[`perf` man page](https://man7.org/linux/man-pages/man1/perf.1.html) and
[Brendan Gregg's perf examples](https://www.brendangregg.com/perf.html).

## Simpleperf proto format

Simpleperf is Android's CPU profiler, built on top of the Linux perf framework.
This is the binary format written by `simpleperf report-sample --protobuf`,
which Android Studio's CPU profiler also uses internally.

Perfetto shows the CPU samples as flamegraphs. Context switches are not imported
yet.

To record a trace in this format:

1.  Record a profile with `simpleperf record`:

    ```bash
    # Example: Profile an Android app with call graphs
    adb shell simpleperf record -p <pid> -g --duration 10
    adb pull /data/local/tmp/perf.data simpleperf.data
    ```

    See `simpleperf record --help` for the other options.

2.  Convert it to the protobuf format. You need to pass `--show-callchain`,
    otherwise the output won't contain any callstacks:

    ```bash
    # Convert to proto format with call chains
    simpleperf report-sample --protobuf --show-callchain \
      -i simpleperf.data -o simpleperf.proto

    # Optionally provide symbol directories for better symbolization
    simpleperf report-sample --protobuf --show-callchain \
      -i simpleperf.data -o simpleperf.proto \
      --symdir /path/to/symbols
    ```

3.  Open `simpleperf.proto` in the [Perfetto UI](https://ui.perfetto.dev) and
    select a range of time to get a flamegraph.

## Linux ftrace textual format

This is the text format you get when reading ftrace buffers from `tracefs` (e.g.
`/sys/kernel/tracing/trace`) or using `trace-cmd report`.

NOTE: Perfetto supports this format on a best-effort basis so that you can look
at existing logs. If you are recording a new trace, use Perfetto's
[ftrace data source](/docs/getting-started/ftrace.md) instead. It writes a more
efficient binary format and also supports events which Perfetto doesn't know
about.

Perfetto only imports the events it knows about, such as scheduling, CPU
frequency and ATrace events. Other events are generally ignored.

To record with `trace-cmd`:

```bash
# Example: Record scheduling and syscall events
sudo trace-cmd record -e sched -e syscalls
# After stopping (Ctrl-C or by duration), generate the textual report:
trace-cmd report > my_ftrace_log.txt
```

Or to stream events to a file until you press Ctrl-C:

```bash
sudo trace-cmd stream -e sched:sched_waking -e irq:irq_handler_entry > my_ftrace_log.txt
```

See the [`trace-cmd` man page](https://man.archlinux.org/man/trace-cmd.1.en) for
more options.

You can also use `tracefs` directly:

```bash
# Example: Enable sched_switch and printk events
sudo sh -c 'echo sched:sched_switch print > /sys/kernel/tracing/set_event'
# Enable tracing
sudo sh -c 'echo 1 > /sys/kernel/tracing/tracing_on'
# ... allow the system to run or perform actions you want to trace ...
# Capture the trace buffer
sudo cat /sys/kernel/tracing/trace > my_ftrace_log.txt
# Disable tracing and clear events
sudo sh -c 'echo 0 > /sys/kernel/tracing/tracing_on'
sudo sh -c 'echo > /sys/kernel/tracing/set_event'   # Clear events
```

See the
[kernel's ftrace documentation](https://www.kernel.org/doc/html/latest/trace/ftrace.html)
for more details.

## {#strace-format} Linux `strace` textual format

[`strace`](https://strace.io/) logs the system calls a process makes. Perfetto
can open these logs and show each system call as a slice on the thread which
made it:

```
66    1787745825.395990 execve("/usr/bin/sh", ["sh", "-c", "ls /usr/bin > /dev/null; sleep 0"...], 0xffffe3fb3ce0 /* 4 vars */) = 0 <0.003849>
66    1787745825.527876 clone(child_stack=0xffffede25a00, flags=CLONE_VM|CLONE_VFORK|SIGCHLD <unfinished ...>
67    1787745825.534500 execve("/usr/bin/ls", ["ls", "/usr/bin"], 0xaaaaf807e498 /* 4 vars */ <unfinished ...>
66    1787745825.543303 <... clone resumed>) = 67 <0.014914>
67    1787745825.550192 <... execve resumed>) = 0 <0.014576>
66    1787745825.554319 wait4(-1,  <unfinished ...>
67    1787745826.332621 exit_group(0)   = ?
66    1787745826.348956 <... wait4 resumed>[{WIFEXITED(s) && WEXITSTATUS(s) == 0}], 0, NULL) = 67 <0.794037>
```

This lets you see where a process spends its time in the kernel, e.g. which
`read` blocked and for how long. You can also query it. For example, to find the
system calls which took the most time in total:

```sql
select name, count(*) as calls, sum(dur) as total_dur
from slice
where category = 'strace'
group by name
order by total_dur desc
limit 10;
```

This is useful if somebody has sent you an strace log or if you can't use
Perfetto on the machine you are debugging, e.g. because you're in a locked-down
container or the distribution has no `tracefs`. If you can use Perfetto, prefer
that: strace only records system calls, and it stops the process twice for each
one. This slows the process down a lot and affects the timings you are trying to
measure.

To trace a command and all the processes it starts:

```bash
strace -ttt -f -T -o my_trace.strace -- ./my_program
```

Or to attach to a running process:

```bash
sudo strace -ttt -f -T -o my_trace.strace -p 1234
```

The flags matter here:

- `-ttt` and `-f` are required. Perfetto drops lines without a full timestamp or
  a pid.
- `-o` is also needed, as strace often leaves out the pid when writing to
  stderr.
- `-T` is optional but recommended, as otherwise most calls won't have a
  duration.

If you want durations in nanoseconds rather than microseconds, use
`--syscall-times=ns` instead of `-T`. This needs strace 5.6 or newer:

```bash
strace -ttt -f --syscall-times=ns -o my_trace.strace -- ./my_program
```

See the [`strace` man page](https://man7.org/linux/man-pages/man1/strace.1.html)
for the other options.

If system calls are missing from the trace, check the `stats` table to see
whether any lines were dropped:

```sql
select name, value from stats where name glob 'strace*' and value > 0;
```

## ART method tracing format

This is the binary format the Android Runtime (ART) uses to log every entry to
and exit from a Java or Kotlin method in an app. The files usually have the
extension `.trace`.

Perfetto imports each method call as a slice on the thread it ran on. The UI
shows these as nested slices on the timeline and as a flamegraph.

Recording every method call has a high overhead, which can change the behavior
you are trying to measure. If you don't need to see every call, use a sampling
profiler instead, such as "Sample Java Methods" in Android Studio or Perfetto's
[callstack sampling](/docs/getting-started/cpu-profiling.md).

To record a trace with
[Android Studio](https://developer.android.com/studio/profile/cpu-profiler):

1.  Open the profiler (View > Tool Windows > Profiler).
2.  Select your device and the process you want to profile.
3.  In the CPU profiler section, choose "Trace Java Methods" from the dropdown.
4.  Click "Record", use your app and then click "Stop".
5.  Export the `.trace` file from the profiler.

You can also start and stop tracing from your app's code using the
[`android.os.Debug`](https://developer.android.com/reference/android/os/Debug)
class:

```java
import android.os.Debug;
// ...
// In your application code:
// To start tracing:
// Debug.startMethodTracing("myAppTraceName");
// The .trace file will typically be saved to a location like:
// /sdcard/Android/data/<your_app_package_name>/files/myAppTraceName.trace
// or /data/data/<your_app_package_name>/files/myAppTraceName.trace depending on Android version and permissions.

// ... execute the code you want to profile ...

// To stop tracing:
// Debug.stopMethodTracing();
```

Then pull the file from the device, e.g. with `adb pull
/sdcard/Android/data/<your_app_package_name>/files/myAppTraceName.trace .`. The
path can be different depending on where your app stores its files.

## macOS Instruments format (XML export)

Instruments is Apple's profiler for macOS and iOS and is part of Xcode. It saves
traces in a proprietary `.trace` format which Perfetto can't read, but you can
export them to XML and open that.

Perfetto shows the CPU samples as flamegraphs. Most other data from Instruments,
such as memory allocations, isn't supported.

You can record a trace with the Instruments app or with `xctrace`, and then
export it with `xctrace`:

```bash
# Record a CPU profile of a command (requires the full Xcode, not just the
# command line tools).
xcrun xctrace record --template 'CPU Profiler' --output profile.trace \
    --launch -- /path/to/binary

# Export the samples as XML.
xcrun xctrace export --input profile.trace \
    --xpath '//trace-toc/run/data/table[@schema="cpu-profile"]' \
    --output profile.xml

# Open profile.xml in ui.perfetto.dev.
```

The timestamps in the XML are relative to the start of the recording. If you
recorded a Perfetto trace at the same time and want to line the two up, you also
need to export the points-of-interest signpost table. Perfetto writes signposts
to it while tracing, which it uses to sync the clocks:

```bash
xcrun xctrace export --input profile.trace \
    --xpath '//trace-toc/run/data/table[@schema="os-signpost" and @category="PointsOfInterest"] | //trace-toc/run/data/table[@schema="cpu-profile"]' \
    --output profile.xml
```

See the
[Instruments User Guide](https://developer.apple.com/library/archive/documentation/DeveloperTools/Conceptual/InstrumentsUserGuide/)
for more about Instruments.

## Ninja logs format (`.ninja_log`)

The [Ninja](https://ninja-build.org/) build system writes a file called
`.ninja_log` to the root of the build directory (e.g. `out/Default/`) every time
it runs. You don't need to pass any flags to enable it.

Opening it in Perfetto is a good way to see which steps took the longest and how
much of the build ran in parallel.

Perfetto shows each build step as a slice. The log doesn't say which steps ran
on the same worker, so Perfetto works this out from the timestamps. There is no
information about dependencies between steps.

See the [Ninja manual](https://ninja-build.org/manual.html#_log_file) for more
about the format.

## {#logcat-format} Android logcat textual format

This is the text printed by `adb logcat`. In the UI, the logs are in the
"Android Logs" panel. You can also query them using the `android_logs` table, as
with logs recorded by [Perfetto itself](/docs/data-sources/android-log.md).

Perfetto only supports the `logcat -v threadtime` format, optionally with
`-v uid` or `-v year`. Other formats, such as `logcat -v long`, can't be parsed.

To write the current contents of the log buffers to a file:

```bash
# Dumps logs in 'threadtime' format (timestamp, PID, TID, priority, tag, message)
adb logcat -d -v threadtime > logcat_dump_threadtime.txt
```

Or to keep writing new logs until you press Ctrl-C:

```bash
adb logcat -v threadtime > logcat_stream_threadtime.txt
```

See the
[`logcat` documentation](https://developer.android.com/studio/command-line/logcat)
and
[View logs with Logcat](https://developer.android.com/studio/debug/am-logcat)
for more details. Bugreports also contain logcat data, which Perfetto can
[open directly](#bugreport-format).

## {#bugreport-format} Android bugreport zip format (.zip)

A bugreport is a `.zip` file with diagnostic information from an Android device,
including logs, system properties, stack traces for ANRs and crashes, and the
output of `dumpstate`.

You can open the zip in Perfetto without extracting it first. Perfetto imports:

- The `dumpstate` output, into the `android_dumpstate` table.
- Logcat, into the `android_logs` table.
- Battery statistics, as counter and event tracks.

NOTE: Bugreports often contain a Perfetto trace, or a Systrace file on older
devices. Perfetto does **not** load these when you open the bugreport. Extract
them from the zip and open them separately.

To take a bugreport using `adb`:

```bash
adb bugreport ./my_bugreport_filename.zip
```

To take one on the device itself:

1.  Enable Developer options, usually by going to Settings > About phone and
    tapping "Build number" seven times.
2.  Go to Settings > System > Developer options and tap "Bug report" or "Take
    bug report". The exact name and location depend on the device.
3.  If you're asked which type of report you want, "Full report" contains the
    most data.
4.  Wait for the notification saying the report is ready, which can take a few
    minutes. Tap it to share the `.zip` file.

See
[Capture and read bug reports](https://developer.android.com/studio/debug/bug-report)
for more details.

## {#trace-archives} Trace archives (.zip, .tar)

If you have several traces of the same thing, such as an app trace and a system
trace or traces from two devices, you can put them in a ZIP or TAR file and open
that. Perfetto merges them onto a single timeline. The traces can be in
different formats.

There are two ways to create an archive:

- **In the UI**: open several files at once, choose how they should line up and
  then export the result. See
  [Merging traces in the UI](/docs/visualization/merging-traces.md).
- **From the command line**: use `trace_processor util merge`, or any tool which
  can create a ZIP or TAR. See
  [Merging traces from the command line](/docs/analysis/merging-traces.md).

  ```bash
  trace_processor util merge -o merged.tar trace_a.pftrace trace_b.pftrace
  ```

Perfetto uses the clocks in each trace to line them up. If it can't do this by
itself, or you want to say which machine each trace came from, add a
[trace manifest](/docs/reference/perfetto-manifest.md) to the archive. The UI
does this for you.

NOTE: Profiles from Linux `perf` need to be recorded with the right clock to
line up with other traces. See [Perf textual format](#perf-textual-format) for
which flags to use.

## Fuchsia tracing format (.fxt)

This is the
[binary trace format](https://fuchsia.dev/fuchsia-src/reference/tracing/trace-format)
used by the Fuchsia operating system, for both userspace components and the
Zircon kernel.

To record a trace on Fuchsia, run `ffx trace start` on your host. You can also
use the `trace` utility on the device, or `ktrace` for kernel tracing. See the
[Fuchsia tracing guides](https://fuchsia.dev/fuchsia-src/development/tracing)
and the
[tutorial on recording and visualizing a trace](https://fuchsia.dev/fuchsia-src/development/tracing/tutorial/record-and-visualize-a-trace).

Some projects outside of Fuchsia also write this format because it is compact
and can be streamed. If you are considering this, we recommend Perfetto's
[native TrackEvent protobuf format](/docs/reference/synthetic-track-event.md)
instead, as it has more features and is better supported.

## pprof format

This is the
[protobuf format](https://github.com/google/pprof/blob/main/proto/profile.proto)
used by the [`pprof`](https://github.com/google/pprof) profiling tool. It is
best known as the format of Go's profiler, but profilers for many other
languages can write it too, including ones for Python, C++ and Rust.

Unlike most of the formats on this page, pprof doesn't record when each sample
happened. It only contains the total for each callstack. This means there is no
timeline when you open one in Perfetto, and you get a flamegraph of the whole
profile instead. If the file has more than one metric (e.g. CPU time and memory
allocations), you can switch between them:

![](/docs/images/pprof-in-ui.png)

The tabs below show how to get a pprof file from some common profilers:

<?tabs>

TAB: Go

The easiest way to profile a Go server is to add a profiling endpoint with the
`net/http/pprof` package. For other programs, use the
[`runtime/pprof`](https://pkg.go.dev/runtime/pprof) package to write a profile
from your code.

1.  If you have an endpoint, download a profile from it:

    ```bash
    curl -o cpu.pprof 'http://localhost:6060/debug/pprof/profile?seconds=30'
    ```

    Or use `go tool pprof`, which collects the profile and then enters
    interactive mode. From there, use the `proto` command to write it to a file:

    ```bash
    go tool pprof http://localhost:6060/debug/pprof/profile?seconds=30
    (pprof) proto >cpu.pprof
    ```

2.  Open `cpu.pprof` in the [Perfetto UI](https://ui.perfetto.dev). The file is
    compressed with gzip but you don't need to decompress it first.

TAB: perf

Use this if you only want a flamegraph. If you want to see the samples on a
timeline, convert the profile to the
[Firefox Profiler JSON format](#firefox-json-format) instead.

1.  Record a `perf.data` file with
    [`perf record`](https://perf.wiki.kernel.org/index.php/Main_Page).

2.  Convert it to pprof with the `perf_to_profile` tool from
    [perf_data_converter](https://github.com/google/perf_data_converter):

    ```bash
    perf_to_profile -i perf.data -o perf.pprof
    ```

3.  Open `perf.pprof` in the [Perfetto UI](https://ui.perfetto.dev).

</tabs?>

## Collapsed Stack format

This is a simple text format used by Brendan Gregg's
[FlameGraph](https://github.com/brendangregg/FlameGraph) tools. Each line is a
callstack, starting from the root frame, followed by the number of samples:

```
frame1;frame2;frame3 count
# Lines starting with # are comments
```

Like [pprof](#pprof-format), this format doesn't record when each sample
happened. There is no timeline when you open one in Perfetto, and you get a
flamegraph of the whole profile instead.

Many profilers can write this format or be converted to it. The tabs below show
how to do this for some of them:

<?tabs>

TAB: perf

Use this if you only want a flamegraph. If you want to see the samples on a
timeline, convert the profile to the
[Firefox Profiler JSON format](#firefox-json-format) instead.

1.  Record a profile:

    ```bash
    sudo perf record -F 99 -g -- ./my_program
    ```

2.  Convert it with `stackcollapse-perf.pl` from the
    [FlameGraph](https://github.com/brendangregg/FlameGraph) repository:

    ```bash
    perf script | stackcollapse-perf.pl > profile.collapsed
    ```

3.  Open `profile.collapsed` in the [Perfetto UI](https://ui.perfetto.dev).

TAB: py-spy

[py-spy](https://github.com/benfred/py-spy) is a sampling profiler for Python.
Its `raw` format is the collapsed stack format.

1.  Record a profile:

    ```bash
    py-spy record --format raw -o profile.collapsed -- python script.py
    ```

2.  Open `profile.collapsed` in the [Perfetto UI](https://ui.perfetto.dev).

TAB: async-profiler

[async-profiler](https://github.com/async-profiler/async-profiler) is a sampling
profiler for Java.

1.  Profile a running process for 30 seconds:

    ```bash
    asprof -d 30 -o collapsed -f profile.collapsed <pid>
    ```

2.  Open `profile.collapsed` in the [Perfetto UI](https://ui.perfetto.dev).

</tabs?>

See Brendan Gregg's
[Flame Graphs page](https://www.brendangregg.com/flamegraphs.html) for more
about flamegraphs.
