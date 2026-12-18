/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef SRC_TRACING_SERVICE_TRACE_BUFFER_V2_H_
#define SRC_TRACING_SERVICE_TRACE_BUFFER_V2_H_

#include <stdint.h>
#include <string.h>

#include <limits>
#include <optional>
#include <vector>

#include "perfetto/base/logging.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/paged_memory.h"
#include "perfetto/ext/base/small_vector.h"
#include "perfetto/ext/base/thread_annotations.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/ext/tracing/core/basic_types.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "perfetto/ext/tracing/core/slice.h"
#include "perfetto/ext/tracing/core/trace_packet.h"
#include "perfetto/ext/tracing/core/trace_stats.h"
#include "perfetto/protozero/field.h"
#include "src/tracing/service/histogram.h"
#include "src/tracing/service/proto_group_rewriter.h"
#include "src/tracing/service/sequence_state_map.h"
#include "src/tracing/service/trace_buffer.h"
#include "src/tracing/service/trace_buffer_protovms.h"

namespace perfetto {

class TracePacket;
class TraceBufferV2;

namespace internal {

// See /docs/design-docs/trace-buffer.md for details about the design and
// implementation details of TraceBuffer.

// +---------------------------------------------------------------------------+
// | TBChunk                                                                   |
// +---------------------------------------------------------------------------+
// TBChunk stores fragments copied into the trace buffer, either from SMB chunks
// by CopyChunkUntrusted() or from the newer SMB v2 by CopyChunkV2Untrusted().
// TBChunk exists only in the TraceBuffer PagedMemory `data_`, never on the
// stack or on the heap. It is followed by the fragments and alignment padding.
// A TBChunk is very similar to a SMB chunk with the following caveats:
// - The sizeof() both is the same (16 bytes). This is very important to keep
//   patches offsets consistent.
// - The SMB chunk maintains a counter of fragments. TBChunk instead does
//   byte-based bookkeeping, as that reduces the complexity of the iterators.
// - The layout of the fields is slightly different, but they both contains
//   ProducerID, WriterID, ChunkID, fragment counts/sizes and flags.
//   The SMB chunk layout is an ABI. The TCHunk layout is not: it is an
//   implementation detail and can be changed.
// - TBChunk maintains a basic checksum for each chunk (only for debug builds).
struct TBChunk {
  static constexpr size_t kMaxSize = std::numeric_limits<uint16_t>::max();
  static uint8_t Checksum(size_t off, size_t size) {
    // Note: the checksum must be 0 for (off=0,size=0). See the comment in
    // ReadNextTracePacket() about the edge case of the buffer completely empty.
    // This is the XOR of the 4 low bytes of |off| and the 2 low bytes of
    // |size|. Folding them into one word first takes fewer instructions,
    // which matters as this runs several times per chunk written.
    uint32_t x = static_cast<uint32_t>(off) ^ static_cast<uint16_t>(size);
    x ^= x >> 16;
    x ^= x >> 8;
    return static_cast<uint8_t>(x);
  }

  explicit TBChunk(size_t off, size_t size_)
      : size(static_cast<uint16_t>(size_)), checksum(Checksum(off, size)) {
    PERFETTO_DCHECK(size_ <= kMaxSize);
  }

  // The ChunkID, as specified by the TraceWriter in the original SMB chunk.
  // Unused for SMB v2 sequences, whose chunks are appended in order.
  ChunkID chunk_id = 0;

  // A combination of producer and writer ID. This forms the primary key to
  // look up the corresponding SequenceState from the SequenceStateMap.
  ProducerAndWriterID pri_wri_id = 0;

  // Size of the chunk, excluding the TBCHunk header itself, and without
  // accounting for any alignment. This doesn't change throughout the lifecycle
  // of a chunk.
  uint16_t size = 0;

  // The size of the valid fragments payload. This is typically == size, with
  // the exception of incomplete chunks committed while scraping.
  // The payload of incomplete chunks can increase (up to the original chunk
  // size). Wheh we scrape we set size = SMB chunk size, and
  // payload_size = all_frag_size.
  uint16_t payload_size = 0;

  // The number of payload bytes unconsumed. This starts at payload_size and
  // shrinks until it reaches 0 as we consume fragments.
  // It is always <= size and <= payload_size.
  // Effectively (payload_size - payload-avail) is the offset of the next
  // unconsumed fragment header (the varint with the size).
  uint16_t payload_avail = 0;

  // SharedMemoryABI chunk flags, with additional bits set by TraceBufferV2:
  // kChunkIncomplete (0x80) for scraped chunks, kChunkLossBefore (0x40) for
  // a gap before an SMB v2 chunk and kChunkWriterAbortAfter (0x20) for a
  // packet the writer dropped at the end of an SMB v1 chunk. These additional
  // bits never come from the producer.
  uint8_t flags = 0;

  // This is used for (D)CHECKS to verify the integrity of the chunk.
  // This is a hash of the offset in the buffer and the size.
  uint8_t checksum = 0;

  // Returns the offset to the next unread fragment in the chunk. Note that this
  // points to the next fragment header (the varint with the size) NOT payload.
  uint16_t unread_payload_off() {
    PERFETTO_DCHECK((payload_avail <= payload_size));
    return payload_size - payload_avail;
  }

  // TODO(primiano): in theory we could align just up to alignof(TBChunk)
  // rather than sizeof(TBChunk), which is 4 rather than 16 bytes. That would
  // reduce internal fragmentation.
  // However, doing so requires some careful thinking as that creates the
  // opportunity for more interesting edge cases, where overwriting a chunk
  // leaves less than sizeof(TBChunk), leaving no space for a padding header
  // after it. See TraceBufferV2Test.Overwrite_SizeDiffLessThanChunkHeader.
  static inline constexpr size_t alignment() { return sizeof(TBChunk); }

  static inline size_t OuterSize(size_t sz) {
    return base::AlignUp(sizeof(TBChunk) + sz, alignment());
  }
  size_t outer_size() { return OuterSize(size); }

  bool is_padding() const { return pri_wri_id == 0; }

  uint8_t* fragments_begin() {
    return reinterpret_cast<uint8_t*>(this) + sizeof(TBChunk);
  }

  uint8_t* fragments_end() { return fragments_begin() + payload_size; }

  bool IsChecksumValid(size_t off) { return Checksum(off, size) == checksum; }
};

// +---------------------------------------------------------------------------+
// | FragIterator                                                              |
// +---------------------------------------------------------------------------+
// A tokenized fragment in the buffer. Holds the fragment size & boundaries.
// This struct is returned by FragIterator when tokenizing the fragments in
// CopyChunkUntrusted() or reading the buffer.
// Frag instances are short lived.
struct Frag {
  // The values are a bitmask: kFragBegin is set when the fragment continues
  // on the next chunk, kFragEnd when it continues from the previous chunk.
  // FragIterator::NextFragmentInChunk() relies on this encoding.
  enum FragType : uint8_t {
    // 1 packet == 1 fragment.
    kFragWholePacket = 0,

    // Fragmentation cases:

    // The last fragment of a chunk, when kLastPacketContinuesOnNextChunk
    kFragBegin = 1,

    // The first fragment of a chunk when kFirstPacketContinuesFromPrevChunk
    kFragEnd = 2,

    // The only fragment of a chunk when both kLastPacketContinuesOnNextChunk &
    // kFirstPacketContinuesFromPrevChunk
    kFragContinue = kFragBegin | kFragEnd,
  };

  // Diagram for the member variables below.
  //  +- `begin`
  //  |
  //  [VarInt header][ Fragment payload ]
  //  (  hdr_size   )(       size       )
  //  (         size_with_header        )

  // Pointes to the fragment payload, immediately after the header.
  const uint8_t* begin = nullptr;
  FragType type = kFragWholePacket;
  uint8_t hdr_size = 0;  // Size of the varint that tells the frag size.
  uint16_t size = 0;     // Size of the payload (the varint value).

  uint16_t size_with_header() const {
    return static_cast<uint16_t>(size + hdr_size);
  }
};

// A simple class that tokenizes fragments in a chunk and allows forward-only
// iteration.
// It deals with untrusted data, detecting malformed / out of bounds scenarios.
// It does not alter the state of the buffer.
// This is used in three places:
// - In CopyChunkUntrusted(): to tokenize the fragments and figure out the
//   "effective" size of the chunk, to get rid of chunk padding.
// - In ChunkSeqReader::ReadNextPacket(): for the main read logic.
// - In ReassembleFragmentedPacket(): for the fragment reassembly logic.
class FragIterator {
 public:
  explicit FragIterator(TBChunk* chunk);
  FragIterator(const uint8_t* begin, size_t size, uint8_t flags);

  // Tokenizes the next fragment and stores it into `frag`. Returns false
  // (leaving `frag` untouched) once the chunk is exhausted or if the fragment
  // is malformed (see chunk_corrupted() and trace_writer_data_drop()).
  bool NextFragmentInChunk(Frag* frag);

  size_t next_frag_off() const {
    return static_cast<size_t>(next_hdr_ - chunk_begin_);
  }
  // Moves to the end of the chunk, without tokenizing the fragments left.
  void SkipToEnd() { next_hdr_ = chunk_end_; }

  bool chunk_corrupted() { return chunk_corrupted_; }
  bool trace_writer_data_drop() { return trace_writer_data_drop_; }

 private:
  FragIterator(const uint8_t* begin,
               size_t size,
               size_t next_frag_off,
               uint8_t flags);

  const uint8_t* chunk_begin_ = nullptr;
  const uint8_t* chunk_end_ = nullptr;
  const uint8_t* next_hdr_ = nullptr;  // Header of the next fragment.

  // Frag::FragType bits to OR into the type of the first (kFragEnd) and last
  // (kFragBegin) fragment of the chunk. Precomputed from the chunk flags.
  uint8_t first_frag_type_ = 0;
  uint8_t last_frag_type_ = 0;
  bool chunk_corrupted_ = false;
  bool trace_writer_data_drop_ = false;
};

// +---------------------------------------------------------------------------+
// | ChunkSeqIterator                                                          |
// +---------------------------------------------------------------------------+
// A simple utility class that iterates over the ordered list of TBChunk for
// a given SequenceState. It merely follows the SequenceState.chunks queue
// and detects gaps.
class ChunkSeqIterator {
 public:
  // Rewinds to the first chunk of the sequence. |validated_chunk| is a chunk
  // of the sequence that the caller got from GetTBChunkAt(). If it is also the
  // first chunk, it is used as is, without validating it again.
  ChunkSeqIterator(TraceBufferV2*, SequenceState*, TBChunk* validated_chunk);
  ChunkSeqIterator() = default;  // Creates an invalid object, for default init.
  ChunkSeqIterator(const ChunkSeqIterator&) = default;  // Allow copy.
  ChunkSeqIterator& operator=(const ChunkSeqIterator&) = default;

  TBChunk* NextChunkInSequence();
  void EraseCurrentChunk();
  TBChunk* chunk() const { return chunk_; }
  bool sequence_gap_detected() const { return sequence_gap_detected_; }
  bool valid() const { return !!seq_ && !!chunk_; }

 private:
  TraceBufferV2* buf_ = nullptr;
  SequenceState* seq_ = nullptr;
  TBChunk* chunk_ = nullptr;
  bool sequence_gap_detected_ = false;
  size_t list_idx_ = 0;  // Offset of the current chunk in seq_.chunks.
};

// +---------------------------------------------------------------------------+
// | ChunkSeqReader                                                            |
// +---------------------------------------------------------------------------+
// Encapsulates most of the readback complexity. It reads and consumes chunks
// in sequence order, as follows:
//
// When constructed, the caller must pass a target TBChunk as argument. This
// is the chunk where we will stop the iteration *.
// At readback time this is the next chunk in the buffer that we want to read.
// At overwrite time this is the chunk that we are about to overwriter.
// In both cases, because of OOO commits, the next chunk in buffer-order might
// not necessarily be the next chunk that should be consumed in FIFO order
// (although in the vast majority cases we expect them to be in order).
// Upon construction, it rewinds all the way back in the `SequenceState.chunks`
// (using `ChunkSeqIterator`) and starts the iteration from there.
// It keeps reading packets until we reach the target TBChunk passed in the
// constructor.
// In some cases (fragmentation) it might read beyon the target chunk. This is
// to reassembly a packet that started in the target chunk and continued later
// on.
// When doing so it just consumes the fragment required for reassembly and
// leaves the other packets in the chunk untouched, to preserve global FIFOness.
class ChunkSeqReader {
 public:
  enum Mode {
    kReadMode,   // For standard readback.
    kEraseMode,  // For read-while-overwriting in DeleteNextChunksFor().
  };

  // The TBChunk must have been obtained via GetTBChunkAt().
  ChunkSeqReader(TraceBufferV2*, TBChunk*, Mode);

  // Reads the next non-empty packet in sequence order, up to end_, into
  // |out_packet| and returns true. Returns false when there are no more
  // packets that can be read (end_ reached, or the sequence is stalled).
  // If |out_packet| is nullptr (nobody wants the packet contents, e.g.
  // overwriting without ProtoVM) it doesn't return after each packet: it keeps
  // consuming all the packets up to end_ in one call and then returns false.
  // In this case it also doesn't tokenize the fragments that follow the first
  // one in each chunk: it consumes them in one go.
  // Use has_consumed_packets() to tell whether any packet was consumed.
  bool ReadNextPacketInSeqOrder(TracePacket* out_packet);

  // True if at least one non-empty packet (whole or successfully reassembled)
  // has been consumed by ReadNextPacketInSeqOrder() since construction. When
  // |out_packet| is nullptr, it is also true if fragments have been consumed
  // without tokenizing them, even if they contained only empty packets.
  bool has_consumed_packets() const { return has_consumed_packets_; }

  TBChunk* end() { return end_; }
  TBChunk* iter() { return iter_; }
  SequenceState* seq() { return seq_; }

 private:
  ChunkSeqReader(const ChunkSeqReader&) = delete;
  ChunkSeqReader& operator=(const ChunkSeqReader&) = delete;
  ChunkSeqReader(ChunkSeqReader&&) = delete;
  ChunkSeqReader& operator=(ChunkSeqReader&&) = delete;

  enum class FragReassemblyResult { kSuccess = 0, kNotEnoughData, kDataLoss };

  // Return type of ReassembleFragmentedPacket(). |reason| is a
  // DataLossReason value, only valid when |result| == kDataLoss.
  struct FragReassemblyOutcome {
    FragReassemblyResult result = FragReassemblyResult::kNotEnoughData;
    uint32_t reason = 0;
  };
  FragReassemblyOutcome ReassembleFragmentedPacket(TracePacket* out_packet,
                                                   Frag initial_frag);
  void ReportReadGapBeforeChunk();
  void ReportChunkLossBefore();
  void ConsumeFragment(TBChunk*, Frag*);
  void ConsumePayload(TBChunk*, uint16_t size);

  TraceBufferV2* const buf_ = nullptr;
  Mode const mode_;

  // This is the chunk passed in the constructor and is our stopping point.
  // It never changes throughout the lifetime of ChunkSeqReader.
  // Note that this is NOT the end of the sequence. This is simply where we
  // want to stop iterating, which might be < seq_.end().
  TBChunk* const end_ = nullptr;

  SequenceState* const seq_ = nullptr;

  ChunkSeqIterator seq_iter_;

  // This is initially reset to the first chunk of the sequence, and advanced
  // until we hit end_. chunk_ and end_ always belong to the same seq_.
  TBChunk* iter_ = nullptr;

  FragIterator frag_iter_;

  bool has_consumed_packets_ = false;
};

}  // namespace internal

// +---------------------------------------------------------------------------+
// | TraceBufferV2                                                             |
// +---------------------------------------------------------------------------+
// TODO(b/559531402): Rename trace_buffer_v1 to trace_buffer_legacy
// (TraceBufferLegacy), and trace_buffer_v2 to trace_buffer_impl
// (TraceBufferImpl). The "v2" here is easy to confuse with tracing v2 (the
// SMB v2 transport), which this buffer also stores.
class TraceBufferV2 : public TraceBuffer {
 public:
  using TBChunk = internal::TBChunk;
  using OverwritePolicy = TraceBuffer::OverwritePolicy;
  using Patch = TraceBuffer::Patch;
  using PacketSequenceProperties = TraceBuffer::PacketSequenceProperties;

  // Can return nullptr if the memory allocation fails.
  static std::unique_ptr<TraceBufferV2> Create(size_t size_in_bytes,
                                               OverwritePolicy = kOverwrite);

  // Copies a Chunk from a producer Shared Memory Buffer into the trace buffer.
  // |src| points to the first packet in the SharedMemoryABI's chunk shared with
  // an untrusted producer. "untrusted" here means: the producer might be
  // malicious and might change |src| concurrently while we read it (internally
  // this method memcpy()-s first the chunk before processing it). None of the
  // arguments should be trusted, unless otherwise stated. We can trust that
  // |src| points to a valid memory area, but not its contents.
  //
  // This method may be called multiple times for the same chunk. In this case,
  // the original chunk's payload will be overridden and its number of fragments
  // and flags adjusted to match |num_fragments| and |chunk_flags|. The service
  // may use this to insert partial chunks (|chunk_complete = false|) before the
  // producer has committed them.
  //
  // If |chunk_complete| is |false|, we will only consider the first
  // |num_fragments - 1| fragments to be complete, since the producer may have
  // not finished writing the latest packet. Reading from a sequence will also
  // not progress past any incomplete chunks until they were rewritten with
  // |chunk_complete = true|, e.g. after a producer's commit.
  void CopyChunkUntrusted(ProducerID producer_id_trusted,
                          const ClientIdentity& client_identity_trusted,
                          WriterID writer_id,
                          ChunkID chunk_id,
                          uint16_t num_fragments,
                          uint8_t chunk_flags,
                          bool chunk_complete,
                          const uint8_t* src,
                          size_t size) override;

  // Applies a batch of |patches| to the given chunk, if the given chunk is
  // still in the buffer. Does nothing if the given ChunkID is gone.
  // Returns true if the chunk has been found and patched, false otherwise.
  // |other_patches_pending| is used to determine whether this is the only
  // batch of patches for the chunk or there is more.
  // If |other_patches_pending| == false, the chunk is marked as ready to be
  // consumed. If true, the state of the chunk is not altered.
  //
  // Note: If the producer is batching commits (see shared_memory_arbiter.h), it
  // will also attempt to do patching locally. Namely, if nested messages are
  // completed while the chunk on which they started is being batched (i.e.
  // before it has been committed to the service), the producer will apply the
  // respective patches to the batched chunk. These patches will not be sent to
  // the service - i.e. only the patches that the producer did not manage to
  // apply before committing the chunk will be applied here.
  bool TryPatchChunkContents(ProducerID,
                             WriterID,
                             ChunkID,
                             const Patch* patches,
                             size_t patches_size,
                             bool other_patches_pending) override;

  // Returns true. Both SMB v1 and SMB v2 writers can use this buffer, but each
  // {ProducerID, WriterID} sequence must use one format throughout its
  // lifetime.
  bool supports_tracing_v2() const override;

  // Stores the batch in one TBChunk. See TraceBuffer::CopyChunkV2Untrusted()
  // for ownership, ordering, continuation flags and loss reporting.
  //
  // Invalid input increments abi_violations. This includes a null fragment
  // array, a nonempty fragment with a null payload, a batch larger than one
  // TBChunk or than the whole buffer, or a writer ID whose sequence already
  // holds SMB v1 chunks.
  //
  // Rejection because a kDiscard buffer is full or the producer has a ProtoVM
  // on this buffer increments chunks_discarded. Once a kDiscard buffer stops
  // accepting writes, it rejects later batches without validating their input.
  bool CopyChunkV2Untrusted(const PacketSequenceProperties& sequence,
                            const protozero::ConstBytes* fragments,
                            size_t num_fragments,
                            bool first_continues_from_prev,
                            bool last_continues_on_next) override;

  // Keeps the gap in the writer's SequenceState until the next stored batch
  // carries it as kChunkLossBefore. If MaybePruneSequences() prunes the state
  // before another batch arrives, the pending gap is forgotten.
  void RecordChunkV2DataLoss(ProducerID, WriterID) override;

  void RecordAbiViolation() override;

  // To read the contents of the buffer the caller needs to:
  //   BeginRead()
  //   while (ReadNextTracePacket(packet_fragments)) { ... }
  // No other calls to any other method should be interleaved between
  // BeginRead() and ReadNextTracePacket().
  // Reads in the TraceBufferV2 are NOT idempotent.
  void BeginRead() override;

  // Returns the next packet in the buffer, if any, and the producer/writer
  // identity supplied when the sequence was created.
  // Returns false if no packets can be read at this point.
  // If a packet was read successfully, |previous_packet_on_sequence_dropped|
  // signals whether any data loss has been detected on the sequence
  // (e.g. because its chunk was overridden due to the ring buffer wrapping or
  // due to an ABI violation), and to |false| otherwise.
  //
  // SMB v2 packets are reassembled and rewritten to length-delimited
  // protobuf. Malformed packets and packets that length-delimited protobuf
  // cannot encode are dropped, with loss reported on the next readable packet
  // in the sequence.
  //
  // This function returns only complete packets. Specifically:
  // When there is at least one complete packet in the buffer, this function
  // returns true and populates the TracePacket argument with the boundaries of
  // each fragment for one packet.
  // TracePacket will have at least one slice when this function returns true.
  // When there are no whole packets eligible to read (e.g. we are still missing
  // fragments) this function returns false.
  // This function guarantees also that packets for a given
  // {ProducerID, WriterID} are read in FIFO order.
  // This function does not guarantee any ordering w.r.t. packets belonging to
  // different WriterID(s). For instance, given the following packets copied
  // into the buffer:
  //   {ProducerID: 1, WriterID: 1}: P1 P2 P3
  //   {ProducerID: 1, WriterID: 2}: P4 P5 P6
  //   {ProducerID: 2, WriterID: 1}: P7 P8 P9
  // The following read sequence is possible:
  //   P1, P4, P7, P2, P3, P5, P8, P9, P6
  // But the following is guaranteed to NOT happen:
  //   P1, P5, P7, P4 (P4 cannot come after P5)
  bool ReadNextTracePacket(
      TracePacket*,
      PacketSequenceProperties* sequence_properties,
      uint32_t* previous_packet_on_sequence_dropped) override;

  // Compacts the buffer by moving live chunks to the front in ring order.
  // It clears the unused tail and retains pages for the old |used_size_| plus
  // 1/|kSpareCapacityDivisor| of it, capped at the buffer size.
  // It advises the OS to release the whole pages after that range.
  // If live chunks are on both sides of the write cursor, it skips compaction.
  //
  // Compaction can invalidate packet slices from earlier reads, so the caller
  // must not use those packets after MaybeCompact().
  //
  // This is a no-op if the buffer is read-only.
  void MaybeCompact() override;

  // Creates a read-only clone of the trace buffer. The read iterators of the
  // new buffer will be reset.
  //
  // Calls to CopyChunkUntrusted(), CopyChunkV2Untrusted(),
  // TryPatchChunkContents(), RecordChunkV2DataLoss() or RecordAbiViolation()
  // on the returned clone will CHECK().
  std::unique_ptr<TraceBuffer> CloneReadOnly() const override;

  TraceBufferProtoVms* protovms() override;

  void set_read_only() override { read_only_ = true; }
  const TraceStats::BufferStats& stats() const override { return stats_; }
  const WriterStats& writer_stats() const override { return writer_stats_; }
  size_t size() const override { return size_; }
  size_t used_size() const override { return used_size_; }
  size_t GetMemoryUsageBytes() const override;
  OverwritePolicy overwrite_policy() const override {
    return overwrite_policy_;
  }
  bool has_data() const override { return has_data_; }
  BufType buf_type() const override { return kV2; }

  void DumpForTesting();

 private:
  using Frag = internal::Frag;
  using SequenceState = internal::SequenceState;
  using SequenceStateMap = internal::SequenceStateMap;
  using ChunkSeqReader = internal::ChunkSeqReader;

  friend class TraceBufferV2Test;
  friend class TraceBufferV3;
  friend class TraceBufferV3Test;
  friend class internal::ChunkSeqReader;
  friend class internal::ChunkSeqIterator;

  explicit TraceBufferV2(OverwritePolicy);
  TraceBufferV2(const TraceBufferV2&) = delete;
  TraceBufferV2& operator=(const TraceBufferV2&) = delete;

  // Not using the implicit copy ctor to avoid unintended copies.
  // This tagged ctor should be used only for Clone().
  struct CloneCtor {};
  TraceBufferV2(CloneCtor, const TraceBufferV2&);

  bool Initialize(size_t size);
  TBChunk* CreateTBChunk(size_t off, size_t payload_size);

  // True if a chunk with |payload_size| bytes would run past the end, or if
  // kOverwrite would replace chunks or padding at |wr_|.
  bool WriteWouldWrapOrOverwrite(size_t payload_size) const;

  // Prepares contiguous storage at wr_. The caller checks that size <= size_.
  // May evict chunks and wrap. Does not prune sequences. If the write reaches
  // the end of a kDiscard buffer, stops accepting writes, counts a discarded
  // chunk and returns false.
  bool MakeSpaceToWrite(size_t size);
  void DeleteNextChunksFor(size_t bytes_to_clear);

  // Makes a reassembled SMB v2 packet length-delimited protobuf. A packet
  // without nested messages keeps its slices into the buffer, as an SMB
  // packet does. Otherwise the packet gets one owned slice. Returns false,
  // leaving the packet unchanged, for:
  // - malformed input, counted in abi_violations.
  // - a packet that length-delimited protobuf cannot encode, counted in
  //   oversized_packets_dropped.
  bool RewriteProtoGroupPacket(TracePacket*);

  void DcheckIsAlignedAndWithinBounds(size_t off) const {
    PERFETTO_DCHECK((off & (alignof(TBChunk) - 1)) == 0);
    PERFETTO_DCHECK(off <= size_ - sizeof(TBChunk));
  }

  // Used for placement new and to update the checksum after moving a chunk.
  TBChunk* GetTBChunkAtUnchecked(size_t off) {
    DcheckIsAlignedAndWithinBounds(off);
    return reinterpret_cast<TBChunk*>(begin() + off);
  }

  // Returns the chunk at |off|, CHECK-ing that it is within bounds and that its
  // checksum is valid. This is on the hot path of every write (several calls
  // per chunk), so the checks are inlined and the crash is out of line.
  PERFETTO_ALWAYS_INLINE TBChunk* GetTBChunkAt(size_t off) {
    TBChunk* tbchunk = GetTBChunkAtUnchecked(off);
    // TODO(primiano): consider turning the checksum check into a DCHECK (and
    // #ifdef-ing away the checksum code) once TBV2 proves to be reliable.
    if (PERFETTO_UNLIKELY(tbchunk->outer_size() > (size_ - off) ||
                          !tbchunk->IsChecksumValid(off))) {
      CrashOnInvalidChunk(off);
    }
    return tbchunk;
  }

  // Reports which of the GetTBChunkAt() checks failed and crashes.
  PERFETTO_NORETURN PERFETTO_NO_INLINE void CrashOnInvalidChunk(size_t off);

  // Can return nullptr for padding chunks (or in case of programming errors).
  SequenceState* GetSeqForChunk(const TBChunk* chunk) {
    return sequence_states_.Find(chunk->pri_wri_id);
  }

  size_t OffsetOf(const TBChunk* chunk) {
    uintptr_t addr = reinterpret_cast<uintptr_t>(chunk);
    uintptr_t buf_start = reinterpret_cast<uintptr_t>(begin());
    PERFETTO_DCHECK(addr >= buf_start && buf_start <= addr + size_);
    return static_cast<size_t>(addr - buf_start);
  }

  // Enters discard mode, so all later writes are rejected and counted.
  // Retained chunks remain readable and can still receive patches.
  void StopAcceptingWrites();

  void MaybePruneSequences();

  uint8_t* begin() const { return reinterpret_cast<uint8_t*>(data_.Get()); }
  uint8_t* end() const { return begin() + size_; }
  size_t size_to_end() const { return size_ - wr_; }

  base::PagedMemory data_;
  size_t size_ = 0;  // Size in bytes of |data_|.

  // High watermark of the written bytes (<= |size_|).
  // Writes increase it until the write cursor wraps around, and MaybeCompact()
  // sets it to the total size of the remaining chunks.
  // Reads and overwrites stop here, and [used_size_, size_) is zero-filled.
  size_t used_size_ = 0;

  // Where the last madvise in MaybeCompact() began.
  // The whole pages from here to |size_| are released or were never written.
  // Writes after that can go past it. If they do, the next MaybeCompact() first
  // raises it to |used_size_|, to cover the pages they touched.
  // MaybeCompact() then uses it to skip a madvise that would release nothing.
  size_t prev_madvise_begin_ = 0;

  // Set when the first chunk is written, and never cleared.
  // Unlike |used_size_|, this stays set when compaction empties the buffer.
  // As in TraceBufferV1, clear_before_clone uses it to skip unused buffers.
  bool has_data_ = false;

  size_t wr_ = 0;  // Write cursor (offset since start()).
  size_t rd_ = 0;  // Read cursor. Reset to wr_ on every BeginRead().
  std::optional<ChunkSeqReader> chunk_seq_reader_;

  // Statistics about buffer usage.
  TraceStats::BufferStats stats_;

  // Statistics about TraceWriters.
  WriterStats writer_stats_;

  OverwritePolicy overwrite_policy_ = kOverwrite;

  // Note: we need stable pointers for SequenceState, as they get cached in
  // ChunkSeqReader.
  SequenceStateMap sequence_states_;

  // A generation counter incremented every time BeginRead() is called.
  uint64_t read_generation_ = 0;

  // This buffer is a read-only snapshot obtained via Clone(). If this is true,
  // appending chunks, patching or recording loss will CHECK().
  bool read_only_ = false;

  // Only used when |overwrite_policy_ == kDiscard|. This is set the first time
  // a write fails because it would overwrite unread chunks, or by
  // StopAcceptingWrites().
  bool discard_writes_ = false;

  // When true disable some DCHECKs that have been put in place to detect
  // bugs in the producers. This is for tests that feed malicious inputs and
  // hence mimic a buggy producer.
  bool suppress_client_dchecks_for_testing_ = false;

  // ProtoVMs used to process overwritten packets (go/perfetto-proto-vm)
  TraceBufferProtoVms protovms_;

  // Used to collect slices of the overwritten packet. Note that this is a
  // member variable (instead of local) so that the memory (internal
  // std::vector<Slice>) is re-used across overwritten packets, thus involving
  // allocations only when the vector needs to be expanded (in practice only a
  // few times during the initial iterations).
  TracePacket overwritten_packet_;

  // Rewrites SMB v2 packets at readback.
  tracing_v2::ProtoGroupRewriter rewriter_;
};

}  // namespace perfetto

#endif  // SRC_TRACING_SERVICE_TRACE_BUFFER_V2_H_
