--
-- Copyright 2026 The Android Open Source Project
--
-- Licensed under the Apache License, Version 2.0 (the "License");
-- you may not use this file except in compliance with the License.
-- You may obtain a copy of the License at
--
--     https://www.apache.org/licenses/LICENSE-2.0
--
-- Unless required by applicable law or agreed to in writing, software
-- distributed under the License is distributed on an "AS IS" BASIS,
-- WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
-- See the License for the specific language governing permissions and
-- limitations under the License.

-- Reusable GPU execution graphs (e.g. CUDA/HIP graphs, SYCL command graphs,
-- D3D12 work graphs, or compiled accelerator DAGs), populated from
-- InternedGpuGraph.
CREATE PERFETTO VIEW gpu_graph(
  -- Unique id of this GPU execution graph.
  id ID,
  -- Optional name of the GPU execution graph.
  name STRING,
  -- Typed graph attributes from InternedGpuGraph.args.
  arg_set_id ARGSETID
)
AS
SELECT id, name, arg_set_id FROM __intrinsic_gpu_graph;

-- Static nodes belonging to a GPU execution graph, populated from
-- InternedGpuGraphNode. Includes both nodes executed as GpuRenderStageEvent
-- slices (joined via gpu_slice.graph_node_id) and non-GPU structural nodes
-- (such as barriers, event syncs, or host callbacks).
CREATE PERFETTO VIEW gpu_graph_node(
  -- Unique id of this graph node.
  id ID,
  -- The GPU execution graph this node belongs to.
  graph_id JOINID(gpu_graph.id),
  -- Optional label for the node.
  name STRING,
  -- Optional nested child graph invoked by this node.
  subgraph_id JOINID(gpu_graph.id),
  -- Typed node attributes from InternedGpuGraphNode.args.
  arg_set_id ARGSETID
)
AS
SELECT id, graph_id, name, subgraph_id, arg_set_id
FROM __intrinsic_gpu_graph_node;

-- Directed DAG dependency edges between GPU execution graph nodes, populated
-- from InternedGpuGraphNode.dependency_edges. Uses source_node_id and
-- dest_node_id so it can be passed directly to graphs.search macros.
CREATE PERFETTO VIEW gpu_graph_edge(
  -- Unique id of this dependency edge.
  id ID,
  -- Predecessor node that must execute before dest_node_id.
  source_node_id JOINID(gpu_graph_node.id),
  -- Dependent successor node.
  dest_node_id JOINID(gpu_graph_node.id),
  -- Optional typed edge attributes from DependencyEdge.args.
  arg_set_id ARGSETID
)
AS
SELECT id, source_node_id, dest_node_id, arg_set_id
FROM __intrinsic_gpu_graph_edge;
