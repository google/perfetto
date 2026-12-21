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
from src.trace_processor.tables.metadata_tables import PROCESS_TABLE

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

ANDROID_FGS_STATE_TABLE = Table(
    python_module=__file__,
    class_name='AndroidFgsStateTable',
    sql_name='__intrinsic_android_fgs_state',
    columns=[
        C('ts', CppOptional(CppInt64())),
        C('fgs_start_ts', CppOptional(CppInt64())),
        C('upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('uid', CppOptional(CppInt32())),
        C('component_name', CppString()),
        C('event_name', CppOptional(CppString())),
        C('fgs_type', CppOptional(CppInt32())),
        C('caller_upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('caller_uid', CppOptional(CppInt32())),
        C('arg_set_id',
          CppOptional(CppUint32()),
          cpp_access=CppAccess.READ_AND_LOW_PERF_WRITE),
        C('is_initial', CppUint32()),
    ],
    tabledoc=TableDoc(
        doc='Android foreground service state events and initial snapshots.',
        group='Android',
        columns={
            'ts':
                'Timestamp of event; NULL for initial backfill row.',
            'fgs_start_ts':
                'Trace time at which the service entered foreground service '
                'state, converted from CLOCK_BOOTTIME fgs_start_ns. Set on '
                'fgs_stop, fgs_type_change, and initial backfill rows when '
                'known; NULL otherwise.',
            'upid':
                'Unique process ID of the app hosting the service, or NULL if '
                'not running or unknown.',
            'uid':
                'UID of the app hosting the service.',
            'component_name':
                'Component name of the service.',
            'event_name':
                'TrackEvent slice name (fgs_start, fgs_stop, fgs_type_change); '
                'NULL for initial backfill rows.',
            'fgs_type':
                'Bitmask of ForegroundServiceTypeFlag.',
            'caller_upid':
                'Unique process ID of the caller process, if available.',
            'caller_uid':
                'UID of the caller app, if available.',
            'arg_set_id':
                ColumnDoc(
                    'Argument set holding decoded foreground_service_type[i] '
                    'entries.',
                    joinable='args.arg_set_id'),
            'is_initial':
                '1 for synthesized initial state row, 0 for change event.',
        },
    ),
)

ANDROID_SERVICE_CONNECTION_STATE_TABLE = Table(
    python_module=__file__,
    class_name='AndroidServiceConnectionStateTable',
    sql_name='__intrinsic_android_service_connection_state',
    columns=[
        C('ts', CppOptional(CppInt64())),
        C('bind_start_ts', CppOptional(CppInt64())),
        C('bind_id', CppInt32()),
        C('host_upid',
          CppOptional(CppTableId(PROCESS_TABLE)),
          cpp_access=CppAccess.READ_AND_LOW_PERF_WRITE),
        C('host_uid', CppOptional(CppInt32())),
        C('component_name', CppString()),
        C('client_upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('client_uid', CppOptional(CppInt32())),
        C('event_name', CppOptional(CppString())),
        C('bind_flags_32', CppOptional(CppInt32())),
        C('bind_flags_32_to_64', CppOptional(CppInt32())),
        C('service_dead', CppOptional(CppUint32())),
        C('arg_set_id',
          CppOptional(CppUint32()),
          cpp_access=CppAccess.READ_AND_LOW_PERF_WRITE),
        C('is_initial', CppUint32()),
    ],
    tabledoc=TableDoc(
        doc='Android service binding connection state events and initial '
        'snapshots.',
        group='Android',
        columns={
            'ts':
                'Timestamp of event; NULL for initial backfill row.',
            'bind_start_ts':
                'Trace time at which the binding was created, converted from '
                'CLOCK_BOOTTIME bind_start_ns. Populated from any event or '
                'initial snapshot carrying bind_start_ns; NULL otherwise.',
            'bind_id':
                'Unique identifier for the binding.',
            'host_upid':
                'Unique process ID of the app hosting the service, or NULL if '
                'not running or unknown. Backfilled from connection or '
                'snapshot resolution for pre-death cold binds.',
            'host_uid':
                'UID of the app hosting the service.',
            'component_name':
                'Component name of the service.',
            'client_upid':
                'Unique process ID of the client process holding the binding, '
                'or NULL if not running or unknown.',
            'client_uid':
                'UID of the client app holding the binding.',
            'event_name':
                'TrackEvent slice name (service_binding, '
                'service_connection_added, service_connection_flags_changed, '
                'service_connection_dead, service_connection_host_died, '
                'service_connection_removed); NULL for initial backfill rows.',
            'bind_flags_32':
                'Lower 32 bits of bind flags (ServiceBindFlag bitmask).',
            'bind_flags_32_to_64':
                'Upper 32 bits of bind flags (ServiceBindFlagLongBits '
                'bitmask).',
            'service_dead':
                '1 if the service side of the binding is dead, 0 if alive, '
                'NULL if unchanged/unspecified on the event.',
            'arg_set_id':
                ColumnDoc(
                    'Argument set holding decoded bind_flags_32[i] and '
                    'bind_flags_32_to_64[i] entries.',
                    joinable='args.arg_set_id'),
            'is_initial':
                '1 for synthesized initial state row, 0 for change event.',
        },
    ),
)

ANDROID_SERVICE_GROUP_STATE_TABLE = Table(
    python_module=__file__,
    class_name='AndroidServiceGroupStateTable',
    sql_name='__intrinsic_android_service_group_state',
    columns=[
        C('ts', CppOptional(CppInt64())),
        C('upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('uid', CppOptional(CppInt32())),
        C('component_name', CppString()),
        C('event_name', CppOptional(CppString())),
        C('connection_group', CppOptional(CppInt32())),
        C('connection_importance', CppOptional(CppInt32())),
        C('caller_upid', CppOptional(CppTableId(PROCESS_TABLE))),
        C('caller_uid', CppOptional(CppInt32())),
        C('is_initial', CppUint32()),
    ],
    tabledoc=TableDoc(
        doc='Android isolated service connection group state events and '
        'initial snapshots.',
        group='Android',
        columns={
            'ts':
                'Timestamp of event; NULL for initial backfill row.',
            'upid':
                'Unique process ID of the app hosting the service, or NULL if '
                'not running or unknown.',
            'uid':
                'UID of the app hosting the service.',
            'component_name':
                'Component name of the service.',
            'event_name':
                'TrackEvent slice name (service_group_changed or '
                'service_destroy); NULL for initial backfill rows.',
            'connection_group':
                'Connection group of the isolated host process set by '
                'Context.updateServiceGroup().',
            'connection_importance':
                'Connection importance within the connection group.',
            'caller_upid':
                'Unique process ID of the caller process, if available.',
            'caller_uid':
                'UID of the caller app, if available.',
            'is_initial':
                '1 for synthesized initial state row, 0 for change event.',
        },
    ),
)

ALL_TABLES = [
    ANDROID_PROCESS_STATE_TABLE,
    ANDROID_FREEZER_STATE_TABLE,
    ANDROID_PROCESS_GROUP_TABLE,
    ANDROID_FGS_STATE_TABLE,
    ANDROID_SERVICE_CONNECTION_STATE_TABLE,
    ANDROID_SERVICE_GROUP_STATE_TABLE,
]
