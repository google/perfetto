/*
 * Copyright (C) 2018 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_PROTO_TRACE_READER_H_
#define SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_PROTO_TRACE_READER_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/status_or.h"
#include "src/trace_processor/importers/common/chunked_trace_reader.h"
#include "src/trace_processor/importers/common/clock_tracker.h"
#include "src/trace_processor/importers/proto/packet_sequence_state_builder.h"
#include "src/trace_processor/importers/proto/proto_importer_module.h"
#include "src/trace_processor/importers/proto/proto_trace_tokenizer.h"
#include "src/trace_processor/importers/proto/protovm_incremental_tracing.h"
#include "src/trace_processor/importers/proto/selective_trace_packet_decoder.h"
#include "src/trace_processor/storage/trace_storage.h"
#include "src/trace_processor/types/trace_processor_context.h"

namespace protozero {
struct ConstBytes;
}

namespace perfetto {

namespace protos::pbzero {
class TraceConfig_Decoder;
}  // namespace protos::pbzero

namespace trace_processor {

class PacketSequenceState;
class ProtoTraceParserImpl;
class TraceProcessorContext;
class TraceSorter;
class TraceStorage;

// Implementation of ChunkedTraceReader for proto traces. Tokenizes a proto
// trace into packets, handles parsing of any packets which need to be
// handled in trace-order and passes the remainder to TraceSorter to sort
// into timestamp order.
class ProtoTraceReader : public ChunkedTraceReader {
 public:
  // |reader| is the abstract method of getting chunks of size |chunk_size_b|
  // from a trace file with these chunks parsed into |trace|.
  // |is_machine_dispatcher| is true for the top-level reader of a trace, which
  // owns dispatching remote-machine packets to per-machine sub-readers. The
  // sub-readers it forks are created with false: they only parse their own
  // machine's packets and never re-dispatch.
  explicit ProtoTraceReader(TraceProcessorContext*,
                            bool is_machine_dispatcher = true);
  ~ProtoTraceReader() override;

  // ChunkedTraceReader implementation.
  base::Status Parse(TraceBlobView) override;
  base::Status OnPushDataToSorter() override;
  void OnEventsFullyExtracted() override;

  using SyncClockSnapshots = base::FlatHashMap<
      uint32_t,
      std::pair</*host ts*/ uint64_t, /*client ts*/ uint64_t>>;
  static base::FlatHashMap<ClockTracker::ClockId, int64_t /*Offset*/>
  CalculateClockOffsetsForTesting(
      std::vector<SyncClockSnapshots>& sync_clock_snapshots) {
    return CalculateClockOffsets(sync_clock_snapshots);
  }

 private:
  struct SequenceScopedState {
    std::optional<PacketSequenceStateBuilder> sequence_state_builder;
    uint32_t previous_packet_dropped_count = 0;
    uint32_t needs_incremental_state_total = 0;
    uint32_t needs_incremental_state_skipped = 0;
    uint32_t data_loss_read_gap_count = 0;
    uint32_t data_loss_chunk_corrupted_count = 0;
    uint32_t data_loss_orphan_continuation_count = 0;
    uint32_t data_loss_reassembly_gap_count = 0;
    uint32_t data_loss_reassembly_broken_chain_count = 0;
    uint32_t data_loss_overwrite_count = 0;
    uint32_t data_loss_writer_abort_count = 0;
    uint32_t data_loss_smb_full_count = 0;
  };

  // Result of attempting to resolve a packet's timestamp to trace time.
  enum class ClockResolution {
    kResolved,  // Timestamp was successfully converted.
    kDeferred,  // Packet deferred for resolution at EOF.
    kDropped,   // Conversion failed and packet cannot be deferred.
  };

  // Hot-path: converts |timestamp| from |clock_id| to trace time. If the
  // clock is not yet known, defers the packet for resolution at EOF.
  PERFETTO_ALWAYS_INLINE ClockResolution
  ResolveTimestampToTraceTime(ClockTracker::ClockId clock_id,
                              int64_t* timestamp,
                              TraceBlobView* packet);

  using ConstBytes = protozero::ConstBytes;
  base::Status ParsePacket(TraceBlobView);
  // Cold path: expands a compressed_packets / zstd_compressed_packets bundle
  // and parses each packet in it.
  base::Status ParseCompressedPackets(const SelectiveTracePacketDecoder&,
                                      const TraceBlobView& packet);
  // Cold path: on the first remote-machine packet, decides whether to adopt it
  // onto the host context and sets adopted_machine_id_ (machine_id or 0).
  base::Status ResolveAdoptedMachine(uint32_t machine_id);
  // Out-of-line cold path: forks the sub-reader for a remote machine.
  base::StatusOr<std::unique_ptr<ProtoTraceReader>> CreateRemoteMachineReader(
      uint32_t machine_id);
  base::Status TimestampTokenizeAndPushToSorter(TraceBlobView);
  // Variant for callers that already decoded the packet and resolved its
  // sequence state, so neither is redone per packet.
  base::Status TimestampTokenizeAndPushToSorter(
      const SelectiveTracePacketDecoder&,
      TraceBlobView,
      PacketSequenceStateBuilder* state);
  base::Status ParseClockSnapshot(ConstBytes blob, uint32_t seq_id);
  base::Status ParseRemoteClockSync(ConstBytes blob);

  // Returns an error if a perfetto_manifest clock or machine override (both
  // single-machine by construction) pinned this trace, given evidence that it
  // is actually multi-machine (a remote machine_id or a remote_clock_sync).
  base::Status CheckManifestSingleMachine();
  void HandleIncrementalStateCleared(const SelectiveTracePacketDecoder&,
                                     const TraceBlobView& packet);
  void HandleFirstPacketOnSequence(uint32_t packet_sequence_id);
  void HandlePreviousPacketDropped(const SelectiveTracePacketDecoder&,
                                   const TraceBlobView& packet);
  // Breaks down a |previous_packet_dropped| bitmask into per-cause stats
  // (see TracePacket::DataLossReason).
  void RecordDataLossCauses(SequenceScopedState* seq, uint32_t reasons);
  void HandleTraceAttributes(ConstBytes);
  void ParseTracePacketDefaults(const SelectiveTracePacketDecoder&,
                                TraceBlobView trace_packet_defaults);
  void ParseInternedData(const SelectiveTracePacketDecoder&,
                         TraceBlobView interned_data);
  void ParseTraceConfig(ConstBytes);
  void ParseTraceStats(ConstBytes);

  static base::FlatHashMap<ClockTracker::ClockId, int64_t /*Offset*/>
  CalculateClockOffsets(std::vector<SyncClockSnapshots>&);

  PacketSequenceStateBuilder* GetIncrementalState(SequenceScopedState* seq,
                                                  uint32_t sequence_id) {
    auto& builder = seq->sequence_state_builder;
    if (PERFETTO_UNLIKELY(!builder)) {
      builder = PacketSequenceStateBuilder(context_, sequence_id);
    }
    return &*builder;
  }
  PacketSequenceStateBuilder* GetIncrementalStateForPacketSequence(
      uint32_t sequence_id) {
    return GetIncrementalState(sequence_state_.Find(sequence_id), sequence_id);
  }

  TraceProcessorContext* context_;
  ProtoTraceTokenizer tokenizer_;
  ProtoImporterModuleContext module_context_;
  std::unique_ptr<ProtoTraceParserImpl> parser_;
  base::FlatHashMap<uint32_t, std::unique_ptr<ProtoTraceReader>>
      machine_to_proto_readers_;
  const bool is_machine_dispatcher_;
  // Machine adopted onto the host context (relabelled), or nullopt until the
  // first remote-machine packet resolves it; 0 means no adoption.
  std::optional<uint32_t> adopted_machine_id_;
  // Whether the host machine has parsed a packet of its own (blocks adoption).
  bool host_machine_used_ = false;
  ProtoVmIncrementalTracing protovm_;

  // Temporary. Currently trace packets do not have a timestamp, so the
  // timestamp given is latest_timestamp_.
  int64_t latest_timestamp_ = 0;

  base::FlatHashMap<uint32_t, SequenceScopedState> sequence_state_;
  // The sequence ParsePacket last looked up; reset whenever the map changes.
  uint32_t last_seq_id_ = 0;
  SequenceScopedState* last_scoped_state_ = nullptr;
  StringId skipped_packet_key_id_;
  StringId invalid_incremental_state_key_id_;
  StringId packet_sequence_id_key_id_;

  std::vector<TraceBlobView> eof_deferred_packets_;
  bool received_eof_ = false;
  std::vector<uint8_t> trace_config_raw_;
};

}  // namespace trace_processor
}  // namespace perfetto

#endif  // SRC_TRACE_PROCESSOR_IMPORTERS_PROTO_PROTO_TRACE_READER_H_
