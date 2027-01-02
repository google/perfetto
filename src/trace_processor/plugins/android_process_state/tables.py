# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

from python.generators.trace_processor_table.public import Column as C
from python.generators.trace_processor_table.public import ColumnDoc
from python.generators.trace_processor_table.public import CppAccess
from python.generators.trace_processor_table.public import CppAccessDuration
from python.generators.trace_processor_table.public import CppInt32
from python.generators.trace_processor_table.public import CppInt64
from python.generators.trace_processor_table.public import CppOptional
from python.generators.trace_processor_table.public import CppString
from python.generators.trace_processor_table.public import CppTableId
from python.generators.trace_processor_table.public import CppUint32
from python.generators.trace_processor_table.public import Table
from python.generators.trace_processor_table.public import TableDoc
from src.trace_processor.tables.metadata_tables import MACHINE_TABLE
from src.trace_processor.tables.metadata_tables import PROCESS_TABLE
from src.trace_processor.tables.slice_tables import SLICE_TABLE

ANDROID_PROCESS_STATE_TABLE = Table(
    python_module=__file__,
    class_name='AndroidProcessStateTable',
    sql_name='__intrinsic_android_process_state',
    columns=[
        C('ts',
          CppOptional(CppInt64()),
          cpp_access=CppAccess.READ,
          cpp_access_duration=CppAccessDuration.POST_FINALIZATION),
        C('state_start_ts', CppOptional(CppInt64())),
        C('upid', CppTableId(PROCESS_TABLE), cpp_access=CppAccess.READ),
        C('proc_state', CppOptional(CppString())),
        C('oom_score', CppOptional(CppInt32())),
        C('capability_flags', CppOptional(CppInt32())),
        C('process_group', CppOptional(CppString())),
        C('reason', CppOptional(CppString())),
        C('seq_id', CppOptional(CppInt64())),
        C('cpu_time_reasons', CppOptional(CppInt32())),
        C('implicit_cpu_time_reasons', CppOptional(CppInt32())),
        C('freeze_policy_flags', CppOptional(CppInt32())),
        C('arg_set_id',
          CppOptional(CppUint32()),
          cpp_access=CppAccess.READ_AND_LOW_PERF_WRITE),
        C('is_initial', CppUint32(), cpp_access=CppAccess.READ),
    ],
    tabledoc=TableDoc(
        doc='Per-process state events from snapshots and track events.',
        group='Android',
        columns={
            'ts':
                'Timestamp of event; NULL for initial backfill row.',
            'state_start_ts':
                'For initial backfill rows: trace time at which the process '
                'entered the initial proc_state, converted from the '
                'CLOCK_BOOTTIME prev_proc_state_start_ns of the earliest change '
                'or died event or, for processes without such events, '
                'proc_state_start_ns of the trace-stop snapshot. NULL if unknown '
                '(not reported, <= 0, not convertible, or after the event or '
                'snapshot reporting it) and for change rows, whose start is '
                'ts. Negative values and values after the reporting event or '
                'snapshot are dropped and reported via the '
                'android_process_state_invalid_start_ts stat.',
            'upid':
                'Unique process ID.',
            'proc_state':
                'Process state enum name or value.',
            'oom_score':
                'OOM score.',
            'capability_flags':
                'Capability flags.',
            'process_group':
                'Process group enum name or value, as seen by OomAdjuster '
                '(the scheduling group it computed for the process). See '
                '__intrinsic_android_process_group for the groups '
                'requested through Process.setProcessGroup.',
            'reason':
                'Reason for state change (if from track event).',
            'seq_id':
                'OOM adjuster sequence ID (if from track event).',
            'cpu_time_reasons':
                'Bitmask of reasons for granting PROCESS_CAPABILITY_CPU_TIME '
                '(if from track event).',
            'implicit_cpu_time_reasons':
                'Bitmask of reasons for granting '
                'PROCESS_CAPABILITY_IMPLICIT_CPU_TIME (if from track event).',
            'freeze_policy_flags':
                'Bitmask of boolean freeze policy states '
                '(if from track event).',
            'arg_set_id':
                ColumnDoc(
                    'Argument set holding decoded capability_flags[i], '
                    'cpu_time_reasons[i], implicit_cpu_time_reasons[i], and '
                    'freeze_policy_flags[i] entries.',
                    joinable='args.arg_set_id'),
            'is_initial':
                '1 for synthesized initial state row, 0 for change event.',
        },
    ),
)

ANDROID_FREEZER_STATE_TABLE = Table(
    python_module=__file__,
    class_name='AndroidFreezerStateTable',
    sql_name='__intrinsic_android_freezer_state',
    columns=[
        C('ts',
          CppOptional(CppInt64()),
          cpp_access=CppAccess.READ,
          cpp_access_duration=CppAccessDuration.POST_FINALIZATION),
        C('upid', CppTableId(PROCESS_TABLE), cpp_access=CppAccess.READ),
        C('unfrozen_dur_ms', CppOptional(CppInt64()),
          cpp_access=CppAccess.READ),
        C('frozen_dur_ms', CppOptional(CppInt64()), cpp_access=CppAccess.READ),
        C('unfreeze_reason',
          CppOptional(CppString()),
          cpp_access=CppAccess.READ),
        C('unfrozen_start_ts', CppOptional(CppInt64())),
        C('frozen_start_ts', CppOptional(CppInt64())),
        C('is_initial', CppUint32(), cpp_access=CppAccess.READ),
    ],
    tabledoc=TableDoc(
        doc='Process freezer events from snapshots and track events.',
        group='Android',
        columns={
            'ts':
                'Timestamp of freezer event; NULL for initial backfill row.',
            'upid':
                'Unique process ID.',
            'unfrozen_dur_ms':
                'Time since last unfrozen in milliseconds.',
            'frozen_dur_ms':
                'Time since last frozen in milliseconds.',
            'unfreeze_reason':
                'Reason for unfreezing.',
            'unfrozen_start_ts':
                'Trace time at which the process was last unfrozen, converted '
                'from CLOCK_BOOTTIME unfrozen_start_ns. Set on freeze events '
                'and on initial rows of processes unfrozen at trace stop. NULL '
                'if unknown (not reported, <= 0, not convertible, or after '
                'the event or snapshot reporting it). Negative values and '
                'values after the reporting event or snapshot are dropped and '
                'reported via the android_process_state_invalid_start_ts '
                'stat.',
            'frozen_start_ts':
                'Trace time at which the process was last frozen, converted '
                'from CLOCK_BOOTTIME frozen_start_ns. Set on unfreeze events '
                'and on initial rows of processes frozen at trace stop. NULL '
                'if unknown (not reported, <= 0, not convertible, or after '
                'the event or snapshot reporting it). Negative values and '
                'values after the reporting event or snapshot are dropped and '
                'reported via the android_process_state_invalid_start_ts '
                'stat.',
            'is_initial':
                '1 for synthesized initial state row, 0 for track event.',
        },
    ),
)

ANDROID_PROCESS_GROUP_TABLE = Table(
    python_module=__file__,
    class_name='AndroidProcessGroupTable',
    sql_name='__intrinsic_android_process_group',
    columns=[
        C('ts', CppInt64()),
        C('upid', CppTableId(PROCESS_TABLE)),
        C('uid', CppOptional(CppInt32())),
        C('process_group', CppOptional(CppString())),
    ],
    tabledoc=TableDoc(
        doc='''
          Process groups requested through Process.setProcessGroup, one row
          per call, from AndroidProcessGroupChangedEvent track events.
          The calling process emits the event (on its own track) before the
          native call, which can fail (e.g. when the target process is gone),
          and also when the group does not change, so rows are requests
          rather than deduplicated changes of the process's actual group.
          Unlike __intrinsic_android_process_state.process_group (OomAdjuster's
          view), this reflects every caller of Process.setProcessGroup. There
          are no initial rows: the event carries no previous group, so the
          group before a process's first event is unknown.
        ''',
        group='Android',
        columns={
            'ts': 'Timestamp of the Process.setProcessGroup call.',
            'upid': 'Unique process ID.',
            'uid':
                'Uid of the target process, if the caller passed it '
                '(Process.setProcessGroup(uid, pid, group)); NULL otherwise.',
            'process_group':
                'Requested process group enum name (e.g. '
                'PROCESS_GROUP_TOP_APP), or its value if unknown; NULL if the '
                'event has no group.',
        },
    ),
)

ANDROID_SERVICE_STATE_EVENT_TABLE = Table(
    python_module=__file__,
    class_name='AndroidServiceStateEventTable',
    sql_name='__intrinsic_android_service_state_event',
    columns=[
        C('ts', CppInt64()),
        C('machine_id', CppTableId(MACHINE_TABLE)),
        C('slice_id', CppTableId(SLICE_TABLE)),
        C('upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('uid', CppOptional(CppInt32())),
        C('component_name', CppString()),
        C('caller_upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('caller_uid', CppOptional(CppInt32())),
        C('bind_id', CppOptional(CppInt32())),
        C('fgs_type', CppOptional(CppInt32())),
        C('prev_fgs_type', CppOptional(CppInt32())),
        C('fgs_start_ts', CppOptional(CppInt64())),
        C('bind_flags_32', CppOptional(CppInt32())),
        C('bind_flags_32_to_64', CppOptional(CppInt32())),
        C('prev_bind_flags_32', CppOptional(CppInt32())),
        C('prev_bind_flags_32_to_64', CppOptional(CppInt32())),
        C('bind_start_ts', CppOptional(CppInt64())),
        C('connection_group', CppOptional(CppInt32())),
        C('connection_importance', CppOptional(CppInt32())),
        C('prev_connection_group', CppOptional(CppInt32())),
        C('prev_connection_importance', CppOptional(CppInt32())),
    ],
    tabledoc=TableDoc(
        doc='Raw Android service, FGS, and connection state track events '
        '(1:1 with AndroidServiceStateChangedEvent). Join slice_id with '
        'slice for event name and reflected TrackEvent args.',
        group='Android',
        columns={
            'ts':
                'Timestamp of the event.',
            'machine_id':
                'Machine ID on which this event occurred.',
            'slice_id':
                'ID of the corresponding TrackEvent slice.',
            'upid':
                'Unique process ID of the app hosting the service, or NULL.',
            'uid':
                'UID of the app hosting the service.',
            'component_name':
                'Component name of the service.',
            'caller_upid':
                'Unique process ID of the caller process, or NULL.',
            'caller_uid':
                'UID of the caller app, if available.',
            'bind_id':
                'Identifier for the service binding, if applicable.',
            'fgs_type':
                'Bitmask of ForegroundServiceTypeFlag.',
            'prev_fgs_type':
                'Previous ForegroundServiceTypeFlag bitmask.',
            'fgs_start_ts':
                'Trace time converted from CLOCK_BOOTTIME fgs_start_ns.',
            'bind_flags_32':
                'Lower 32 bits of bind flags (ServiceBindFlag).',
            'bind_flags_32_to_64':
                'Upper 32 bits of bind flags (ServiceBindFlagLongBits).',
            'prev_bind_flags_32':
                'Previous lower 32 bits of bind flags.',
            'prev_bind_flags_32_to_64':
                'Previous upper 32 bits of bind flags.',
            'bind_start_ts':
                'Trace time converted from CLOCK_BOOTTIME bind_start_ns.',
            'connection_group':
                'Isolated service connection group.',
            'connection_importance':
                'Isolated service connection importance.',
            'prev_connection_group':
                'Previous isolated service connection group.',
            'prev_connection_importance':
                'Previous isolated service connection importance.',
        },
    ),
)

ANDROID_SERVICE_STATE_SNAPSHOT_TABLE = Table(
    python_module=__file__,
    class_name='AndroidServiceStateSnapshotTable',
    sql_name='__intrinsic_android_service_state_snapshot',
    columns=[
        C('ts', CppInt64()),
        C('machine_id', CppTableId(MACHINE_TABLE)),
        C('host_upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('uid', CppInt32()),
        C('component_name', CppString()),
        C('start_requested', CppUint32()),
        C('fg_required', CppUint32()),
        C('is_foreground', CppUint32()),
        C('fgs_type', CppInt32()),
        C('fgs_start_ts', CppOptional(CppInt64())),
        C('restart_pending', CppUint32()),
        C('connection_group', CppInt32()),
        C('connection_importance', CppInt32()),
        C('bind_id', CppOptional(CppInt32())),
        C('client_upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('client_uid', CppOptional(CppInt32())),
        C('bind_flags_32', CppOptional(CppInt32())),
        C('bind_flags_32_to_64', CppOptional(CppInt32())),
        C('service_dead', CppOptional(CppUint32())),
        C('bind_start_ts', CppOptional(CppInt64())),
    ],
    tabledoc=TableDoc(
        doc='Raw AndroidServiceStateSnapshot rows at their snapshot ts '
        '(one row per (Record, Connection), or one row with NULL connection '
        'columns when a Record has no connections).',
        group='Android',
        columns={
            'ts':
                'Timestamp of the snapshot packet.',
            'machine_id':
                'Machine ID on which this snapshot was taken.',
            'host_upid':
                'Unique process ID of the app hosting the service, or NULL.',
            'uid':
                'UID of the app hosting the service.',
            'component_name':
                'Component name of the service.',
            'start_requested':
                '1 if startService() was called and not stopped.',
            'fg_required':
                '1 if startForegroundService() is awaiting startForeground().',
            'is_foreground':
                '1 if the service is currently a foreground service.',
            'fgs_type':
                'Bitmask of ForegroundServiceTypeFlag.',
            'fgs_start_ts':
                'Trace time converted from CLOCK_BOOTTIME fgs_start_ns.',
            'restart_pending':
                '1 if a service restart is scheduled.',
            'connection_group':
                'Isolated service connection group (0 if unset).',
            'connection_importance':
                'Isolated service connection importance (0 if unset).',
            'bind_id':
                'Identifier for the service binding, or NULL if unbound.',
            'client_upid':
                'Unique process ID of the client process, or NULL.',
            'client_uid':
                'UID of the client app, or NULL if unbound.',
            'bind_flags_32':
                'Lower 32 bits of bind flags (ServiceBindFlag), or NULL.',
            'bind_flags_32_to_64':
                'Upper 32 bits of bind flags (ServiceBindFlagLongBits), or NULL.',
            'service_dead':
                '1 if the service side of the binding is dead, 0 if alive, or NULL.',
            'bind_start_ts':
                'Trace time converted from CLOCK_BOOTTIME bind_start_ns.',
        },
    ),
)

ALL_TABLES = [
    ANDROID_PROCESS_STATE_TABLE,
    ANDROID_FREEZER_STATE_TABLE,
    ANDROID_PROCESS_GROUP_TABLE,
    ANDROID_SERVICE_STATE_EVENT_TABLE,
    ANDROID_SERVICE_STATE_SNAPSHOT_TABLE,
]
