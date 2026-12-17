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

from python.generators.diff_tests.testing import Path, DataPath, Metric
from python.generators.diff_tests.testing import Csv, Json, TextProto
from python.generators.diff_tests.testing import DiffTestBlueprint
from python.generators.diff_tests.testing import TestSuite


class ProfilingHeapGraph(TestSuite):

  def test_heap_graph_flamegraph(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_baseapk.textproto'),
        query="""
        SELECT
          id,
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size,
          parent_id
        FROM experimental_flamegraph(
          'graph',
          (SELECT max(graph_sample_ts) FROM heap_graph_object),
          NULL,
          (SELECT max(upid) FROM heap_graph_object),
          NULL,
          NULL
        )
        LIMIT 10;
        """,
        out=Path('heap_graph_flamegraph.out'))

  def test_heap_graph_bitmap_fields(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            types {
              id: 1
              class_name: "android.graphics.Bitmap"
            }
            objects {
              id: 1
              type_id: 1
              self_size: 64
              bitmap_id_field: 123
              bitmap_source_id_field: 456
              bitmap_width_field: 100
              bitmap_height_field: 200
            }
            continued: false
            index: 0
          }
        }
        """),
        query="""
        SELECT
          p.field_name,
          p.field_type,
          p.long_value,
          p.int_value
        FROM heap_graph_object o
          JOIN heap_graph_object_data d ON o.object_data_id = d.id
          JOIN heap_graph_primitive p USING (field_set_id)
        ORDER BY p.field_name;
        """,
        out=Csv('''
          "field_name","field_type","long_value","int_value"
          "android.graphics.Bitmap.mHeight","int","[NULL]",200
          "android.graphics.Bitmap.mId","long",123,"[NULL]"
          "android.graphics.Bitmap.mSourceId","long",456,"[NULL]"
          "android.graphics.Bitmap.mWidth","int","[NULL]",100
        '''))

  def test_heap_graph_object(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_baseapk.textproto'),
        query="""
        SELECT o.id,
               o.upid,
               o.graph_sample_ts,
               o.self_size,
               o.reference_set_id,
               o.reachable,
               o.heap_type,
               c.name AS type_name,
               c.deobfuscated_name AS deobfuscated_type_name,
               o.root_type
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id;
        """,
        out=Path('heap_graph_object.out'))

  def test_heap_graph_reference(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_baseapk.textproto'),
        query="""
          SELECT
            id,
            reference_set_id,
            owner_id,
            owned_id,
            field_name,
            field_type_name,
            deobfuscated_field_name
          FROM heap_graph_reference;
        """,
        out=Path('heap_graph_reference.out'))

  def test_heap_graph_object_2(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_deobfuscate_pkg.textproto'),
        query="""
        SELECT o.id,
               o.upid,
               o.graph_sample_ts,
               o.self_size,
               o.reference_set_id,
               o.reachable,
               o.heap_type,
               c.name AS type_name,
               c.deobfuscated_name AS deobfuscated_type_name,
               o.root_type
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id;
        """,
        out=Path('heap_graph_object.out'))

  def test_heap_graph_duplicate_flamegraph(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          timestamp: 10
          process_stats {
            processes {
              pid: 2
              rss_anon_kb: 1000
              vm_swap_kb: 3000
              oom_score_adj: 0
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            types {
              id: 1
              class_name: "FactoryProducerDelegateImplActor"
              location_id: 1
            }
            roots {
              root_type: ROOT_JAVA_FRAME
              object_ids: 0x01
              object_ids: 0x01
            }
            objects {
              id: 0x01
              type_id: 1
              self_size: 64
            }
            continued: false
            index: 0
          }
        }
        """),
        query="""
        SELECT
          id,
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size,
          parent_id
        FROM experimental_flamegraph(
          'graph',
          (SELECT max(graph_sample_ts) FROM heap_graph_object),
          NULL,
          (SELECT max(upid) FROM heap_graph_object),
          NULL,
          NULL
        )
        LIMIT 10;
        """,
        out=Path('heap_graph_duplicate_flamegraph.out'))

  def test_heap_graph_flamegraph_2(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph.textproto'),
        query="""
        SELECT
          id,
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size,
          parent_id
        FROM experimental_flamegraph(
          'graph',
          (SELECT max(graph_sample_ts) FROM heap_graph_object),
          NULL,
          (SELECT max(upid) FROM heap_graph_object),
          NULL,
          NULL
        )
        LIMIT 10;
        """,
        out=Csv('''
          "id","depth","name","map_name","count","cumulative_count","size","cumulative_size","parent_id"
          0,0,"FactoryProducerDelegateImplActor [ROOT_JAVA_FRAME]","JAVA",1,2,64,96,"[NULL]"
          1,1,"Foo","JAVA",1,1,32,32,0
          2,0,"DeobfuscatedA[] [ROOT_JAVA_FRAME]","JAVA",1,1,256,256,"[NULL]"
          3,0,"android.os.Parcel [ROOT_VM_INTERNAL]","JAVA",1,1,256,256,"[NULL]"
                '''))

  def test_heap_graph_flamegraph_truncated(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            continued: false
            # Starting after packet zero marks the graph as truncated.
            index: 1
          }
        }
        """),
        query="""
        SELECT
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size
        FROM experimental_flamegraph(
          'graph',
          (SELECT ts FROM heap_graph),
          NULL,
          (SELECT upid FROM heap_graph),
          NULL,
          NULL
        );
        """,
        out=Csv('''
          "depth","name","map_name","count","cumulative_count","size","cumulative_size"
          0,"ERROR: INCOMPLETE GRAPH (try increasing buffer size)","JAVA",1,1,1,1
        '''))

  def test_heap_graph_object_3(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph.textproto'),
        query="""
        SELECT o.id,
               o.upid,
               o.graph_sample_ts,
               o.self_size,
               o.reference_set_id,
               o.reachable,
               o.heap_type,
               c.name AS type_name,
               c.deobfuscated_name AS deobfuscated_type_name,
               o.root_type
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id;
        """,
        out=Csv('''
          "id","upid","graph_sample_ts","self_size","reference_set_id","reachable","heap_type","type_name","deobfuscated_type_name","root_type"
          0,2,10,64,0,1,"HEAP_TYPE_APP","FactoryProducerDelegateImplActor","[NULL]","ROOT_JAVA_FRAME"
          1,2,10,32,"[NULL]",1,"HEAP_TYPE_APP","Foo","[NULL]","[NULL]"
          2,2,10,128,"[NULL]",0,"HEAP_TYPE_APP","Foo","[NULL]","[NULL]"
          3,2,10,1024,3,0,"HEAP_TYPE_APP","a","DeobfuscatedA","[NULL]"
          4,2,10,256,"[NULL]",1,"HEAP_TYPE_APP","a[]","DeobfuscatedA[]","ROOT_JAVA_FRAME"
          5,2,10,256,"[NULL]",0,"HEAP_TYPE_APP","java.lang.Class<a[]>","java.lang.Class<DeobfuscatedA[]>","[NULL]"
          6,2,10,256,"[NULL]",1,"HEAP_TYPE_ZYGOTE","android.os.Parcel","[NULL]","ROOT_VM_INTERNAL"
        '''))

  def test_heap_graph_object_reference_set_id(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph.textproto'),
        query="""
        SELECT o.reference_set_id
        FROM heap_graph_object o
        WHERE o.reference_set_id = 3
        """,
        out=Csv('''
          "reference_set_id"
          3
        '''))

  def test_heap_graph_reference_2(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph.textproto'),
        query="""
          SELECT
            id,
            reference_set_id,
            owner_id,
            owned_id,
            field_name,
            field_type_name,
            deobfuscated_field_name
          FROM heap_graph_reference;
        """,
        out=Path('heap_graph_reference.out'))

  def test_heap_graph_two_locations(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_two_locations.textproto'),
        query="""
        SELECT o.id,
               o.upid,
               o.graph_sample_ts,
               o.self_size,
               o.reference_set_id,
               o.reachable,
               c.name AS type_name,
               c.deobfuscated_name AS deobfuscated_type_name,
               o.root_type
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id;
        """,
        out=Csv('''
          "id","upid","graph_sample_ts","self_size","reference_set_id","reachable","type_name","deobfuscated_type_name","root_type"
          0,2,10,64,0,1,"FactoryProducerDelegateImplActor","[NULL]","ROOT_JAVA_FRAME"
          1,2,10,32,"[NULL]",1,"a","Foo","[NULL]"
          2,2,10,128,"[NULL]",0,"a","Foo","[NULL]"
          3,2,10,256,2,0,"a","DeobfuscatedA","[NULL]"
          4,2,10,256,"[NULL]",1,"a[]","DeobfuscatedA[]","ROOT_JAVA_FRAME"
          5,2,10,256,"[NULL]",0,"java.lang.Class<a[]>","java.lang.Class<DeobfuscatedA[]>","[NULL]"
        '''))

  # A mapping without a package name applies to classes in every location.
  def test_heap_graph_deobfuscate_no_package(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_deobfuscate_no_package.textproto'),
        query="""
        SELECT name, deobfuscated_name
        FROM heap_graph_class
        ORDER BY 1, 2;
        """,
        out=Csv('''
          "name","deobfuscated_name"
          "FactoryProducerDelegateImplActor","[NULL]"
          "a","DeobfuscatedA"
          "a","DeobfuscatedA"
          "a[]","DeobfuscatedA[]"
          "java.lang.Class<a[]>","java.lang.Class<DeobfuscatedA[]>"
        '''))

  def test_heap_graph_object_4(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_legacy.textproto'),
        query="""
        SELECT o.id,
               o.upid,
               o.graph_sample_ts,
               o.self_size,
               o.reference_set_id,
               o.reachable,
               o.heap_type,
               c.name AS type_name,
               c.deobfuscated_name AS deobfuscated_type_name,
               o.root_type
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id;
        """,
        out=Path('heap_graph_object.out'))

  def test_heap_graph_reference_3(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_legacy.textproto'),
        query="""
          SELECT
              id,
              reference_set_id,
              owner_id,
              owned_id,
              field_name,
              field_type_name,
              deobfuscated_field_name
          FROM heap_graph_reference;
        """,
        out=Path('heap_graph_reference.out'))

  def test_heap_graph_interleaved_object(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_interleaved.textproto'),
        query="""
        SELECT o.id,
               o.upid,
               o.graph_sample_ts,
               o.self_size,
               o.reference_set_id,
               o.reachable,
               c.name AS type_name,
               c.deobfuscated_name AS deobfuscated_type_name,
               o.root_type
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id;
        """,
        out=Csv('''
          "id","upid","graph_sample_ts","self_size","reference_set_id","reachable","type_name","deobfuscated_type_name","root_type"
          0,2,10,64,0,1,"FactoryProducerDelegateImplActor","[NULL]","ROOT_JAVA_FRAME"
          1,2,10,32,"[NULL]",1,"Foo","[NULL]","[NULL]"
          2,2,10,128,"[NULL]",0,"Foo","[NULL]","[NULL]"
          3,2,10,256,1,0,"a","DeobfuscatedA","[NULL]"
          4,3,10,64,"[NULL]",1,"FactoryProducerDelegateImplActor","[NULL]","ROOT_JAVA_FRAME"
        '''))

  def test_heap_graph_interleaved_reference(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_interleaved.textproto'),
        query="""
          SELECT
            id,
            reference_set_id,
            owner_id,
            owned_id,
            field_name,
            field_type_name,
            deobfuscated_field_name
          FROM heap_graph_reference;
        """,
        out=Csv('''
          "id","reference_set_id","owner_id","owned_id","field_name","field_type_name","deobfuscated_field_name"
          0,0,0,1,"FactoryProducerDelegateImplActor.foo","[NULL]","[NULL]"
          1,1,3,0,"a.a","[NULL]","DeobfuscatedA.deobfuscatedA"
        '''))

  def test_heap_graph_flamegraph_system_server_heap_graph(self):
    return DiffTestBlueprint(
        trace=DataPath('system-server-heap-graph-new.pftrace'),
        query="""
        SELECT
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size
        FROM experimental_flamegraph(
          'graph',
          (SELECT max(graph_sample_ts) FROM heap_graph_object),
          NULL,
          (SELECT max(upid) FROM heap_graph_object),
          NULL,
          NULL
        )
        ORDER BY cumulative_size DESC, name
        LIMIT 10;
        """,
        out=Path('heap_graph_flamegraph_system-server-heap-graph.out'))

  def test_heap_graph_root_sorting(self):
    # We expect RootA to be the parent because it comes first alphabetically
    return DiffTestBlueprint(
        trace=Path('heap_graph_root_sorting.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.memory.heap_graph.class_tree;
        SELECT
          p.name AS parent_of_child
        FROM _heap_graph_class_tree c
        JOIN _heap_graph_class_tree p ON c.parent_id = p.id
        WHERE c.name = 'Child';
        """,
        out=Csv('''
          "parent_of_child"
          "RootA"
        '''))

  def test_heap_graph_root_sorting_reverse(self):
    # We expect RootA to be the parent because it comes first alphabetically
    return DiffTestBlueprint(
        trace=Path('heap_graph_root_sorting_reverse.textproto'),
        query="""
        INCLUDE PERFETTO MODULE android.memory.heap_graph.class_tree;
        SELECT
          p.name AS parent_of_child
        FROM _heap_graph_class_tree c
        JOIN _heap_graph_class_tree p ON c.parent_id = p.id
        WHERE c.name = 'Child';
        """,
        out=Csv('''
          "parent_of_child"
          "RootA"
        '''))

  def test_heap_profile_flamegraph_system_server_native_profile(self):
    return DiffTestBlueprint(
        trace=DataPath('system-server-native-profile'),
        query="""
        SELECT
          ts,
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size,
          alloc_count,
          cumulative_alloc_count,
          alloc_size,
          cumulative_alloc_size,
          source_file,
          line_number
        FROM experimental_flamegraph(
          'native',
          605908369259172,
          NULL,
          1,
          NULL,
          NULL
        )
        ORDER BY depth, name, map_name, cumulative_size, cumulative_count
        LIMIT 10;
        """,
        out=Csv('''
          "ts","depth","name","map_name","count","cumulative_count","size","cumulative_size","alloc_count","cumulative_alloc_count","alloc_size","cumulative_alloc_size","source_file","line_number"
          605908369259172,0,"__libc_init","/apex/com.android.runtime/lib64/bionic/libc.so",0,0,0,0,0,7,0,29012,"[NULL]","[NULL]"
          605908369259172,0,"__start_thread","/apex/com.android.runtime/lib64/bionic/libc.so",0,8,0,84848,0,210,0,1084996,"[NULL]","[NULL]"
          605908369259172,1,"_ZL15__pthread_startPv","/apex/com.android.runtime/lib64/bionic/libc.so",0,8,0,84848,0,210,0,1084996,"[NULL]","[NULL]"
          605908369259172,1,"main","/system/bin/app_process64",0,0,0,0,0,7,0,29012,"[NULL]","[NULL]"
          605908369259172,2,"_ZN3art6Thread14CreateCallbackEPv","/apex/com.android.art/lib64/libart.so",0,3,0,57144,0,133,0,736946,"[NULL]","[NULL]"
          605908369259172,2,"_ZN7android14AndroidRuntime15javaThreadShellEPv","/system/lib64/libandroid_runtime.so",0,5,0,27704,0,77,0,348050,"[NULL]","[NULL]"
          605908369259172,2,"_ZN7android14AndroidRuntime5startEPKcRKNS_6VectorINS_7String8EEEb","/system/lib64/libandroid_runtime.so",0,0,0,0,0,7,0,29012,"[NULL]","[NULL]"
          605908369259172,3,"_ZN3art35InvokeVirtualOrInterfaceWithJValuesIPNS_9ArtMethodEEENS_6JValueERKNS_33ScopedObjectAccessAlreadyRunnableEP8_jobjectT_PK6jvalue","/apex/com.android.art/lib64/libart.so",0,3,0,57144,0,133,0,736946,"[NULL]","[NULL]"
          605908369259172,3,"_ZN7_JNIEnv20CallStaticVoidMethodEP7_jclassP10_jmethodIDz","/system/lib64/libandroid_runtime.so",0,0,0,0,0,7,0,29012,"[NULL]","[NULL]"
          605908369259172,3,"_ZN7android6Thread11_threadLoopEPv","/system/lib64/libutils.so",0,5,0,27704,0,77,0,348050,"[NULL]","[NULL]"
        '''))

  def test_heap_profile_tracker_new_stack(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_tracker_new_stack.textproto'),
        query="""
        SELECT id, ts, upid, heap_name, callsite_id, count, size
        FROM heap_profile_allocation;
        """,
        out=Csv("""
        "id","ts","upid","heap_name","callsite_id","count","size"
        0,0,0,"unknown",0,1,1
        1,0,0,"unknown",0,-1,-1
        2,1,0,"unknown",0,1,1
        3,1,0,"unknown",0,-1,-1
        """))

  def test_heap_profile_tracker_twoheaps(self):
    return DiffTestBlueprint(
        trace=Path('heap_profile_tracker_twoheaps.textproto'),
        query="""
        SELECT id, ts, upid, heap_name, callsite_id, count, size
        FROM heap_profile_allocation;
        """,
        out=Csv("""
        "id","ts","upid","heap_name","callsite_id","count","size"
        0,0,0,"libc.malloc",0,1,1
        1,0,0,"libc.malloc",0,-1,-1
        2,0,0,"custom",0,1,1
        3,0,0,"custom",0,-1,-1
        """))

  def test_heap_graph_flamegraph_focused(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_branching.textproto'),
        query="""
        SELECT
          id,
          depth,
          name,
          count,
          cumulative_count,
          size,
          cumulative_size,
          parent_id
        FROM experimental_flamegraph(
          'graph',
          (SELECT max(graph_sample_ts) FROM heap_graph_object),
          NULL,
          (SELECT max(upid) FROM heap_graph_object),
          NULL,
          'left'
        )
        LIMIT 10;
        """,
        out=Path('heap_graph_flamegraph_focused.out'))

  def test_heap_graph_superclass(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_superclass.textproto'),
        query="""
        SELECT c.id, c.superclass_id, c.name, s.name AS superclass_name, c.location
        FROM heap_graph_class c LEFT JOIN heap_graph_class s ON c.superclass_id = s.id;
        """,
        out=Csv("""
        "id","superclass_id","name","superclass_name","location"
        0,"[NULL]","java.lang.Class<java.lang.Object>","[NULL]","l1"
        1,"[NULL]","java.lang.Class<MySuperClass>","[NULL]","l1"
        2,"[NULL]","java.lang.Class<MyChildClass>","[NULL]","l2"
        3,"[NULL]","java.lang.Object","[NULL]","l1"
        4,3,"MySuperClass","java.lang.Object","l1"
        5,4,"MyChildClass","MySuperClass","l2"
        """))

  def test_heap_graph_native_size(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_native_size.textproto'),
        query="""
        SELECT c.name AS type_name,
               o.native_size
        FROM heap_graph_object o JOIN heap_graph_class c ON o.type_id = c.id
        WHERE o.root_type = "ROOT_JAVA_FRAME";
        """,
        out=Csv("""
        "type_name","native_size"
        "android.graphics.Bitmap",123456
        "android.os.BinderProxy",0
        """))

  def test_heap_graph_native_size_flamegraph(self):
    return DiffTestBlueprint(
        trace=Path('heap_graph_native_size.textproto'),
        query="""
        SELECT
          depth,
          name,
          map_name,
          count,
          cumulative_count,
          size,
          cumulative_size,
          alloc_count,
          cumulative_alloc_count,
          alloc_size,
          cumulative_alloc_size
        FROM experimental_flamegraph(
          'graph',
          (SELECT max(graph_sample_ts) FROM heap_graph_object),
          NULL,
          (SELECT max(upid) FROM heap_graph_object),
          NULL,
          NULL
        )
        WHERE name LIKE '[native] %';
        """,
        out=Csv('''
          "depth","name","map_name","count","cumulative_count","size","cumulative_size","alloc_count","cumulative_alloc_count","alloc_size","cumulative_alloc_size"
          1,"[native] android.graphics.Bitmap [ROOT_JAVA_FRAME]","JAVA",1,1,123456,123456,0,0,0,0
        '''))

  def test_heap_graph_runtime_internal_(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            types {
              id: 3
              class_name: "java.lang.Object"
            }
            types {
              id: 4
              class_name: "java.lang.DexCache"
              superclass_id: 3
            }
            roots {
              root_type: ROOT_JAVA_FRAME
              object_ids: 5
            }
            objects {
              id: 5
              type_id: 4
              runtime_internal_object_id: 6
              self_size: 64
            }
            objects {
              id: 6
              type_id: 3
              self_size: 32
            }
            continued: false
            index: 0
          }
        }
        """),
        query="""
        SELECT
          r.field_name,
          ca.name owner,
          cb.name owned
        FROM heap_graph_reference r
        JOIN heap_graph_object a ON a.id = r.owner_id
        JOIN heap_graph_class ca ON ca.id = a.type_id
        JOIN heap_graph_object b ON b.id = r.owned_id
        JOIN heap_graph_class cb ON cb.id = b.type_id
        """,
        out=Csv("""
        "field_name","owner","owned"
        "runtimeInternalObjects","java.lang.DexCache","java.lang.Object"
        """))

  def test_heap_graph_heap_size(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            heap_bytes_allocated: 100000
            types {
              id: 1
              class_name: "java.lang.Object"
            }
            objects {
              id: 1
              type_id: 1
              self_size: 64
            }
            continued: false
            index: 0
          }
        }
        """),
        query="""
        SELECT ts, heap_size
        FROM heap_graph;
        """,
        out=Csv("""
        "ts","heap_size"
        10,100000
        """))

  def test_heap_graph_potentially_merged(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            location_names {
              iid: 1
              str: "/data/app/~~ASDFG==/invalid.test.android-SDASD/test.apk"
            }
            types {
              id: 1
              class_name: "java.lang.Object"
              location_id: 1
            }
            types {
              id: 2
              class_name: "a"
              location_id: 1
            }
            types {
              id: 3
              class_name: "b"
              location_id: 1
            }
            types {
              id: 4
              class_name: "b[]"
              location_id: 1
            }
            types {
              id: 5
              class_name: "java.lang.Class<b>"
              location_id: 1
            }
            types {
              id: 6
              class_name: "c"
              location_id: 1
            }
            objects {
              id: 1
              type_id: 1
              self_size: 64
            }
            continued: false
            index: 0
          }
        }
        packet {
          deobfuscation_mapping {
            obfuscated_classes {
              obfuscated_name: "a"
              deobfuscated_name: "DeobfuscatedA"
            }
            obfuscated_classes {
              obfuscated_name: "b"
              deobfuscated_name: "DeobfuscatedB"
              merged_classes {
                unknown_merged_classes: true
              }
            }
            obfuscated_classes {
              obfuscated_name: "c"
              deobfuscated_name: "DeobfuscatedC"
              merged_classes {
                merged_classes {
                  name: "MergedIntoC"
                }
              }
            }
          }
        }
        """),
        query="""
        SELECT name, deobfuscated_name, potentially_merged
        FROM heap_graph_class
        ORDER BY name;
        """,
        out=Csv("""
        "name","deobfuscated_name","potentially_merged"
        "a","DeobfuscatedA",0
        "b","DeobfuscatedB",1
        "b[]","DeobfuscatedB[]",1
        "c","DeobfuscatedC",1
        "java.lang.Class<b>","java.lang.Class<DeobfuscatedB>",1
        "java.lang.Object","[NULL]",0
        """))

  def test_heap_graph_root_distance(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "system_server"
              uid: 1000
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            field_names {
              iid: 1
              str: "java.lang.Object ref"
            }
            field_names {
              iid: 2
              str: "java.lang.Object java.lang.ref.Reference.referent"
            }
            types {
              id: 1
              class_name: "RootA"
              reference_field_id: 1
              reference_field_id: 1
              reference_field_id: 1
            }
            types {
              id: 2
              class_name: "RootB"
              reference_field_id: 1
            }
            types {
              id: 3
              class_name: "Mid1"
              reference_field_id: 1
            }
            types {
              id: 4
              class_name: "Mid2"
              reference_field_id: 1
            }
            types {
              id: 5
              class_name: "Shared"
            }
            types {
              id: 6
              class_name: "SoftRef"
              kind: KIND_SOFT_REFERENCE
              reference_field_id: 2
            }
            types {
              id: 7
              class_name: "SoftTarget"
            }
            types {
              id: 8
              class_name: "WeakRef"
              kind: KIND_WEAK_REFERENCE
              reference_field_id: 2
            }
            types {
              id: 9
              class_name: "WeakTarget"
            }
            types {
              id: 10
              class_name: "Unreachable"
            }
            roots {
              root_type: ROOT_JAVA_FRAME
              object_ids: 1
            }
            roots {
              root_type: ROOT_JNI_GLOBAL
              object_ids: 2
            }
            objects {
              id: 1
              type_id: 1
              self_size: 16
              reference_object_id: 3
              reference_object_id: 6
              reference_object_id: 8
            }
            objects {
              id: 2
              type_id: 2
              self_size: 16
              reference_object_id: 5
            }
            objects {
              id: 3
              type_id: 3
              self_size: 16
              reference_object_id: 4
            }
            objects {
              id: 4
              type_id: 4
              self_size: 16
              reference_object_id: 5
            }
            objects {
              id: 5
              type_id: 5
              self_size: 16
            }
            objects {
              id: 6
              type_id: 6
              self_size: 16
              reference_object_id: 7
            }
            objects {
              id: 7
              type_id: 7
              self_size: 16
            }
            objects {
              id: 8
              type_id: 8
              self_size: 16
              reference_object_id: 9
            }
            objects {
              id: 9
              type_id: 9
              self_size: 16
            }
            objects {
              id: 10
              type_id: 10
              self_size: 16
            }
            continued: false
            index: 0
          }
        }
        """),
        query="""
        SELECT
          c.name AS type_name,
          o.reachable,
          o.root_type,
          o.root_distance
        FROM heap_graph_object o
        JOIN heap_graph_class c ON o.type_id = c.id
        ORDER BY c.name;
        """,
        out=Csv("""
        "type_name","reachable","root_type","root_distance"
        "Mid1",1,"[NULL]",1
        "Mid2",1,"[NULL]",2
        "RootA",1,"ROOT_JAVA_FRAME",0
        "RootB",1,"ROOT_JNI_GLOBAL",0
        "Shared",1,"[NULL]",1
        "SoftRef",1,"[NULL]",1
        "SoftTarget",1,"[NULL]",2
        "Unreachable",0,"[NULL]",-1
        "WeakRef",1,"[NULL]",1
        "WeakTarget",0,"[NULL]",-1
        """))

  # com.example.app and com.example.lib both define class a with instance field
  # a.b and static field a.s. AppSub inherits a.b from com.example.lib's a so
  # it must get the lib name, while location 3 fails to parse and falls back to
  # com.example.app.
  def test_heap_graph_field_deobfuscation_per_package(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          packages_list {
            packages {
              name: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            location_names {
              iid: 1
              str: "/data/app/~~ASDFG==/com.example.app-SDASD/base.apk"
            }
            location_names {
              iid: 2
              str: "/data/app/~~ASDFG==/com.example.lib-SDASD/module.apk"
            }
            location_names {
              iid: 3
              str: "base.apk!classes.dex"
            }
            field_names {
              iid: 1
              str: "java.lang.Object a.b"
            }
            field_names {
              iid: 2
              str: "java.lang.Object a.s"
            }
            types {
              id: 1
              class_name: "a"
              location_id: 1
              reference_field_id: 1
            }
            types {
              id: 2
              class_name: "java.lang.Class<a>"
              location_id: 1
            }
            types {
              id: 3
              class_name: "a"
              location_id: 2
              reference_field_id: 1
            }
            types {
              id: 4
              class_name: "java.lang.Class<a>"
              location_id: 2
            }
            types {
              id: 5
              class_name: "AppSub"
              location_id: 1
              superclass_id: 3
            }
            types {
              id: 6
              class_name: "a"
              location_id: 3
              reference_field_id: 1
            }
            types {
              id: 7
              class_name: "java.lang.Object"
              location_id: 1
            }
            objects {
              id: 1
              type_id: 1
              self_size: 32
              reference_object_id: 7
            }
            objects {
              id: 2
              type_id: 2
              self_size: 32
              reference_field_id: 2
              reference_object_id: 7
            }
            objects {
              id: 3
              type_id: 3
              self_size: 32
              reference_object_id: 7
            }
            objects {
              id: 4
              type_id: 4
              self_size: 32
              reference_field_id: 2
              reference_object_id: 7
            }
            objects {
              id: 5
              type_id: 5
              self_size: 32
              reference_object_id: 7
            }
            objects {
              id: 6
              type_id: 6
              self_size: 32
              reference_object_id: 7
            }
            objects {
              id: 7
              type_id: 7
              self_size: 16
            }
            continued: false
            index: 0
          }
        }
        packet {
          deobfuscation_mapping {
            package_name: "com.example.app"
            obfuscated_classes {
              obfuscated_name: "a"
              deobfuscated_name: "AppModel"
              obfuscated_members {
                obfuscated_name: "b"
                deobfuscated_name: "item"
              }
              obfuscated_members {
                obfuscated_name: "s"
                deobfuscated_name: "defaultModel"
              }
            }
          }
        }
        packet {
          deobfuscation_mapping {
            package_name: "com.example.lib"
            obfuscated_classes {
              obfuscated_name: "a"
              deobfuscated_name: "LibClient"
              obfuscated_members {
                obfuscated_name: "b"
                deobfuscated_name: "token"
              }
              obfuscated_members {
                obfuscated_name: "s"
                deobfuscated_name: "instance"
              }
            }
          }
        }
        """),
        query="""
        SELECT
          coalesce(c.deobfuscated_name, c.name) AS owner_class,
          c.location AS owner_location,
          r.field_name,
          r.deobfuscated_field_name
        FROM heap_graph_reference r
        JOIN heap_graph_object o ON r.owner_id = o.id
        JOIN heap_graph_class c ON o.type_id = c.id
        ORDER BY 1, 2, 3;
        """,
        out=Csv("""
        "owner_class","owner_location","field_name","deobfuscated_field_name"
        "AppModel","/data/app/~~ASDFG==/com.example.app-SDASD/base.apk","a.b","AppModel.item"
        "AppModel","base.apk!classes.dex","a.b","AppModel.item"
        "AppSub","/data/app/~~ASDFG==/com.example.app-SDASD/base.apk","a.b","LibClient.token"
        "LibClient","/data/app/~~ASDFG==/com.example.lib-SDASD/module.apk","a.b","LibClient.token"
        "java.lang.Class<AppModel>","/data/app/~~ASDFG==/com.example.app-SDASD/base.apk","a.s","AppModel.defaultModel"
        "java.lang.Class<LibClient>","/data/app/~~ASDFG==/com.example.lib-SDASD/module.apk","a.s","LibClient.instance"
        """))

  # Pre-S style heap graph using objects.reference_field_id and
  # java.lang.Class.superClass. AppSub inherits a.b from com.example.lib's a
  # and must get the lib name while com.example.app's own a.b keeps the app
  # name.
  def test_heap_graph_field_deobfuscation_legacy_inherited(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          packages_list {
            packages {
              name: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            location_names {
              iid: 1
              str: "/data/app/~~ASDFG==/com.example.app-SDASD/base.apk"
            }
            location_names {
              iid: 2
              str: "/data/app/~~ASDFG==/com.example.lib-SDASD/module.apk"
            }
            field_names {
              iid: 1
              str: "java.lang.Class.superClass"
            }
            field_names {
              iid: 2
              str: "java.lang.Object a.b"
            }
            types {
              id: 1
              class_name: "java.lang.Class<a>"
              location_id: 2
            }
            types {
              id: 2
              class_name: "java.lang.Class<AppSub>"
              location_id: 1
            }
            types {
              id: 3
              class_name: "a"
              location_id: 2
            }
            types {
              id: 4
              class_name: "AppSub"
              location_id: 1
            }
            types {
              id: 5
              class_name: "a"
              location_id: 1
            }
            types {
              id: 6
              class_name: "java.lang.Object"
              location_id: 1
            }
            objects {
              id: 1
              type_id: 1
              self_size: 40
            }
            objects {
              id: 2
              type_id: 2
              self_size: 40
              reference_field_id: 1
              reference_object_id: 1
            }
            objects {
              id: 3
              type_id: 4
              self_size: 32
              reference_field_id: 2
              reference_object_id: 5
            }
            objects {
              id: 4
              type_id: 5
              self_size: 32
              reference_field_id: 2
              reference_object_id: 5
            }
            objects {
              id: 5
              type_id: 6
              self_size: 16
            }
            continued: false
            index: 0
          }
        }
        packet {
          deobfuscation_mapping {
            package_name: "com.example.app"
            obfuscated_classes {
              obfuscated_name: "a"
              deobfuscated_name: "AppModel"
              obfuscated_members {
                obfuscated_name: "b"
                deobfuscated_name: "item"
              }
            }
          }
        }
        packet {
          deobfuscation_mapping {
            package_name: "com.example.lib"
            obfuscated_classes {
              obfuscated_name: "a"
              deobfuscated_name: "LibClient"
              obfuscated_members {
                obfuscated_name: "b"
                deobfuscated_name: "token"
              }
            }
          }
        }
        """),
        query="""
        SELECT
          coalesce(c.deobfuscated_name, c.name) AS owner_class,
          r.field_name,
          r.deobfuscated_field_name
        FROM heap_graph_reference r
        JOIN heap_graph_object o ON r.owner_id = o.id
        JOIN heap_graph_class c ON o.type_id = c.id
        WHERE r.field_name = 'a.b'
        ORDER BY 1;
        """,
        out=Csv("""
        "owner_class","field_name","deobfuscated_field_name"
        "AppModel","a.b","AppModel.item"
        "AppSub","a.b","LibClient.token"
        """))

  # Unmatched deobfuscation fields (missing from string pool, absent from
  # heap_graph_reference, or present only in another package) record a global
  # info import log.
  def test_heap_graph_deobfuscation_field_not_found_logs(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          packages_list {
            packages {
              name: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 10
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            location_names {
              iid: 1
              str: "/data/app/~~ASDFG==/com.example.lib-SDASD/module.apk"
            }
            field_names {
              iid: 1
              str: "java.lang.Object a.b"
            }
            types {
              id: 1
              class_name: "a"
              location_id: 1
              reference_field_id: 1
            }
            types {
              id: 2
              class_name: "a.unused"
              location_id: 1
            }
            objects {
              id: 1
              type_id: 1
              self_size: 32
              reference_object_id: 2
            }
            objects {
              id: 2
              type_id: 2
              self_size: 16
            }
            continued: false
            index: 0
          }
        }
        packet {
          deobfuscation_mapping {
            package_name: "com.example.app"
            obfuscated_classes {
              obfuscated_name: "a"
              deobfuscated_name: "AppModel"
              obfuscated_members {
                obfuscated_name: "missing"
                deobfuscated_name: "missingField"
              }
              obfuscated_members {
                obfuscated_name: "unused"
                deobfuscated_name: "unusedField"
              }
              obfuscated_members {
                obfuscated_name: "b"
                deobfuscated_name: "wrongPkgField"
              }
            }
          }
        }
        """),
        query="""
        SELECT
          l.trace_id,
          l.machine_id,
          l.ts,
          l.severity,
          l.name,
          extract_arg(l.arg_set_id, 'field_name') AS field_name,
          extract_arg(l.arg_set_id, 'package_name') AS package_name,
          s.value AS stat_value
        FROM _trace_import_logs AS l
        JOIN stats AS s USING (name)
        WHERE l.name = 'deobfuscation_field_not_found'
        ORDER BY field_name;
        """,
        out=Csv("""
        "trace_id","machine_id","ts","severity","name","field_name","package_name","stat_value"
        "[NULL]","[NULL]","[NULL]","info","deobfuscation_field_not_found","a.b","com.example.app",3
        "[NULL]","[NULL]","[NULL]","info","deobfuscation_field_not_found","a.missing","com.example.app",3
        "[NULL]","[NULL]","[NULL]","info","deobfuscation_field_not_found","a.unused","com.example.app",3
        """))

  # A HeapGraphType with an unknown field_name_id records a global error import
  # log with the graph timestamp, class name, and field id.
  def test_heap_graph_invalid_field_id_log(self):
    return DiffTestBlueprint(
        trace=TextProto(r"""
        packet {
          process_tree {
            processes {
              pid: 2
              ppid: 1
              cmdline: "com.example.app"
              uid: 10001
            }
          }
        }
        packet {
          trusted_packet_sequence_id: 999
          timestamp: 42
          [com.android.art.tracing.ArtHeapGraphTracePacket.heap_graph] {
            pid: 2
            types {
              id: 1
              class_name: "com.example.Broken"
              reference_field_id: 99
            }
            types {
              id: 2
              class_name: "java.lang.Object"
            }
            objects {
              id: 1
              type_id: 1
              self_size: 32
              reference_object_id: 2
            }
            objects {
              id: 2
              type_id: 2
              self_size: 16
            }
            continued: false
            index: 0
          }
        }
        """),
        query="""
        SELECT
          l.trace_id,
          l.machine_id,
          l.ts,
          l.severity,
          l.name,
          extract_arg(l.arg_set_id, 'class_name') AS class_name,
          extract_arg(l.arg_set_id, 'field_id') AS field_id,
          extract_arg(l.arg_set_id, 'upid') IS NOT NULL AS has_upid,
          s.value AS stat_value
        FROM _trace_import_logs AS l
        JOIN stats AS s USING (name)
        WHERE l.name = 'heap_graph_invalid_field_id';
        """,
        out=Csv("""
        "trace_id","machine_id","ts","severity","name","class_name","field_id","has_upid","stat_value"
        "[NULL]","[NULL]",42,"error","heap_graph_invalid_field_id","com.example.Broken",99,1,1
        """))
