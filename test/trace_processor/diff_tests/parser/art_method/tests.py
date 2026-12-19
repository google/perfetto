#!/usr/bin/env python3
# Copyright (C) 2023 The Android Open Source Project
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

from python.generators.diff_tests.testing import DataPath
from python.generators.diff_tests.testing import Path
from python.generators.diff_tests.testing import Csv
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import ExpectedError
from python.generators.diff_tests.testing import RawText
from python.generators.diff_tests.testing import TestSuite


class ArtMethodParser(TestSuite):

  def test_art_method_smoke(self):
    return DiffTestBlueprint(
        trace=DataPath('art-method-tracing.trace'),
        query="""
          INCLUDE PERFETTO MODULE slices.with_context;

          SELECT ts, dur, name, thread_name, extract_arg(arg_set_id, 'pathname') AS pathname
          FROM thread_slice
          ORDER BY dur desc
          LIMIT 10
        """,
        out=Csv('''
          "ts","dur","name","thread_name","pathname"
          430421819633000,182000,"androidx.benchmark.MethodTracing.start: (Ljava/lang/String;)Landroidx/benchmark/Profiler$ResultFile;","Instr: androidx.test.runner.AndroidJUnitRunner","Profiler.kt"
          430421819633000,175000,"androidx.benchmark.ProfilerKt.startRuntimeMethodTracing: (Ljava/lang/String;Z)Landroidx/benchmark/Profiler$ResultFile;","Instr: androidx.test.runner.AndroidJUnitRunner","Profiler.kt"
          430421819634000,67000,"android.os.Debug.startMethodTracing: (Ljava/lang/String;II)V","Instr: androidx.test.runner.AndroidJUnitRunner","Debug.java"
          430421819635000,62000,"dalvik.system.VMDebug.startMethodTracing: (Ljava/lang/String;IIZI)V","Instr: androidx.test.runner.AndroidJUnitRunner","VMDebug.java"
          430421819636000,57000,"dalvik.system.VMDebug.startMethodTracingFilename: (Ljava/lang/String;IIZI)V","Instr: androidx.test.runner.AndroidJUnitRunner","VMDebug.java"
          430421819788000,19000,"androidx.benchmark.Profiler$ResultFile.<init>: (Ljava/lang/String;Ljava/lang/String;)V","Instr: androidx.test.runner.AndroidJUnitRunner","Profiler.kt"
          430421819795000,2000,"kotlin.jvm.internal.Intrinsics.checkNotNullParameter: (Ljava/lang/Object;Ljava/lang/String;)V","Instr: androidx.test.runner.AndroidJUnitRunner","Intrinsics.java"
          430421819817000,2000,"androidx.benchmark.vmtrace.ArtTraceTest.myTracedMethod: ()V","Instr: androidx.test.runner.AndroidJUnitRunner","ArtTraceTest.kt"
          430421819801000,1000,"kotlin.jvm.internal.Intrinsics.checkNotNullParameter: (Ljava/lang/Object;Ljava/lang/String;)V","Instr: androidx.test.runner.AndroidJUnitRunner","Intrinsics.java"
          430421819804000,1000,"java.lang.Object.<init>: ()V","Instr: androidx.test.runner.AndroidJUnitRunner","Object.java"
        '''))

  def test_art_method_streaming_smoke(self):
    return DiffTestBlueprint(
        trace=DataPath('art-method-tracing-streaming.trace'),
        query="""
          INCLUDE PERFETTO MODULE slices.with_context;

          SELECT ts, dur, name, thread_name, extract_arg(arg_set_id, 'pathname') AS pathname
          FROM thread_slice
          ORDER BY dur desc
          LIMIT 10
        """,
        out=Csv('''
          "ts","dur","name","thread_name","pathname"
          793682939000,26513017000,"java.util.concurrent.ThreadPoolExecutor.getTask: ()Ljava/lang/Runnable;","AsyncTask #1","ThreadPoolExecutor.java"
          793682939000,26513017000,"java.util.concurrent.LinkedBlockingQueue.take: ()Ljava/lang/Object;","AsyncTask #1","LinkedBlockingQueue.java"
          793682939000,26513017000,"java.util.concurrent.locks.AbstractQueuedSynchronizer$ConditionObject.await: ()V","AsyncTask #1","AbstractQueuedSynchronizer.java"
          793682939000,26513017000,"java.util.concurrent.locks.LockSupport.park: (Ljava/lang/Object;)V","AsyncTask #1","LockSupport.java"
          793682939000,26513017000,"sun.misc.Unsafe.park: (ZJ)V","AsyncTask #1","Unsafe.java"
          793682939000,26513017000,"java.lang.Thread.parkFor$: (J)V","AsyncTask #1","Thread.java"
          793682939000,26513017000,"java.lang.Object.wait: (JI)V","AsyncTask #1","Object.java"
          810910588000,13004716000,"java.lang.Object.wait: ()V","ReferenceQueueDaemon","Object.java"
          808685761000,12599705000,"java.lang.Object.wait: (JI)V","OkHttp ConnectionPool","Object.java"
          800148789000,10759203000,"java.lang.Object.wait: ()V","ReferenceQueueDaemon","Object.java"
        '''))

  def test_art_method_v2_smoke(self):
    return DiffTestBlueprint(
        trace=Path('art_method_v2.py'),
        query="""
          INCLUDE PERFETTO MODULE slices.with_context;

          SELECT ts, dur, name, thread_name, extract_arg(arg_set_id, 'pathname') AS pathname, extract_arg(arg_set_id, 'line_number') AS line_number
          FROM thread_slice
          ORDER BY ts ASC
        """,
        out=Csv('''
          "ts","dur","name","thread_name","pathname","line_number"
          165000100000,10000000000,"com.android.internal.os.RuntimeInit$MethodAndArgsCaller.run: ()V","main","RuntimeInit.java",548
          165000200000,100000,"java.lang.reflect.Method.invoke: (Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;","main","Method.java",598
        '''))

  def test_art_method_v2_thread_cpu(self):
    return DiffTestBlueprint(
        trace=Path('art_method_v2_thread_cpu.py'),
        query="""
          INCLUDE PERFETTO MODULE slices.with_context;

          SELECT ts, dur, name, thread_name, extract_arg(arg_set_id, 'pathname') AS pathname
          FROM thread_slice
          ORDER BY ts ASC
        """,
        out=Csv('''
          "ts","dur","name","thread_name","pathname"
          170000000000,142402,"android.app.ProfilerInfo.closeFd: ()V","main","ProfilerInfo.java"
          170000050000,70000,"android.os.ParcelFileDescriptor.close: ()V","main","ParcelFileDescriptor.java"
        '''))

  def test_art_method_v2_aosp_layout(self):
    return DiffTestBlueprint(
        trace=Path('art_method_v2_aosp.py'),
        query="""
          INCLUDE PERFETTO MODULE slices.with_context;

          SELECT ts, dur, name, thread_name, extract_arg(arg_set_id, 'pathname') AS pathname
          FROM thread_slice
          ORDER BY ts ASC
        """,
        out=Csv('''
          "ts","dur","name","thread_name","pathname"
          1100000,400000,"com.example.Foo.outer: ()V","main","Foo.java"
          1200000,100000,"com.example.Foo.inner: ()V","main","Foo.java"
        '''))

  def test_art_method_track_type(self):
    return DiffTestBlueprint(
        trace=DataPath('art-method-tracing.trace'),
        query="""
          SELECT DISTINCT t.type, t.name, thread.name as thread_name
          FROM track t
          JOIN slice s ON s.track_id = t.id
          JOIN thread_track tt ON tt.id = t.id
          JOIN thread USING (utid)
          WHERE s.name LIKE '%.%: %'
          ORDER BY t.type;
        """,
        out=Csv('''
          "type","name","thread_name"
          "art_method_tracing","[NULL]","main"
          "art_method_tracing","[NULL]","HeapTaskDaemon"
          "art_method_tracing","[NULL]","ReferenceQueueDaemon"
          "art_method_tracing","[NULL]","FinalizerDaemon"
          "art_method_tracing","[NULL]","FinalizerWatchdogDaemon"
          "art_method_tracing","[NULL]","Instr: androidx.test.runner.AndroidJUnitRunner"
          "art_method_tracing","[NULL]","InstrumentationConnectionThread"
        '''))

  def test_art_method_v2_track_type(self):
    return DiffTestBlueprint(
        trace=Path('art_method_v2.py'),
        query="""
          SELECT DISTINCT t.type, t.name, thread.name as thread_name
          FROM track t
          JOIN slice s ON s.track_id = t.id
          JOIN thread_track tt ON tt.id = t.id
          JOIN thread USING (utid)
          WHERE s.name LIKE '%.%: %'
          ORDER BY t.type;
        """,
        out=Csv('''
          "type","name","thread_name"
          "art_method_tracing","[NULL]","main"
        '''))

  # An empty line inside a header section must fail the import with a parse
  # error instead of crashing.
  def test_art_method_empty_option_line(self):
    return DiffTestBlueprint(
        trace=RawText('*version\n3\n\nclock=dual\n*threads\n*methods\n*end\n'),
        query='SELECT 1;',
        out=ExpectedError('unable to parse option'))

  def test_art_method_empty_thread_line(self):
    return DiffTestBlueprint(
        trace=RawText('*version\n3\nclock=dual\n*threads\n\n*methods\n*end\n'),
        query='SELECT 1;',
        out=ExpectedError('expected only one tab in thread line'))

  def test_art_method_empty_method_line(self):
    return DiffTestBlueprint(
        trace=RawText('*version\n3\nclock=dual\n*threads\n*methods\n\n*end\n'),
        query='SELECT 1;',
        out=ExpectedError('method line must have at least an id'))
