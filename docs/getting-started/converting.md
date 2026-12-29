# Converting arbitrary timestamped data to Perfetto

If you have logs or other timestamped data from your own systems, you can
convert it to a Perfetto trace, look at it in the Perfetto UI and query it with
Trace Processor. This page shows how to do that by writing Perfetto's protobuf
format from a Python script.

## The Basics: Perfetto's Trace Format

A Perfetto trace file (`.pftrace` or `.perfetto-trace`) is a sequence of
[TracePacket](/protos/perfetto/trace/trace_packet.proto) messages, wrapped in a
root [Trace](/protos/perfetto/trace/trace.proto) message. Each `TracePacket` can
contain various types of data.

Most of the time, the `TracePacket`s you write will contain a
[TrackEvent](/protos/perfetto/trace/track_event/track_event.proto). With
`TrackEvent` you can create:

- **Tracks**: a sequence of events (slices or counters) over time. Each one is a
  single "swim-lane" in the Perfetto UI.
- **Slices**: events with a name, start timestamp and duration, e.g. function
  calls or tasks.
- **Counters**: numeric values that change over time, e.g. memory usage.
- **Flows**: arrows connecting related slices, usually on different tracks.

## Generating Traces Programmatically

The examples on this page use Python and a helper class from the `perfetto`
Python library. You can do the same thing in any language with Protocol Buffers
support, by constructing `TracePacket` messages using the Perfetto
[protobuf schemas](https://source.chromium.org/chromium/chromium/src/+/main:third_party/perfetto/protos/perfetto/trace/)
and serializing them to a file.

There are official protobuf libraries for
[Java](https://protobuf.dev/reference/java/java-generated/),
[C++](https://protobuf.dev/reference/cpp/cpp-generated/),
[Python](https://protobuf.dev/reference/python/python-generated/),
[Go](https://protobuf.dev/reference/go/go-generated/) and
[several other languages](https://protobuf.dev/reference/), and third-party
libraries for many more.

### Python Script Template

All the examples use the same script, which creates the trace and writes it to a
file. Only the `populate_packets` function changes between them.

First, install the `perfetto` library, which contains the protobuf classes and
the `TraceProtoBuilder` helper:

```bash
pip install perfetto
```

Then save the following as `trace_converter_template.py`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
#!/usr/bin/env python3
import uuid

from perfetto.trace_builder.proto_builder import TraceProtoBuilder
from perfetto.protos.perfetto.trace.perfetto_trace_pb2 import TrackEvent, TrackDescriptor, ProcessDescriptor, ThreadDescriptor

# Define a unique ID for this sequence of packets (generate once per trace producer)
TRUSTED_PACKET_SEQUENCE_ID = 1001 # Choose any unique integer

def get_uuid() -> int:
    return uuid.uuid4().int & ((1 << 63) - 1)

def populate_packets(builder: TraceProtoBuilder):
    """
    This function is where you will define and add your TracePackets
    to the trace. The examples in the following sections will provide
    the specific code to insert here.

    Args:
        builder: An instance of TraceProtoBuilder to add packets to.
    """
    # ======== BEGIN YOUR PACKET CREATION CODE HERE ========
    # Example (will be replaced by specific examples later):
    #
    # packet = builder.add_packet()
    # packet.timestamp = 1000
    # packet.track_event.type = TrackEvent.TYPE_SLICE_BEGIN
    # packet.track_event.name = "My Example Event"
    # packet.track_event.track_uuid = 12345
    #
    # packet2 = builder.add_packet()
    # packet2.timestamp = 2000
    # packet2.track_event.type = TrackEvent.TYPE_SLICE_END
    # packet2.track_event.track_uuid = 12345
    #
    # ========  END YOUR PACKET CREATION CODE HERE  ========

    # Remove this 'pass' when you add your code
    pass


def main():
    """
    Initializes the TraceProtoBuilder, calls populate_packets to fill it,
    and then writes the resulting trace to a file.
    """
    builder = TraceProtoBuilder()
    populate_packets(builder)

    output_filename = "my_custom_trace.pftrace"
    with open(output_filename, 'wb') as f:
      f.write(builder.serialize())

    print(f"Trace written to {output_filename}")
    print("Open with [https://ui.perfetto.dev](https://ui.perfetto.dev).")

if __name__ == "__main__":
    main()
```

</details>

For each example below, replace the body of `populate_packets` with the code
from the example and run `python trace_converter_template.py`. This writes the
trace to `my_custom_trace.pftrace`.

`TraceProtoBuilder` keeps track of the `TracePacket` messages which make up the
`Trace`.

## Creating Basic Timeline Slices

A slice is a named event with a start time and a duration. Use slices for
anything which happened over an interval of time, such as a function executing,
a request waiting for a response or a file being loaded.

Slices live on tracks. To create some:

1.  Write a `TrackDescriptor` packet to define the track. The track doesn't have
    to belong to a process or thread.
2.  For each event in your data, write one `TrackEvent` packet for the start of
    the slice and one for the end.

### Python Example: Basic Slices

This example converts some tasks, each with a name, start time and end time, to
slices on a custom track. The slices don't overlap. It also adds an instant
event, which has a timestamp but no duration.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # Define a unique UUID for your custom track (generate a 64-bit random number)
    CUSTOM_TRACK_UUID = 12345678 # Example UUID

    # 1. Define the Custom Track
    # This packet describes the track on which your events will be displayed.
    # Emit this once at the beginning of your trace.
    packet = builder.add_packet()
    packet.track_descriptor.uuid = CUSTOM_TRACK_UUID
    packet.track_descriptor.name = "My Custom Data Timeline"

    # 2. Emit events for this custom track
    # Example Event 1: "Task A"
    packet = builder.add_packet()
    packet.timestamp = 1000  # Start time in nanoseconds
    packet.track_event.type = TrackEvent.TYPE_SLICE_BEGIN
    packet.track_event.track_uuid = CUSTOM_TRACK_UUID # Associates with the track
    packet.track_event.name = "Task A"
    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    packet = builder.add_packet()
    packet.timestamp = 1500  # End time in nanoseconds
    packet.track_event.type = TrackEvent.TYPE_SLICE_END
    packet.track_event.track_uuid = CUSTOM_TRACK_UUID
    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # Example Event 2: "Task B" - a separate, non-nested task occurring later
    packet = builder.add_packet()
    packet.timestamp = 1600  # Start time in nanoseconds
    packet.track_event.type = TrackEvent.TYPE_SLICE_BEGIN
    packet.track_event.track_uuid = CUSTOM_TRACK_UUID
    packet.track_event.name = "Task B"
    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    packet = builder.add_packet()
    packet.timestamp = 1800  # End time in nanoseconds
    packet.track_event.type = TrackEvent.TYPE_SLICE_END
    packet.track_event.track_uuid = CUSTOM_TRACK_UUID
    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # Example Event 3: An instantaneous event
    packet = builder.add_packet()
    packet.timestamp = 1900 # Timestamp in nanoseconds
    packet.track_event.type = TrackEvent.TYPE_INSTANT
    packet.track_event.track_uuid = CUSTOM_TRACK_UUID
    packet.track_event.name = "Milestone Y"
    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Basic Timeline Slices](/docs/images/converting-basic-slices.png)

You can query the slices in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT ts, dur, name FROM slice 
JOIN track ON slice.track_id = track.id 
WHERE track.name = 'My Custom Data Timeline';
```

## Nested Slices (Hierarchical Activities)

If an activity is made up of smaller ones, you can nest the slices. A child
slice has to start after its parent starts and finish before its parent ends.
For example:

- A function calling other functions.
- A coroutine launching child coroutines and waiting for them to finish.
- A compiler running lexing, parsing, optimization and code generation.
- A web server parsing headers, authenticating the user and querying a database
  while handling a request.

The UI draws child slices underneath their parent.

### Python Example: Nested Slices

This example creates several stacks of nested slices on one track. The packets
are written in timestamp order so that the nesting is correct. The `add_event`
helper is only there to reduce boilerplate.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # Define a unique UUID for this example's custom track
    NESTED_SLICE_TRACK_UUID = 987654321 # Example UUID

    # 1. Define the Custom Track for Nested Slices
    # Emit this once at the beginning.
    packet = builder.add_packet()
    packet.track_descriptor.uuid = NESTED_SLICE_TRACK_UUID
    packet.track_descriptor.name = "My Nested Operations Timeline"

    # Helper function to add a TrackEvent packet
    def add_event(ts, event_type, name=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = NESTED_SLICE_TRACK_UUID
        if name:
            packet.track_event.name = name
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # --- Stack 1: Operation Alpha ---
    add_event(ts=2000, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Operation Alpha")
    add_event(ts=2050, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Alpha.LoadConfig")
    add_event(ts=2150, event_type=TrackEvent.TYPE_SLICE_END) # Closes Alpha.LoadConfig
    add_event(ts=2200, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Alpha.Execute")
    add_event(ts=2250, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Alpha.Execute.SubX")
    add_event(ts=2350, event_type=TrackEvent.TYPE_SLICE_END) # Closes Alpha.Execute.SubX
    add_event(ts=2400, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Alpha.Execute.SubY")
    add_event(ts=2500, event_type=TrackEvent.TYPE_SLICE_END) # Closes Alpha.Execute.SubY
    add_event(ts=2800, event_type=TrackEvent.TYPE_SLICE_END) # Closes Alpha.Execute
    add_event(ts=3000, event_type=TrackEvent.TYPE_SLICE_END) # Closes Operation Alpha

    # --- Stack 2: Operation Beta (on the same track) ---
    add_event(ts=3200, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Operation Beta")
    add_event(ts=3250, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Beta.Initialize")
    add_event(ts=3350, event_type=TrackEvent.TYPE_SLICE_END) # Closes Beta.Initialize
    add_event(ts=3400, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Beta.Process")
    add_event(ts=3700, event_type=TrackEvent.TYPE_SLICE_END) # Closes Beta.Process
    add_event(ts=3800, event_type=TrackEvent.TYPE_SLICE_END) # Closes Operation Beta

    # --- An independent slice after all stacks ---
    add_event(ts=4000, event_type=TrackEvent.TYPE_SLICE_BEGIN, name="Cleanup")
    add_event(ts=4100, event_type=TrackEvent.TYPE_SLICE_END) # Closes Cleanup
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Nested Slices](/docs/images/converting-nested.png)

You can query the slices and their depth in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT ts, dur, name, depth FROM slice
JOIN track ON slice.track_id = track.id
WHERE track.name = 'My Nested Operations Timeline'
ORDER BY ts;
```

## Asynchronous Slices and Overlapping Events

Sometimes events overlap without being nested, e.g. when a process has several
network requests in flight or several components hold wakelocks at once.

You can't put these events on a single track because `TYPE_SLICE_END` always
closes the most recently opened slice _on that track_. Instead, give each
overlapping operation its own track with a unique UUID.

To keep the tracks together in the UI, give them all the same `name` in their
`TrackDescriptor`, e.g. "Network Connections". The slices on them can still have
different names, e.g. "GET /api/data". By default, the UI merges tracks with the
same name. See
[controlling track merging](/docs/reference/synthetic-track-event.md#controlling-track-merging)
for how to change this.

### Python Example: Asynchronous Slices

This example shows some network connections which overlap in time. Each
connection gets its own track and all the tracks have the same name.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # Common name for all individual connection tracks for UI grouping
    ASYNC_TRACK_GROUP_NAME = "HTTP Connections"

    # Helper to define a new track with a unique UUID
    def define_track(group_name):
        track_uuid = get_uuid()
        packet = builder.add_packet()
        packet.track_descriptor.uuid = track_uuid
        packet.track_descriptor.name = group_name
        return track_uuid

    # Helper to add a begin or end slice event to a specific track
    def add_slice_event(ts, event_type, event_track_uuid, name=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = event_track_uuid
        if name:
            packet.track_event.name = name
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # --- Network Connection 1 ---
    conn1_track_uuid = define_track(ASYNC_TRACK_GROUP_NAME)
    add_slice_event(ts=1000, event_type=TrackEvent.TYPE_SLICE_BEGIN, event_track_uuid=conn1_track_uuid, name="GET /data/config")
    add_slice_event(ts=1500, event_type=TrackEvent.TYPE_SLICE_END, event_track_uuid=conn1_track_uuid)

    # --- Network Connection 2 (Overlapping with Connection 1) ---
    conn2_track_uuid = define_track(ASYNC_TRACK_GROUP_NAME)
    add_slice_event(ts=1100, event_type=TrackEvent.TYPE_SLICE_BEGIN, event_track_uuid=conn2_track_uuid, name="POST /submit/form")
    add_slice_event(ts=2000, event_type=TrackEvent.TYPE_SLICE_END, event_track_uuid=conn2_track_uuid)

    # --- Network Connection 3 (Starts after 1 ends, overlaps with 2) ---
    conn3_track_uuid = define_track(ASYNC_TRACK_GROUP_NAME)
    add_slice_event(ts=1600, event_type=TrackEvent.TYPE_SLICE_BEGIN, event_track_uuid=conn3_track_uuid, name="GET /status/check")
    add_slice_event(ts=2200, event_type=TrackEvent.TYPE_SLICE_END, event_track_uuid=conn3_track_uuid)
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Asynchronous Slices](/docs/images/converting-async-slices.png)

You can query the slices from all the connection tracks in the UI's Query tab or
with [Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT ts, dur, name FROM slice
JOIN track ON slice.track_id = track.id
WHERE track.name = 'HTTP Connections'
ORDER BY ts;
```

## Counters (Values Changing Over Time)

Use a counter for a number which changes over time, such as memory usage, CPU
frequency, queue size or battery percentage.

To create a counter track:

1.  Write a `TrackDescriptor` with a `uuid`, a `name` and the `counter` field
    set. The `counter` field is what tells Perfetto that this is a counter
    track.
2.  Write `TrackEvent` packets with `type: TYPE_COUNTER`, a `timestamp` and
    either a `counter_value` (an integer) or a `double_counter_value` (a
    double).

### Python Example: Counters

This example tracks the number of outstanding network requests.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # UUID for the counter track
    OUTSTANDING_REQUESTS_TRACK_UUID = get_uuid()

    # 1. Define the Counter Track
    packet = builder.add_packet()
    track_desc = packet.track_descriptor
    track_desc.uuid = OUTSTANDING_REQUESTS_TRACK_UUID
    track_desc.name = "Outstanding Network Requests"
    # To mark this as a counter track, set the 'counter' field as existing.
    track_desc.counter.SetInParent()

    # Helper to add a counter event
    def add_counter_event(ts, value):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = TrackEvent.TYPE_COUNTER
        packet.track_event.track_uuid = OUTSTANDING_REQUESTS_TRACK_UUID
        packet.track_event.counter_value = value
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # 2. Emit counter values over time
    add_counter_event(ts=1000, value=0)
    add_counter_event(ts=1100, value=1) # One request starts
    add_counter_event(ts=1200, value=2) # Second request starts
    add_counter_event(ts=1300, value=3) # Third request starts
    add_counter_event(ts=1400, value=2) # First request finishes
    add_counter_event(ts=1500, value=2) # No change
    add_counter_event(ts=1600, value=1) # Second request finishes
    add_counter_event(ts=1700, value=0) # Third request finishes
    add_counter_event(ts=1800, value=1) # New request starts
    add_counter_event(ts=1900, value=0) # Last request finishes
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Counters](/docs/images/converting-counters.png)

You can query the counter values in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT ts, value FROM counter
JOIN track ON counter.track_id = track.id
WHERE track.name = 'Outstanding Network Requests';
```

## State Tracks (Named States Over Time)

Use a state track for something which is always in one of a set of named states,
such as a network connection which can be `Connecting`, `Connected` or `Idle`,
or an app which is in the foreground or background. You can think of it as a
counter whose values are words instead of numbers.

Unlike with slices, you only record when each state starts. Perfetto ends the
previous state at that point.

To create a state track:

1.  Write a `TrackDescriptor` with a `uuid`, a `name` and the `state` field set.
    The `state` field is what tells Perfetto that this is a state track.
2.  Write `TrackEvent` packets with `type: TYPE_STATE`, a `timestamp` and the
    new state in `name`. If you leave out the `name`, the current state ends without
    starting a new one.

### Python Example: State Tracks

This example tracks the state of a network connection.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # UUID for the state track
    CONNECTION_STATE_TRACK_UUID = get_uuid()

    # 1. Define the State Track
    packet = builder.add_packet()
    track_desc = packet.track_descriptor
    track_desc.uuid = CONNECTION_STATE_TRACK_UUID
    track_desc.name = "Network Connection"
    # To mark this as a state track, set the 'state' field as existing.
    track_desc.state.SetInParent()

    # Helper to add a state change. Leaving out the value ends the current
    # state without starting a new one.
    def add_state_event(ts, value=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = TrackEvent.TYPE_STATE
        packet.track_event.track_uuid = CONNECTION_STATE_TRACK_UUID
        if value is not None:
            packet.track_event.name = value
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # 2. Emit state changes over time
    add_state_event(ts=1000, value="Connecting")
    add_state_event(ts=1300, value="Connected")
    add_state_event(ts=2000, value="Idle")
    add_state_event(ts=2400, value="Connected")
    add_state_event(ts=3000)  # Disconnected: no state from here on
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![State tracks](/docs/images/converting-state-tracks.png)

You can query the states in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md). Each row is one state:

```sql
SELECT ts, dur, value FROM state
JOIN track ON state.track_id = track.id
WHERE track.name = 'Network Connection';
```

See [RFC-0023](https://github.com/google/perfetto/discussions/5549) for more
details on how state tracks work.

## Flows (Connecting Causally Related Events)

Flows are arrows between slices which show that one caused the other. They are
most useful when the slices are on different tracks, for example:

- A UI thread posts a task and a worker thread runs it.
- A client makes an RPC and a server handles it.
- An event is added to a message queue and processed later.

To create a flow, pick a unique 64-bit `flow_id` and add it to the `TrackEvent`s
you want to connect. Usually this means the `TYPE_SLICE_BEGIN` or
`TYPE_SLICE_END` event of the first slice and the `TYPE_SLICE_BEGIN` event of
the slice it caused. An event can have more than one `flow_id`.

If events belong to the same logical operation but didn't cause each other, you
can use correlation IDs instead of flows, or as well as them. The UI shows that
the events are related, e.g. by giving them the same color. See
[Linking Related Events with Correlation IDs](/docs/reference/synthetic-track-event.md#linking-related-events-with-correlation-ids).

### Python Example: Flows

In this example, a "Request Handler" track dispatches work to a "Data Processor"
track. One flow links the dispatch slice to the processing slice, and another
links the processing slice to the one where the handler acknowledges completion.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # --- Define Custom Tracks ---
    REQUEST_HANDLER_TRACK_UUID = get_uuid()
    DATA_PROCESSOR_TRACK_UUID = get_uuid()

    # Request Handler Track
    packet = builder.add_packet()
    packet.track_descriptor.uuid = REQUEST_HANDLER_TRACK_UUID
    packet.track_descriptor.name = "Request Handler"

    # Data Processor Track
    packet = builder.add_packet()
    packet.track_descriptor.uuid = DATA_PROCESSOR_TRACK_UUID
    packet.track_descriptor.name = "Data Processor"

    # Helper to add a slice event (BEGIN or END)
    def add_slice_event(ts, event_type, event_track_uuid, name=None, flow_ids=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = event_track_uuid
        if name:
            packet.track_event.name = name
        if flow_ids:
            for flow_id in flow_ids:
                packet.track_event.flow_ids.append(flow_id)
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # --- Define unique flow IDs for the causal links ---
    DISPATCH_TO_PROCESS_FLOW_ID = get_uuid()
    PROCESS_COMPLETION_FLOW_ID = get_uuid()

    # 1. Request Handler: Dispatch data processing (origin of the first flow)
    add_slice_event(ts=1000, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=REQUEST_HANDLER_TRACK_UUID, name="DispatchProcessing",
                    flow_ids=[DISPATCH_TO_PROCESS_FLOW_ID])
    add_slice_event(ts=1050, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=REQUEST_HANDLER_TRACK_UUID)

    # 2. Data Processor: Process the data (flow from handler's dispatch)
    # This slice's BEGIN event includes DISPATCH_TO_PROCESS_FLOW_ID, linking it.
    # It also starts the PROCESS_COMPLETION_FLOW_ID from its BEGIN event.
    add_slice_event(ts=1100, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=DATA_PROCESSOR_TRACK_UUID, name="ProcessDataItem",
                    flow_ids=[DISPATCH_TO_PROCESS_FLOW_ID, PROCESS_COMPLETION_FLOW_ID])
    add_slice_event(ts=1300, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=DATA_PROCESSOR_TRACK_UUID)

    # 3. Request Handler: Acknowledge completion (PROCESS_COMPLETION_FLOW_ID terminates here)
    add_slice_event(ts=1350, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=REQUEST_HANDLER_TRACK_UUID, name="AcknowledgeCompletion",
                    flow_ids=[PROCESS_COMPLETION_FLOW_ID])
    add_slice_event(ts=1400, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=REQUEST_HANDLER_TRACK_UUID)
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Flows](/docs/images/converting-flows.png)

You can query the flows in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT slice_out.name AS source_slice, slice_in.name AS dest_slice
FROM flow
JOIN slice AS slice_out ON flow.slice_out = slice_out.id
JOIN slice AS slice_in ON flow.slice_in = slice_in.id;
```

## Grouping Tracks with Hierarchies

If your trace has a lot of tracks, you can group them by setting `parent_uuid`
in the `TrackDescriptor` of the child tracks. The UI shows the result as a tree
which you can expand. For example, you could have a track for a machine, with a
child track for each GPU and a child of that for each GPU engine.

The parent track doesn't need to have any events of its own. If it does, you can
use them for anything you like, e.g. a summary of what's happening in the child
tracks.

### Python Example: Track Hierarchies

This example creates the following hierarchy:

- "Main System", which has its own summary slice.
  - "Subsystem A", which has no slices.
    - "Detail A.1", which has slices.
  - "Subsystem B", which has slices.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # --- Define Track UUIDs ---
    main_system_track_uuid = get_uuid()
    subsystem_a_track_uuid = get_uuid()
    subsystem_b_track_uuid = get_uuid()
    detail_a1_track_uuid = get_uuid()

    # Helper to define a TrackDescriptor
    def define_custom_track(track_uuid, name, parent_track_uuid=None):
        packet = builder.add_packet()
        desc = packet.track_descriptor
        desc.uuid = track_uuid
        desc.name = name
        if parent_track_uuid:
            desc.parent_uuid = parent_track_uuid

    # Helper to add a slice event
    def add_slice_event(ts, event_type, event_track_uuid, name=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = event_track_uuid
        if name:
            packet.track_event.name = name
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # 1. Define the Track Hierarchy
    define_custom_track(main_system_track_uuid, "Main System")
    define_custom_track(subsystem_a_track_uuid, "Subsystem A", parent_track_uuid=main_system_track_uuid)
    define_custom_track(subsystem_b_track_uuid, "Subsystem B", parent_track_uuid=main_system_track_uuid)
    define_custom_track(detail_a1_track_uuid, "Detail A.1", parent_track_uuid=subsystem_a_track_uuid)

    # 2. Emit slices on various tracks in the hierarchy

    # Slice on the parent "Main System" track (summary/overall activity)
    add_slice_event(ts=4800, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=main_system_track_uuid, name="System Initialization Phase")
    add_slice_event(ts=7000, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=main_system_track_uuid)

    # Slice on "Detail A.1" (child of "Subsystem A")
    add_slice_event(ts=5000, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=detail_a1_track_uuid, name="Activity in A.1")
    add_slice_event(ts=5500, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=detail_a1_track_uuid)

    # Slice on "Subsystem B"
    add_slice_event(ts=6000, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=subsystem_b_track_uuid, name="Work in Subsystem B")
    add_slice_event(ts=6200, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=subsystem_b_track_uuid)

    # Another slice on "Detail A.1"
    add_slice_event(ts=5600, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=detail_a1_track_uuid, name="Further Activity in A.1")
    add_slice_event(ts=5800, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=detail_a1_track_uuid)
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Grouping Tracks with Hierarchies](/docs/images/converting-track-groups.png)

You can query the slices from the whole hierarchy in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT slice.ts, slice.dur, slice.name, track.name AS track_name
FROM slice 
JOIN track ON slice.track_id = track.id 
WHERE track.name IN ('Main System', 'Subsystem A', 'Subsystem B', 'Detail A.1')
ORDER BY slice.ts;
```

## Track Hierarchies for Waterfall / Trace Views

You can also use track hierarchies to show how a request breaks down into steps,
like the trace or span views in distributed tracing systems.

To do this, create a root track for the whole request and a child track for each
step, such as a function call or RPC. If a step has steps of its own, make those
children of its track. Then put a slice on each track showing how long that step
took. When you expand the tree in the UI, the slices form a waterfall.

### Python Example: Service Request Breakdown

In this example, a frontend service calls an Authentication Service and then,
once that has finished, a Data Service.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # --- Define Track UUIDs ---
    root_request_track_uuid = get_uuid()
    auth_service_call_track_uuid = get_uuid()
    data_service_call_track_uuid = get_uuid()
    # UUID for an internal step within data_service_call
    data_service_internal_step_track_uuid = get_uuid()

    # Helper to define a TrackDescriptor
    def define_custom_track(track_uuid, name, parent_track_uuid=None):
        packet = builder.add_packet()
        desc = packet.track_descriptor
        desc.uuid = track_uuid
        desc.name = name
        if parent_track_uuid:
            desc.parent_uuid = parent_track_uuid

    # Helper to add a slice event
    def add_slice_event(ts, event_type, event_track_uuid, name=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = event_track_uuid
        if name:
            packet.track_event.name = name
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # 1. Define the Root Track for the overall request
    define_custom_track(root_request_track_uuid, "Frontend Request: /api/user/profile")

    # Add a slice for the total duration of the frontend request on its own track
    add_slice_event(ts=10000, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=root_request_track_uuid, name="Total Request Duration")

    # 2. Define child tracks for each service call (span) as children of the root request
    define_custom_track(auth_service_call_track_uuid, "Call: AuthService.AuthenticateUser",
                        parent_track_uuid=root_request_track_uuid)
    define_custom_track(data_service_call_track_uuid, "Call: DataService.GetUserData",
                        parent_track_uuid=root_request_track_uuid)

    # 3. Emit slices on these service call tracks
    # Auth Service Call
    add_slice_event(ts=10100, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=auth_service_call_track_uuid, name="AuthService.AuthenticateUser")
    add_slice_event(ts=10300, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=auth_service_call_track_uuid)

    # Data Service Call (starts after Auth completes)
    add_slice_event(ts=10350, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=data_service_call_track_uuid, name="DataService.GetUserData")

    # Simulate an internal step within DataService.GetUserData, shown on its own sub-track
    # This track will be a child of the "Call: DataService.GetUserData" track.
    define_custom_track(data_service_internal_step_track_uuid, "Internal: QueryDatabase",
                        parent_track_uuid=data_service_call_track_uuid)

    add_slice_event(ts=10400, event_type=TrackEvent.TYPE_SLICE_BEGIN,
                    event_track_uuid=data_service_internal_step_track_uuid, name="QueryDatabase")
    add_slice_event(ts=10550, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=data_service_internal_step_track_uuid)

    add_slice_event(ts=10600, event_type=TrackEvent.TYPE_SLICE_END, # End of DataService.GetUserData
                    event_track_uuid=data_service_call_track_uuid)

    # End of the total frontend request
    add_slice_event(ts=10700, event_type=TrackEvent.TYPE_SLICE_END,
                    event_track_uuid=root_request_track_uuid)
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Track Hierarchies for Waterfall / Trace Views](/docs/images/converting-waterfall.png)

You can query the timing of each step in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT slice.ts, slice.dur, slice.name, track.name AS service
FROM slice 
JOIN track ON slice.track_id = track.id 
WHERE track.name LIKE '%Request%' OR track.name LIKE '%Service%'
ORDER BY slice.ts;
```

## {#debug-annotations} Adding Debug Annotations to Events

You can attach key-value data to any `TrackEvent` using debug annotations. The
UI shows them when you click on the event. Use them for things like request IDs,
configuration values or error messages.

Values can be strings, integers, booleans, doubles, dictionaries or arrays. See
the `DebugAnnotation` protobuf message for the details.

### Python Example: Basic Debug Annotations

This example adds some simple key-value annotations.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # Define a unique UUID for your custom track
    DEBUG_TRACK_UUID = 87654321

    # 1. Define the Custom Track
    packet = builder.add_packet()
    packet.track_descriptor.uuid = DEBUG_TRACK_UUID
    packet.track_descriptor.name = "Debug Annotations Example"

    # Helper to add a slice event with debug annotations
    def add_slice_with_debug_annotations(ts, event_type, name=None, debug_annotations=None):
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = DEBUG_TRACK_UUID
        if name:
            packet.track_event.name = name

        # Add debug annotations
        if debug_annotations:
            for key, value in debug_annotations.items():
                annotation = packet.track_event.debug_annotations.add()
                annotation.name = key

                # Set the appropriate value field based on type
                if isinstance(value, bool):
                    annotation.bool_value = value
                elif isinstance(value, int):
                    annotation.int_value = value
                elif isinstance(value, float):
                    annotation.double_value = value
                elif isinstance(value, str):
                    annotation.string_value = value

        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # 2. Create slices with various debug annotations
    add_slice_with_debug_annotations(
        ts=1000,
        event_type=TrackEvent.TYPE_SLICE_BEGIN,
        name="Database Query",
        debug_annotations={
            "query_id": 12345,
            "table_name": "users",
            "is_cached": False,
            "timeout_ms": 5000.0
        }
    )

    add_slice_with_debug_annotations(
        ts=1200,
        event_type=TrackEvent.TYPE_SLICE_END
    )

    # Another example with different annotation types
    add_slice_with_debug_annotations(
        ts=1500,
        event_type=TrackEvent.TYPE_SLICE_BEGIN,
        name="HTTP Request",
        debug_annotations={
            "method": "POST",
            "url": "/api/users/create",
            "content_length": 2048,
            "keep_alive": True
        }
    )

    add_slice_with_debug_annotations(
        ts=1800,
        event_type=TrackEvent.TYPE_SLICE_END
    )
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Adding Debug Annotations](/docs/images/converting-debug-basic.png)

You can query the annotations in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT slice.name, EXTRACT_ARG(slice.arg_set_id, 'debug.query_id') AS query_id
FROM slice 
JOIN track ON slice.track_id = track.id 
WHERE track.name = 'Debug Annotations Example';
```

### Python Example: Nested Debug Annotations

This example adds annotations containing dictionaries and arrays.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # Define a unique UUID for your custom track
    NESTED_DEBUG_TRACK_UUID = 87654322

    # 1. Define the Custom Track
    packet = builder.add_packet()
    packet.track_descriptor.uuid = NESTED_DEBUG_TRACK_UUID
    packet.track_descriptor.name = "Nested Debug Annotations"

    # 2. Create a slice with nested debug annotations
    packet = builder.add_packet()
    packet.timestamp = 2000
    packet.track_event.type = TrackEvent.TYPE_SLICE_BEGIN
    packet.track_event.track_uuid = NESTED_DEBUG_TRACK_UUID
    packet.track_event.name = "Complex Operation"

    # Add a dictionary annotation with nested structure
    config_annotation = packet.track_event.debug_annotations.add()
    config_annotation.name = "config"

    # Add dictionary entries
    db_entry = config_annotation.dict_entries.add()
    db_entry.name = "database"
    db_entry.string_value = "postgres://localhost:5432/mydb"

    timeout_entry = config_annotation.dict_entries.add()
    timeout_entry.name = "timeout_ms"
    timeout_entry.int_value = 30000

    retry_entry = config_annotation.dict_entries.add()
    retry_entry.name = "retry_enabled"
    retry_entry.bool_value = True

    # Add an array annotation
    servers_annotation = packet.track_event.debug_annotations.add()
    servers_annotation.name = "server_list"

    # Add array values
    server1 = servers_annotation.array_values.add()
    server1.string_value = "server-1.example.com"

    server2 = servers_annotation.array_values.add()
    server2.string_value = "server-2.example.com"

    server3 = servers_annotation.array_values.add()
    server3.string_value = "server-3.example.com"

    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # End the slice
    packet = builder.add_packet()
    packet.timestamp = 2500
    packet.track_event.type = TrackEvent.TYPE_SLICE_END
    packet.track_event.track_uuid = NESTED_DEBUG_TRACK_UUID
    packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID
```

</details>

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Nested Debug Annotations](/docs/images/converting-debug-nested.png)

You can query the nested annotations in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT slice.name, 
       EXTRACT_ARG(slice.arg_set_id, 'debug.config.database') AS database,
       EXTRACT_ARG(slice.arg_set_id, 'debug.server_list[0]') AS first_server
FROM slice 
JOIN track ON slice.track_id = track.id 
WHERE track.name = 'Nested Debug Annotations';
```

## {#callstacks} Attaching Callstacks to Events

You can attach a callstack to an event to show which code path led to it. There
are two ways to do this:

1. **Inline callstacks**: put the function names, and optionally source
   locations, directly in each event. This is the simplest option and works well
   if your callstacks are mostly unique or you don't mind a larger trace.
2. **Interned callstacks**: write each callstack once and refer to it by ID from
   the events. Use this if the same callstacks appear many times or if you need
   binary/mapping information for symbolization.

This page only covers inline callstacks. See
[interned callstacks](/docs/reference/synthetic-track-event.md#callstacks) for
the other option.

### Python Example: Inline Callstacks

Each frame has a function name and, optionally, a source file and line number.

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    # Define a unique UUID for your custom track
    CALLSTACK_TRACK_UUID = 98765432

    def emit_track_event(
        ts,
        event_type,
        name=None,
        frames=None,
    ):
        """Helper to write a TrackEvent with an optional inline callstack."""
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.track_event.type = event_type
        packet.track_event.track_uuid = CALLSTACK_TRACK_UUID
        if name is not None:
            packet.track_event.name = name
        if frames:
            for function, source, line in frames:
                frame = packet.track_event.callstack.frames.add()
                frame.function_name = function
                if source:
                    frame.source_file = source
                if line is not None:
                    frame.line_number = line
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID

    # 1. Define the Custom Track
    packet = builder.add_packet()
    packet.track_descriptor.uuid = CALLSTACK_TRACK_UUID
    packet.track_descriptor.name = "Operations with Callstacks"

    # 2. Create a slice with an inline callstack
    emit_track_event(
        ts=3000,
        event_type=TrackEvent.TYPE_SLICE_BEGIN,
        name="ProcessRequest",
        frames=[
            ("main", "/src/app.cc", 42),
            ("HandleIncomingRequests", "/src/server.cc", 128),
            ("ProcessRequest", "/src/request_handler.cc", 256),
        ],
    )

    # End the slice with a callstack captured at slice completion
    emit_track_event(
        ts=3500,
        event_type=TrackEvent.TYPE_SLICE_END,
        frames=[
            ("main", None, None),
            ("HandleIncomingRequests", None, None),
            ("FinalizeRequest", "/src/request_handler.cc", 512),
        ],
    )

    # 3. Another slice with a minimal callstack (just function names)
    emit_track_event(
        ts=4000,
        event_type=TrackEvent.TYPE_SLICE_BEGIN,
        name="AllocateMemory",
        frames=[
            ("main", None, None),
            ("HandleIncomingRequests", None, None),
            ("AllocateMemory", None, None),
        ],
    )

    # End the slice
    emit_track_event(
        ts=4200,
        event_type=TrackEvent.TYPE_SLICE_END,
    )
```

</details>

NOTE: Frames are ordered from outermost (bottom of stack, e.g. `main()`) to
innermost (top of stack, where the event occurred).

You can also put a callstack on the slice end event. Trace Processor stores it
as `end_callsite_id`, separately from the `callsite_id` of the begin event, so
you can compare the two.

Run the script and open `my_custom_trace.pftrace` in the
[Perfetto UI](https://ui.perfetto.dev). You should see this:

![Inline Callstacks](/docs/images/converting-inline-callstacks.png)

You can also select an area of the timeline to get a flamegraph of the
callstacks:

![Inline Callstacks Area Select](/docs/images/inline-callstacks-flamegraph.png)

By default, each callstack counts once in the flamegraph. If you want to give
each one a value instead, e.g. bytes allocated, see
[Weighted Callstacks and Custom Measures](/docs/reference/synthetic-track-event.md#callstack-weights).

## Adding Trace-Level Metadata

Some data describes the whole trace rather than a single event or track, such as
a build ID, the hostname of the machine or the version of the tool which wrote
the trace. You can add this using the
[TraceAttributes](/protos/perfetto/common/trace_attributes.proto) message.

For each piece of metadata, add an `Attribute` to the
`trace_attributes.attribute` field of a `TracePacket` and set its `key` and
either `string_value` or `long_value`. Prefix the key with a reverse domain name
(e.g. `com.example.myapp.build_id`) so it doesn't collide with keys from other
producers.

These packets can go anywhere in the trace and don't need a `timestamp`,
`track_uuid` or `trusted_packet_sequence_id`.

NOTE: Only string and 64-bit integer values are supported. If you set the same
key more than once, in the same packet or in different ones, the last value
wins.

If you are recording a trace rather than generating one, you can set attributes
with `perfetto --add-attribute key=value`. These also end up in the
`trace_attribute.*` rows described below. For trace archives, you can use the
`attributes` section of a
[trace manifest](/docs/reference/perfetto-manifest.md#attributes), which uses a
separate `manifest_attribute.*` namespace.

### Python Example: Trace Metadata

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    def add_attribute(key, value):
        packet = builder.add_packet()
        attr = packet.trace_attributes.attribute.add()
        attr.key = key
        if isinstance(value, str):
            attr.string_value = value
        else:
            attr.long_value = value

    add_attribute("com.example.pipeline.version", "2.1.0")
    add_attribute("com.example.pipeline.num_workers", 8)
    add_attribute("com.example.hostname", "build-server-01")
```

</details>

These attributes don't appear on the timeline. To see them, run the script, open
`my_custom_trace.pftrace` in the [Perfetto UI](https://ui.perfetto.dev) and go
to the "Overview" page in the left sidebar. They are in the "Trace Attributes"
section of the "Metadata" tab.

![Trace attributes in the Overview page](/docs/images/converting-trace-attributes.png)

In Trace Processor, each attribute is a row in the `metadata` table. The key is
prefixed with `trace_attribute.` to separate it from the built-in metadata. You
can query them in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT name, ifnull(str_value, cast(int_value as text)) AS value
FROM metadata
WHERE name GLOB 'trace_attribute.*';
```

## Reporting Sampling Errors

If your data comes from a profiler which samples callstacks, some of the samples
may fail because the profiler couldn't read or unwind a thread's stack. You can
record these failures in the trace so that anyone looking at it knows how much
data is missing and why.

Stack samples are written as
[StackSample](/protos/perfetto/trace/profiling/stack_sample.proto) packets. To
report a failed sample, write a `StackSample` with the `error` field set instead
of a callstack:

1.  Describe the error with an `ErrorDescriptor`. For the kinds Perfetto knows
    about, set `builtin`: `BUILTIN_SAMPLE_FAILED` when the sample could not be
    taken at all, `BUILTIN_UNWIND_FAILED` when its stack could not be unwound.
2.  For any other kind, set `name` instead, namespaced with a
    reverse-domain-style prefix (e.g. `com.example.profiler.mapping_not_found`)
    so it doesn't collide with kinds used by other producers. You can also set
    a `severity` (`SEVERITY_INFO`, `SEVERITY_DATA_LOSS` or `SEVERITY_ERROR`;
    data loss if unset) and a `description`.
3.  Set the sample's `timestamp` and `task_context` as usual, but leave out the
    callstack.

If your sampler reports a lot of errors, you can intern the descriptors. Write
each one once in `interned_data.stack_sample_error_descriptors` with an `iid`
and refer to it from each sample with `error_iid`.

NOTE: A sample can't have both an error and a callstack. If it does, Trace
Processor keeps the error, ignores the callstack and counts the sample in the
`stack_sample_error_with_callstack` stat.

### Python Example: Sampling Errors

Use this code for `populate_packets`:

<details>
<summary><b>Click to expand/collapse Python code</b></summary>

```python
    from perfetto.protos.perfetto.trace.perfetto_trace_pb2 import StackSample

    ErrorDescriptor = StackSample.ErrorDescriptor

    def emit_sample(ts, frames=None, error=None):
        """Writes a StackSample with either a callstack or an error."""
        packet = builder.add_packet()
        packet.timestamp = ts
        packet.trusted_packet_sequence_id = TRUSTED_PACKET_SEQUENCE_ID
        sample = packet.stack_sample
        sample.task_context.pid = 1234
        sample.task_context.tid = 1234
        if error is not None:
            sample.error.CopyFrom(error)
        for function_name in frames or []:
            sample.callstack.frames.add().function_name = function_name

    # 1. A sample that was taken successfully
    emit_sample(ts=1000, frames=["main", "HandleRequest"])

    # 2. The sampler could not take this sample at all
    emit_sample(
        ts=2000,
        error=ErrorDescriptor(builtin=ErrorDescriptor.BUILTIN_SAMPLE_FAILED),
    )

    # 3. An error of a kind defined by the producer
    emit_sample(
        ts=3000,
        error=ErrorDescriptor(
            name="com.example.profiler.mapping_not_found",
            severity=ErrorDescriptor.SEVERITY_DATA_LOSS,
            description="No memory mapping was found for the sampled pc.",
        ),
    )
```

</details>

Trace Processor doesn't create a sample for an error. Instead, it counts the
errors of each kind in a stat: `stack_sample_failed` and
`stack_sample_unwind_failed` for the builtin kinds, and
`stack_sample_error.<name>` for the ones you define.

To see these in the [Perfetto UI](https://ui.perfetto.dev), go to the "Overview"
page in the left sidebar. Data losses are in the "Data Losses" tab, errors are
in the "Trace Errors" tab and the "Stats" tab has all of them.

You can also query them in the UI's Query tab or with
[Trace Processor](/docs/analysis/getting-started.md):
```sql
SELECT name, severity, value
FROM stats
WHERE name GLOB 'stack_sample_*' AND value > 0;
```

## Exporting the data back out

You can write the parsed tables of any trace to a file with the `export`
subcommand of Trace Processor:

```bash
trace_processor export perfetto -o archive.tar my_custom_trace.pftrace
trace_processor export arrow_tar -o tables.tar my_custom_trace.pftrace
trace_processor export arrow_zstd_tar -o tables_zstd.tar my_custom_trace.pftrace
trace_processor export sqlite -o trace.db my_custom_trace.pftrace
```

Use `perfetto` if you want to load the data into the same version of Trace
Processor again, `arrow_tar` for tools such as pandas, Polars or pyarrow,
`arrow_zstd_tar` for a smaller, zstd-compressed version of this, and `sqlite`
for a database which any SQLite tool can open. See
[Export trace data](/docs/getting-started/command-line-analysis.md#export-trace-data)
and the
[Trace Processor reference](/docs/reference/trace-processor-cli.md#subcommand-export)
for what each format contains.

## Next Steps

- [Writing synthetic traces using TrackEvent protobufs](/docs/reference/synthetic-track-event.md)
  covers the more advanced `TrackEvent` features, such as interning and
  controlling how tracks and events appear in the UI.
- If your trace is too large to build in memory, you can
  [stream it to a file](/docs/reference/synthetic-track-event.md#handling-large-traces-with-streaming)
  instead.
- If debug annotations aren't enough and you want your own schema, you can add
  typed fields to `TrackEvent` with a
  [proto extension](/docs/reference/synthetic-track-event.md#proto-extensions).
  [Extending TrackEvent with Custom Protos](/docs/instrumentation/extensions.md)
  explains how extensions work and how Trace Processor gets the descriptors.
- To analyze your data with SQL, see the
  [Trace Processor docs](/docs/analysis/getting-started.md). Your events will be
  in the standard tables, such as `slice`, `track` and `counter`.
