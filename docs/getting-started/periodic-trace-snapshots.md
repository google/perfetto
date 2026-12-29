# Cookbook: Capturing Periodic Trace Snapshots

This page shows how to keep a ring-buffer trace running on an Android device or
Linux machine, take snapshots of it with `--clone-by-name`, and query each
snapshot with Trace Processor.

## Use case

Say you are tuning a device by writing to `/proc` or `/sys` nodes and want to
see how each change affects power, temperature and CPU frequency. Starting and
stopping a trace for every change gets tedious quickly.

Instead, you can start one ring-buffer trace and clone it after each change. A
clone is a copy of the ring buffer at that point in time. The original trace
keeps running.

## Prerequisites

<?tabs>

TAB: Android

- An Android device running Android 14 (U) or later (the `--clone-by-name`
  flag requires the Perfetto v49+ client and service).
- A host machine with `adb` on `PATH` and the device connected via USB.
- `trace_processor_shell` on the host (for analysis). Download prebuilts with:

```bash
curl -LO https://get.perfetto.dev/trace_processor
chmod +x ./trace_processor
```

TAB: Linux

- A Linux machine with Perfetto v49+ installed, or the `tracebox` binary
  downloaded. `tracebox` is a statically linked executable containing `traced`,
  `traced_probes` and the `perfetto` client:

```bash
curl -LO https://get.perfetto.dev/tracebox
chmod +x tracebox
```

- `trace_processor_shell` (for analysis). Download prebuilts with:

```bash
curl -LO https://get.perfetto.dev/trace_processor
chmod +x ./trace_processor
```
- Access to `tracefs` for ftrace-based data sources. You can `chown` the tracefs
  directory to your user to avoid running as root:

```bash
sudo chown -R $USER /sys/kernel/tracing
```

</tabs?>

## Step 1: Start a ring-buffer trace

<?tabs>

TAB: Android

Create a trace config file `snapshot_config.pbtxt` on the host:

```protobuf
# Identify this session so we can clone it by name later.
unique_session_name: "my_snapshot"

# Use a ring buffer so the trace never stops.
buffers {
  size_kb: 65536
  fill_policy: RING_BUFFER
}

# CPU frequency (event-driven + polling fallback).
data_sources {
  config {
    name: "linux.ftrace"
    ftrace_config {
      ftrace_events: "power/cpu_frequency"
      ftrace_events: "power/cpu_idle"
      ftrace_events: "power/suspend_resume"
      ftrace_events: "thermal/thermal_temperature"
      ftrace_events: "thermal/cdev_update"
    }
  }
}

# Periodic CPU frequency polling (useful on platforms where the ftrace
# event is not emitted).
data_sources {
  config {
    name: "linux.sys_stats"
    sys_stats_config {
      cpufreq_period_ms: 500
    }
  }
}

# Battery counters and power rails (Pixel devices).
data_sources {
  config {
    name: "android.power"
    android_power_config {
      battery_poll_ms: 1000
      battery_counters: BATTERY_COUNTER_CAPACITY_PERCENT
      battery_counters: BATTERY_COUNTER_CHARGE
      battery_counters: BATTERY_COUNTER_CURRENT
      collect_power_rails: true
    }
  }
}
```

Push the config and start tracing:

```bash
adb push snapshot_config.pbtxt /data/misc/perfetto-configs/
adb shell perfetto -c /data/misc/perfetto-configs/snapshot_config.pbtxt --txt \
  --background -o /data/misc/perfetto-traces/snapshot_bg
```

With `--background`, the command returns immediately and the trace keeps running
on the device.

TAB: Linux

Create a trace config file `snapshot_config.pbtxt`:

```protobuf
# Identify this session so we can clone it by name later.
unique_session_name: "my_snapshot"

# Use a ring buffer so the trace never stops.
buffers {
  size_kb: 65536
  fill_policy: RING_BUFFER
}

# CPU frequency (event-driven + polling fallback).
data_sources {
  config {
    name: "linux.ftrace"
    ftrace_config {
      ftrace_events: "power/cpu_frequency"
      ftrace_events: "power/cpu_idle"
      ftrace_events: "power/suspend_resume"
      ftrace_events: "thermal/thermal_temperature"
      ftrace_events: "thermal/cdev_update"
    }
  }
}

# Periodic CPU frequency polling (useful on platforms where the ftrace
# event is not emitted, e.g. Intel CPUs).
data_sources {
  config {
    name: "linux.sys_stats"
    sys_stats_config {
      cpufreq_period_ms: 500
    }
  }
}

# Power monitoring (Chrome OS / Linux).
data_sources {
  config {
    name: "linux.sysfs_power"
  }
}
```

Start the tracing services and begin tracing. If you are using `tracebox`:

```bash
# tracebox starts traced and traced_probes automatically.
# --system-sockets lets later clone commands connect to this session.
./tracebox --system-sockets -c snapshot_config.pbtxt --txt \
  --background -o /tmp/snapshot_bg
```

If you have `traced`, `traced_probes` and `perfetto` installed separately:

```bash
# Ensure traced and traced_probes are running, then:
perfetto -c snapshot_config.pbtxt --txt \
  --background -o /tmp/snapshot_bg
```

With `--background`, the command returns immediately and the trace keeps
running.

</tabs?>

## Step 2: Take a snapshot

To take a snapshot, clone the session by name:

<?tabs>

TAB: Android

```bash
adb shell perfetto --clone-by-name my_snapshot \
  -o /data/misc/perfetto-traces/snapshot_1.pftrace
```

You can do this as many times as you like. Use a different output file each
time:

```bash
# After making a system/device parameter change...
adb shell perfetto --clone-by-name my_snapshot \
  -o /data/misc/perfetto-traces/snapshot_2.pftrace
```

TAB: Linux

```bash
perfetto --clone-by-name my_snapshot \
  -o /tmp/snapshot_1.pftrace
# Or with tracebox:
./tracebox perfetto --clone-by-name my_snapshot \
  -o /tmp/snapshot_1.pftrace
```

You can do this as many times as you like. Use a different output file each
time:

```bash
# After making a system parameter change...
perfetto --clone-by-name my_snapshot \
  -o /tmp/snapshot_2.pftrace
```

</tabs?>

## Step 3: Pull and analyze a snapshot

<?tabs>

TAB: Android

Pull the snapshot to your host:

```bash
adb pull /data/misc/perfetto-traces/snapshot_1.pftrace /tmp/
```

TAB: Linux

The snapshot is already on the local filesystem at `/tmp/snapshot_1.pftrace`.

</tabs?>

The snapshot is a normal trace file, so you can open it in the
[Perfetto UI](https://ui.perfetto.dev) or query it from the command line or
Python.

### Querying with trace_processor_shell

Use the `query` subcommand to run a single query:

```bash
./trace_processor query /tmp/snapshot_1.pftrace "
  INCLUDE PERFETTO MODULE linux.cpu.frequency;
  SELECT * FROM cpu_frequency_counters LIMIT 100;
"
```

Or open an interactive SQL shell:

```bash
./trace_processor /tmp/snapshot_1.pftrace
```

Some queries to start with:

#### CPU frequency

```sql
INCLUDE PERFETTO MODULE linux.cpu.frequency;

SELECT *
FROM cpu_frequency_counters
LIMIT 100;
```

#### Power rails (Android, Pixel devices)

```sql
INCLUDE PERFETTO MODULE android.power_rails;

SELECT *
FROM android_power_rails_counters
LIMIT 100;
```

#### Battery counters (Android)

```sql
SELECT ts, t.name, value
FROM counter AS c
LEFT JOIN counter_track AS t ON c.track_id = t.id
WHERE t.name GLOB 'batt.*';
```

#### Thermal zones

```sql
SELECT ts, t.name, value
FROM counter AS c
LEFT JOIN counter_track AS t ON c.track_id = t.id
WHERE t.type = 'thermal_temperature';
```

### Querying with the Python API

If you want to plot the data or process it with Pandas or Polars, use the
`perfetto` Python package:

```bash
pip install perfetto
```

Example:

```python
from perfetto.trace_processor import TraceProcessor

tp = TraceProcessor(trace='/tmp/snapshot_1.pftrace')

# Query CPU frequency as a Pandas DataFrame.
qr = tp.query("""
  INCLUDE PERFETTO MODULE linux.cpu.frequency;
  SELECT cpu, ts, freq
  FROM cpu_frequency_counters
""")
df = qr.as_pandas_dataframe()
print(df.to_string())

# Plot frequency over time for each CPU.
import matplotlib.pyplot as plt
for cpu, group in df.groupby('cpu'):
  plt.plot(group['ts'], group['freq'], label=f'cpu {cpu}')
plt.legend()
plt.xlabel('Timestamp (ns)')
plt.ylabel('Frequency (kHz)')
plt.show()
```

See the [Trace Processor Python docs](/docs/analysis/trace-processor-python.md)
for more details.

To run the same query over several snapshots, use
[Batch Trace Processor](/docs/analysis/batch-trace-processor.md).

## Automating snapshots

This shell loop takes 10 snapshots, sleeping 5 seconds after each one, and
prints the average CPU frequency for each:

<?tabs>

TAB: Android

```bash
for i in $(seq 1 10); do
  SNAP="/data/misc/perfetto-traces/snap_${i}.pftrace"
  adb shell perfetto --clone-by-name my_snapshot -o "$SNAP"
  adb pull "$SNAP" /tmp/
  echo "=== Snapshot $i ==="
  ./trace_processor query /tmp/"snap_${i}.pftrace" "
    INCLUDE PERFETTO MODULE linux.cpu.frequency;
    SELECT cpu, avg(freq) AS avg_freq_khz
    FROM cpu_frequency_counters
    GROUP BY cpu;
  "
  sleep 5
done
```

TAB: Linux

```bash
for i in $(seq 1 10); do
  SNAP="/tmp/snap_${i}.pftrace"
  perfetto --clone-by-name my_snapshot -o "$SNAP"
  echo "=== Snapshot $i ==="
  ./trace_processor query "$SNAP" "
    INCLUDE PERFETTO MODULE linux.cpu.frequency;
    SELECT cpu, avg(freq) AS avg_freq_khz
    FROM cpu_frequency_counters
    GROUP BY cpu;
  "
  sleep 5
done
```

</tabs?>

## Stopping the trace

<?tabs>

TAB: Android

```bash
adb shell killall perfetto
```

TAB: Linux

```bash
killall perfetto
# Or if using tracebox:
killall tracebox
```

</tabs?>

## Limitations and caveats

- A snapshot only contains what has been written to the ring buffer so far. Some
  data sources poll (e.g. `android.power` every `battery_poll_ms`) and others
  only write data when the trace starts or stops, so recent data may be missing.
- If the buffer is too small for the rate of data, older events will be
  overwritten before you take a snapshot. Increase `size_kb` if this happens.
- Most modern Intel CPUs manage frequency scaling internally and don't emit the
  `power/cpu_frequency` ftrace event. The configs above also poll the frequency
  using `cpufreq_period_ms` in `linux.sys_stats` for this reason.
