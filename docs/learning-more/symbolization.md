# Symbolization and deobfuscation

This page covers how to turn raw instruction addresses and obfuscated
Java/Kotlin names in a trace into function names, source locations, and
original class/method names.

- **Symbolization** resolves native instruction addresses using unstripped ELF
  binaries or Breakpad symbol files.
- **Deobfuscation** resolves R8/ProGuard-obfuscated Java/Kotlin names (e.g.
  `fsd.a`) using the build's `mapping.txt`.

## Getting `trace_processor`

Offline symbolization and deobfuscation are performed by the `trace_processor`
CLI:

```bash
curl -LO https://get.perfetto.dev/trace_processor
chmod +x ./trace_processor
```

This is a thin Python wrapper that fetches and caches the native binary for
your platform on first use (Windows and other options:
[Trace Processor](/docs/analysis/trace-processor.md#shell)).

## Which workflow do you need? {#which-workflow}

Userspace symbols are resolved offline on the host (`trace_processor bundle`).
Kernel symbols are always resolved on-device at record time because Perfetto
never stores absolute kernel addresses (to avoid leaking
[KASLR](https://en.wikipedia.org/wiki/Address_space_layout_randomization)).

| Trace content | Examples | Approach |
| --- | --- | --- |
| Callstacks | Native heap profiler, `traced_perf` / Linux `perf`, ART heap dumps | [Offline symbolization & deobfuscation](#callstacks) for userspace frames; [kernel callstack frames](#callstack-kernel-frames) are symbolized on-device. |
| Kernel ftrace events | `function_graph`, `sched_blocked_reason`, kprobes | [Record-time `symbolize_ksyms`](#ftrace). Cannot be resolved offline. |
| Userspace event names | atrace slice names, ART method tracing | [Not supported offline](#userspace-event-names); emit readable names at instrumentation time. |

## Callstacks: symbolization and deobfuscation {#callstacks}

Native heap profiles, `traced_perf` / Linux `perf` CPU profiles, and ART
allocation profiles record raw userspace instruction addresses (and obfuscated
Java/Kotlin frames on Android). These can be resolved after recording as long
as you have the matching unstripped binaries or `mapping.txt` files.

### {#option-1-traceconv-bundle} Option 1: `trace_processor bundle` (recommended)

`trace_processor bundle` packages the original trace together with native
symbols and Java/Kotlin deobfuscation data into a single file:

```bash
trace_processor bundle input.perfetto-trace enriched-trace
```

Open the output directly in the [Perfetto UI](https://ui.perfetto.dev) or
`trace_processor_shell` like any other trace. Internally it is a TAR archive
containing the trace plus symbol/deobfuscation packets, which both tools read
transparently.

**Requirements:**

- `llvm-symbolizer` on `$PATH` for native symbolization (`sudo apt install llvm`
  on Debian/Ubuntu, `brew install llvm` on macOS).
- File paths for both input and output (stdin/stdout are not supported).
- Matching unstripped binaries or Breakpad symbol files (Build IDs must match
  the recorded trace).
- For Java/Kotlin: the `mapping.txt` produced by the build that ran on the
  device.

#### Automatic path discovery

By default, `bundle` searches:

- `$ANDROID_PRODUCT_OUT/symbols` (in a `lunch`-ed AOSP checkout)
- `$HOME/.debug` and `/usr/lib/debug`
- Absolute library paths recorded in `stack_profile_mapping` (useful when
  analyzing on the same machine that recorded the trace)
- `./app/build/outputs/mapping/<variant>/mapping.txt` (standard Android Gradle
  layout)

#### Supplementing discovery with flags

Pass `--symbol-paths` for additional native symbol directories and
`--proguard-map` for Java/Kotlin mapping files:

```bash
trace_processor bundle \
  --symbol-paths /path/to/symbols1,/path/to/symbols2 \
  --proguard-map com.example.app=/path/to/mapping.txt \
  --verbose \
  input.perfetto-trace enriched-trace
```

`--symbol-paths` searches directories recursively and matches by Build ID, so
the directory layout does not need to match the target device.

Use `--verbose` to see Build IDs and every path tried. Pass
`--no-auto-symbol-paths` and `--no-auto-proguard-maps` to disable automatic
discovery (`PERFETTO_BINARY_PATH` is still honored if set).

See the [bundle CLI reference](/docs/reference/trace-processor-cli.md#subcommand-bundle)
for all options and exit codes.

#### Fetching debug files with debuginfod {#fetch-debug-files-using-debuginfod}

If you have `curl` and `llvm-symbolizer` installed and access to a debuginfod
server, pass `--debuginfod` to fetch missing debug files on demand:

```bash
trace_processor bundle --debuginfod \
  --debuginfod-urls "https://your-debuginfod-server.example" \
  input.pftrace output.tar
```

If `DEBUGINFOD_URLS` is already set in your environment, `--debuginfod` alone
is enough. Downloads are cached locally (override with
`--debuginfod-cache-path PATH`). See the
[debuginfod CLI reference](/docs/reference/trace-processor-cli.md#debuginfod)
for precedence, timeouts, and cache layout.

### Obtaining debug symbols {#obtaining-debug-symbols}

- **Local builds:** Compile with debug info (`-g`) and a Build ID
  (`-Wl,--build-id`, enabled by default on most Linux toolchains), then point
  `--symbol-paths` at the unstripped build outputs.
- **Debian / Ubuntu:** Find the package owning a binary with
  `dpkg -S /path/to/binary` and install its debug package:
  ```bash
  sudo apt install <package>-dbgsym
  # For kernel frames:
  sudo apt install linux-image-$(uname -r)-dbg
  ```
  These install into `/usr/lib/debug`, which `bundle` searches automatically.
  (You may need the `ddebs` repository enabled; see the
  [Ubuntu](https://ubuntu.com/server/docs/debug-symbol-packages) or
  [Debian](https://wiki.debian.org/AutomaticDebugPackages) guides.)
- **Fedora / RHEL:** Find the package with `rpm -qf /path/to/binary`, then run:
  ```bash
  sudo dnf debuginfo-install <package>
  # For kernel frames:
  sudo dnf debuginfo-install kernel
  ```
- **Arch Linux and other distros with debuginfod:** Most modern Linux distros
  host debuginfo on a [debuginfod](https://sourceware.org/elfutils/Debuginfod.html)
  server (e.g. `https://debuginfod.archlinux.org`,
  `https://debuginfod.fedoraproject.org`, `https://debuginfod.ubuntu.com`).
  Pass `--debuginfod` with `DEBUGINFOD_URLS` or `--debuginfod-urls`.
- **Android platform builds:** Run `bundle` inside a `lunch`-ed AOSP checkout
  (auto-discovers `$ANDROID_PRODUCT_OUT/symbols`), or pass `--symbol-paths`.

### {#option-2-legacy-traceconv-symbolize-deobfuscate} Option 2: Legacy `trace_processor util symbolize` / `util deobfuscate`

NOTE: Kept for backwards compatibility with existing scripts. Prefer
[Option 1](#option-1-traceconv-bundle) for new workflows.

These subcommands emit standalone serialized `TracePacket` files driven by
environment variables, which must be concatenated onto a Perfetto protobuf
trace by hand.

#### Native symbolization

```bash
PERFETTO_BINARY_PATH=somedir trace_processor util symbolize raw-trace > symbols
```

Set `PERFETTO_SYMBOLIZER_MODE=index` to recursively index the directory by
Build ID instead of matching filenames. `tools/heap_profile` also honors
`PERFETTO_BINARY_PATH` and concatenates the result automatically:

```bash
PERFETTO_BINARY_PATH=somedir tools/heap_profile android --name ${NAME}
```

#### Java/Kotlin deobfuscation

Set `PERFETTO_PROGUARD_MAP` to
`packagename=map_filename[:packagename=map_filename...]`:

```bash
PERFETTO_PROGUARD_MAP=com.example.pkg=proguard_map.txt \
  trace_processor util deobfuscate ${TRACE} > deobfuscation_map
```

#### Attaching the output to a trace

For Perfetto protobuf traces, concatenate the packets onto the trace:

```bash
cat ${TRACE} symbols deobfuscation_map > enriched-trace
```

This only works for Perfetto protobuf traces (not Chrome JSON, systrace, or
Firefox profiles) and does not use `bundle`'s automatic path discovery.

### Merged classes {#merged-classes}

R8 optimization can merge multiple classes into one. When the mapping file
records merged classes (via `com.android.tools.r8.mergedClasses` comments in
mapping format 2.4+), Perfetto marks them with
`heap_graph_class.potentially_merged` and flags them in the UI (see
[Heap Dump Explorer](/docs/visualization/heap-dump-explorer.md#merged-classes)).
Older mapping files without this metadata cause all renamed classes to be
flagged instead.

### Symbol lookup order

For each native mapping and each search path `P`, the symbolizer checks (in
order) and uses the first file whose Build ID matches the trace:

1. `P/<absolute-path>`
2. Same, with `base.apk!` stripped
3. `P/<basename>`
4. Same, with `base.apk!` stripped
5. `P/.build-id/<first 2 hex digits>/<rest>.debug`
   ([Fedora Build ID layout](https://fedoraproject.org/wiki/RolandMcGrath/BuildID#Find_files_by_build_ID))

For example, `/system/lib/base.apk!foo.so` with Build ID `abcd1234...` is
checked at:

1. `P/system/lib/base.apk!foo.so`
2. `P/system/lib/foo.so`
3. `P/base.apk!foo.so`
4. `P/foo.so`
5. `P/.build-id/ab/cd1234...debug`

Files with a mismatched Build ID are skipped.

### Using symbolization/deobfuscation from a C++ library

There is no stable public C++ API for in-process symbolization or
deobfuscation (`TraceToBundle` in `src/traceconv/trace_to_bundle.h` and
`EnrichTrace` in `src/trace_processor/util/trace_enrichment/trace_enrichment.h`
are internal). Upvote [GitHub issue #5534](https://github.com/google/perfetto/issues/5534)
if you need a public API.

### Troubleshooting {#troubleshooting}

`trace_processor bundle` still writes a bundle containing the original trace
when some frames cannot be symbolized, so check stderr even on a zero exit
code. It exits non-zero only on hard errors (unreadable input, unwritable
output, or an unreadable explicit `--proguard-map`).

Common stderr messages:

- **`N frames (M mappings): symbols not found`** (or **`symbols not found in
  paths or debuginfod`**): no binary with a matching Build ID (or only a
  stripped binary) was found. See [Obtaining debug symbols](#obtaining-debug-symbols)
  and re-run with `--verbose` to inspect Build IDs and searched paths.
- **`N frames (M mappings): kernel frames (no vmlinux found)`**: install your
  distro's kernel debug package or point `--symbol-paths` at your `vmlinux`.
- **`N frames (M mappings): no build ID recorded`**: rebuild with
  `-Wl,--build-id` and re-record.
- **`N frames (M mappings): no backing file (JIT/anonymous/[vdso])`**: memory
  mappings with no backing binary cannot be symbolized offline.
- **`Kernel symbols: function_graph events have raw hex addresses ...`**:
  re-record with `symbolize_ksyms: true` (see [Kernel ftrace events](#ftrace)).
- **`no symbol paths searched`**: `--no-auto-symbol-paths` was set with no
  `--symbol-paths`. Pass `--symbol-paths` or drop `--no-auto-symbol-paths`.
- **`bundle: cannot create ...`**: the output path could not be created (check
  parent directory and permissions).

#### Checking a missing library with `--verbose`

With `--verbose`, unresolved mappings list their Build ID and every path tried:

```text
  Could not symbolize 12 frames from 1 mapping:
    /data/app/invalid.app-wFgo3GRaod02wSvPZQ==/lib/arm64/somelib.so (12 frames)
      build ID: 44b7138abd5957b8d0a56ce86216d478
      no binary with a matching build ID in:
        /path/to/symbols/somelib.so (file not found)

  Hints:
    Local builds: --symbol-paths DIR1,DIR2,... (unstripped binaries)
  Docs: https://perfetto.dev/docs/learning-more/symbolization#obtaining-debug-symbols
```

Compare the reported Build ID against the binary on disk using
`readelf -n /path/to/somelib.so`. If they differ, the file on disk is from a
different build than the one recorded on device.

### Kernel frames in callstacks {#callstack-kernel-frames}

Kernel frames inside sampled callstacks (`callstack_sampling { kernel_frames: true }`)
are symbolized on-device at record time from `/proc/kallsyms`, not offline.
This requires running as root or lowering `kptr_restrict`:

```bash
echo 0 | sudo tee /proc/sys/kernel/kptr_restrict
```

If kernel frames appear as hex addresses, re-record with access to
`/proc/kallsyms`. Note that `symbolize_ksyms` in `ftrace_config` does not apply
to perf callstack kernel frames.

## Kernel ftrace events: `symbolize_ksyms` {#ftrace}

Kernel addresses in ftrace events ([function graph tracing](/docs/data-sources/funcgraph.md),
`blocked_function` in [scheduling blockages](/docs/case-studies/scheduling-blockages.md),
kprobes) are resolved at record time by setting `symbolize_ksyms: true`:

```protobuf
data_sources: {
  config {
    name: "linux.ftrace"
    ftrace_config {
      symbolize_ksyms: true
      # ... your ftrace_events / function_graph config ...
    }
  }
}
```

This reads `/proc/kallsyms` on-device (requires root or `kptr_restrict=0`) and
embeds a mangled symbol map in the trace without leaking absolute KASLR
addresses. If `symbolize_ksyms` was not enabled during recording, these
addresses cannot be recovered offline and you must re-record.

## Userspace event names: atrace and ART method tracing {#userspace-event-names}

Offline deobfuscation only applies to stack frames and heap dumps. Event name
strings recorded verbatim in the trace are not deobfuscated offline:

- **[atrace](/docs/data-sources/atrace.md) / `TRACE_EVENT` slice names**
- **ART method tracing** method names

Emit readable names at instrumentation time if needed. Offline `mapping.txt`
support for these is tracked in
[GitHub issue #6391](https://github.com/google/perfetto/issues/6391).
