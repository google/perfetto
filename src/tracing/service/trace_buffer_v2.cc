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

#include "src/tracing/service/trace_buffer_v2.h"

#include <algorithm>
#include <memory>
#include <type_traits>

#include "perfetto/base/endian.h"
#include "perfetto/base/logging.h"
#include "perfetto/ext/base/string_utils.h"
#include "perfetto/ext/base/utils.h"
#include "perfetto/ext/tracing/core/basic_types.h"
#include "perfetto/ext/tracing/core/client_identity.h"
#include "perfetto/ext/tracing/core/shared_memory_abi.h"
#include "perfetto/ext/tracing/core/tracing_service.h"
#include "perfetto/protozero/proto_utils.h"

#include "protos/perfetto/trace/trace_packet.pbzero.h"

// Set manually when debugging test failures.
// TRACE_BUFFER_V2_DLOG is too verbose, even for debug builds.
#define TRACE_BUFFER_V2_VERBOSE_LOGGING() 0

#define TRACE_BUFFER_V2_DLOG(...)                    \
  do {                                               \
    if constexpr (TRACE_BUFFER_V2_VERBOSE_LOGGING()) \
      PERFETTO_DLOG(__VA_ARGS__);                    \
  } while (0)

using protozero::proto_utils::ParseVarInt;
namespace proto_utils = ::protozero::proto_utils;

namespace perfetto {

using DataLossReason = protos::pbzero::TracePacket_DataLossReason;

namespace {

// The names below need some mangling because v1/v2.cc collide in the
// amalgamated builds.
constexpr uint8_t kFirstPacketContFromPrevChunk =
    SharedMemoryABI::ChunkHeader::kFirstPacketContinuesFromPrevChunk;
constexpr uint8_t kLastPacketContOnNextChunk =
    SharedMemoryABI::ChunkHeader::kLastPacketContinuesOnNextChunk;
constexpr uint8_t kChunkNeedsPatch =
    SharedMemoryABI::ChunkHeader::kChunkNeedsPatching;

// The only thing that causes incomplete-ness is SMB scraping, when calling
// CopyChunkUntrusted(...chunk_complete=false). This has nothing to do with
// patching.
constexpr uint8_t kChunkIncomplete = 0x80;

// Mask out the flags that don't come from the ABI like kChunkIncomplete.
constexpr uint8_t kFlagsMask = SharedMemoryABI::ChunkHeader::kFlagsMask;

// SMB v2 sequences have no ChunkID. A gap is recorded on the first chunk
// appended after the loss, so earlier packets do not inherit the loss marker.
constexpr uint8_t kChunkLossBefore = 0x40;
static_assert((kChunkLossBefore & (kFlagsMask | kChunkIncomplete)) == 0);

// This SMB v1 chunk ends with a packet the writer aborted. The loss is
// reported after the chunk's packets, so they do not inherit the loss marker.
constexpr uint8_t kChunkWriterAbortAfter = 0x20;
static_assert((kChunkWriterAbortAfter &
               (kFlagsMask | kChunkIncomplete | kChunkLossBefore)) == 0);

// Eviction must walk this chunk with ChunkSeqReader(kEraseMode) because
// [unread_payload_off(), payload_size) may hold empty or invalid fragments.
// Set when:
// - ComputeChunkPayloadSize() or CopyChunkV2Untrusted() saw a 0-byte fragment.
// - TryPatchChunkContents() wrote into the chunk's payload.
// - CopyChunkUntrusted() wrote a chunk with unread_payload_off() > 0
//   (recommit, re-admission or relocation), since ComputeChunkPayloadSize()
//   only validates fragment boundaries from offset 0.
constexpr uint8_t kChunkSlowEvict = 0x10;
static_assert((kChunkSlowEvict & (kFlagsMask | kChunkIncomplete |
                                  kChunkLossBefore | kChunkWriterAbortAfter)) ==
              0);

// Chunks with any of these flags take EvictChunksWithReader() instead of
// direct O(1) eviction.
constexpr uint8_t kChunkSlowEvictMask = kFirstPacketContFromPrevChunk |
                                        kLastPacketContOnNextChunk |
                                        kChunkSlowEvict;

// Compares two ChunkID(s) in a wrapping 32-bit ID space.
// Returns:
//   -1 if a comes before b in modular (wrapping) order.
//    0 if a == b
//   +1 if a comes after b in modular order.
//
// The key idea is that the order between two distinct IDs is determined by
// whether the distance from a to b is less than 2^31 (half the range).
// Many other TCP/IP stacks do the same, e.g.
// https://github.com/openbsd/src/blob/master/sys/netinet/tcp_seq.h#L43
int ChunkIdCompare(ChunkID a, ChunkID b) {
  if (a == b)
    return 0;
  return (static_cast<int32_t>(a - b) < 0) ? -1 : 1;
}

// Controls how much spare capacity compaction retains so later writes can
// reuse pages and avoid page faults.
constexpr size_t kSpareCapacityDivisor = 4;

void ReportReadGapBeforeChunk(internal::SequenceState* seq,
                              internal::TBChunk* chunk) {
  // Skip the gap check in three cases.
  // 1) SMB v2 chunks have no ChunkID and use kChunkLossBefore instead.
  // 2) We already consumed payload from this chunk, so a new reader must not
  //    report the same gap again.
  // 3) There is no last_chunk_consumed, so we have no previous ChunkID to
  //    compare with chunk->chunk_id.
  if (seq->is_smb_v2 || chunk->unread_payload_off() != 0 ||
      !seq->last_chunk_consumed.has_value()) {
    return;
  }

  const auto& last = *seq->last_chunk_consumed;
  // If an incomplete chunk was evicted, CopyChunkUntrusted() accepts it again
  // when it has more payload. It keeps the same chunk_id, so we must not
  // report a gap here.
  bool readmit = last.was_incomplete && chunk->chunk_id == last.chunk_id;
  if (PERFETTO_UNLIKELY(!readmit && chunk->chunk_id != last.chunk_id + 1)) {
    seq->AddDataLoss(DataLossReason::DATA_LOSS_READ_GAP);
  }
}

struct ChunkPayloadScan {
  size_t payload_size = 0;
  bool trace_writer_data_drop = false;
  bool abi_violation = false;
  bool has_empty_fragment = false;
};

// Scans the first |num_fragments| fragment headers in [src, src + src_size)
// and returns their total size in bytes, including headers.
// Stops early on kPacketSizeDropPacket or on a truncated, malformed or
// out-of-bounds fragment.
ChunkPayloadScan ComputeChunkPayloadSize(const uint8_t* src,
                                         size_t src_size,
                                         uint16_t num_fragments) {
  ChunkPayloadScan result;
  const uint8_t* p = src;
  // Cap the scan end below kPacketSizeDropPacket so that a writer-abort size
  // always trips the remaining-bytes check below without a second branch on
  // the hot path.
  const uint8_t* const end =
      src + std::min(src_size, SharedMemoryABI::kPacketSizeDropPacket - 1);

  for (uint16_t frag_idx = 0; frag_idx < num_fragments; ++frag_idx) {
    uint64_t frag_size = 0;
    const uint8_t* frag_begin = nullptr;
    if (PERFETTO_LIKELY(static_cast<size_t>(end - p) >= 4)) {
      const uint32_t word = base::LoadLE<uint32_t>(p);
      if (PERFETTO_LIKELY((word & 0xFFFF8080u) == 0x00808080u)) {
        // 4-byte redundant varint for sizes < 16 KiB written by
        // TraceWriterImpl. Keep the decode in integer registers to avoid SIMD
        // domain crossing, and let larger 4-byte varints fall back below.
        frag_size = (word & 0x7Fu) | ((word & 0x7F00u) >> 1);
        frag_begin = p + 4;
      } else if ((word & 0x80u) == 0) {
        // 1-byte canonical varint.
        frag_size = word & 0x7Fu;
        frag_begin = p + 1;
      } else if ((word & 0x8080u) == 0x0080u) {
        // 2-byte varint.
        frag_size = (word & 0x7Fu) | ((word & 0x7F00u) >> 1);
        frag_begin = p + 2;
      }
    }
    if (PERFETTO_UNLIKELY(!frag_begin)) {
      frag_begin = ParseVarInt(p, end, &frag_size);
      if (PERFETTO_UNLIKELY(frag_begin == p)) {
        result.abi_violation = true;
        break;
      }
    }

    if (PERFETTO_UNLIKELY(frag_size > static_cast<size_t>(end - frag_begin))) {
      if (frag_size == SharedMemoryABI::kPacketSizeDropPacket) {
        result.trace_writer_data_drop = true;
      } else {
        result.abi_violation = true;
      }
      break;
    }
    if (PERFETTO_UNLIKELY(frag_size == 0)) {
      result.has_empty_fragment = true;
    }

    TRACE_BUFFER_V2_DLOG("  Frag %u: %p - %p", frag_idx,
                         static_cast<const void*>(frag_begin),
                         static_cast<const void*>(frag_begin + frag_size));
    p = frag_begin + frag_size;
  }
  result.payload_size = static_cast<size_t>(p - src);
  return result;
}

}  // namespace.

namespace internal {

// +---------------------------------------------------------------------------+
// | FragIterator                                                              |
// +---------------------------------------------------------------------------+

std::optional<Frag> FragIterator::NextFragmentInChunk() {
  // This function must always visit all the fragments without ever returning
  // early. If some early return is needed, it must be done by the caller.
  PERFETTO_DCHECK(next_frag_off_ <= chunk_size_);
  const uint8_t* chunk_end = chunk_begin_ + chunk_size_;
  const uint8_t* hdr_begin = chunk_begin_ + next_frag_off_;
  if (hdr_begin >= chunk_end)
    return std::nullopt;

  bool is_first_frag = next_frag_off_ == 0;
  uint64_t frag_size_u64 = 0;

  // The structure of a fragment is the following:
  // [ varint header ] [ payload                       ]
  // frag_begin:  points at the beginning of the payload.
  // hdr_size     is the size in bytes of the varint header (1 or more bytes).
  // frag_size    is the size of the payload, without counting the header.
  uint8_t* frag_begin =
      const_cast<uint8_t*>(ParseVarInt(hdr_begin, chunk_end, &frag_size_u64));
  uint8_t hdr_size =  // The fragment header is just a varint stating its size.
      static_cast<uint8_t>(reinterpret_cast<uintptr_t>(frag_begin) -
                           reinterpret_cast<uintptr_t>(hdr_begin));

  // If the varint header is too long (e.g. ff ff .. ff), ParseVarInt will bail
  // will out after 10 bytes.
  if (PERFETTO_UNLIKELY(hdr_size == 0)) {
    chunk_corrupted_ = true;
    return std::nullopt;
  }

  // We don't need to do anything special about padding chunks, because their
  // payload_avail is always 0. We naturally return nullopt on the check below.
  if (frag_size_u64 > reinterpret_cast<uintptr_t>(chunk_end) -
                          reinterpret_cast<uintptr_t>(frag_begin)) {
    chunk_corrupted_ = true;
    return std::nullopt;
  }

  uint16_t frag_size = static_cast<uint16_t>(frag_size_u64);
  next_frag_off_ += hdr_size + frag_size;  // Was: next_frag_off_ += frag_size;
  bool is_last_frag = next_frag_off_ >= chunk_size_;
  bool first_frag_continues = chunk_flags_ & kFirstPacketContFromPrevChunk;
  bool last_frag_continues = chunk_flags_ & kLastPacketContOnNextChunk;

  Frag::FragType frag_type = Frag::kFragWholePacket;
  if (is_last_frag && last_frag_continues) {
    if (is_first_frag && first_frag_continues) {
      frag_type = Frag::kFragContinue;
    } else {
      frag_type = Frag::kFragBegin;
    }
  } else if (is_first_frag && first_frag_continues) {
    frag_type = Frag::kFragEnd;
  } else {
    frag_type = Frag::kFragWholePacket;
  }
  return Frag(frag_begin, frag_type, hdr_size, frag_size);
}

// +---------------------------------------------------------------------------+
// | ChunkSeqIterator                                                          |
// +---------------------------------------------------------------------------+

ChunkSeqIterator::ChunkSeqIterator(TraceBufferV2* buf, SequenceState* seq)
    : buf_(buf), seq_(seq) {
  auto& chunk_list = seq_->chunks;
  PERFETTO_CHECK(!chunk_list.empty());
  size_t first_off = *chunk_list.begin();
  TBChunk* first_chunk_of_seq = buf->GetTBChunkAt(first_off);
  PERFETTO_DCHECK(!first_chunk_of_seq->is_padding());
  chunk_ = first_chunk_of_seq;
}

TBChunk* ChunkSeqIterator::NextChunkInSequence() {
  PERFETTO_DCHECK(seq_);
  auto& chunk_list = seq_->chunks;

  // Either the current chunk has been deleted (is_padding()), or if it exist it
  // must be consistent with the internal tracking in list_idx_.
  PERFETTO_DCHECK(chunk_->is_padding() ||
                  chunk_list.at(list_idx_) == buf_->OffsetOf(chunk_));

  size_t next_list_idx = list_idx_ + 1;
  if (next_list_idx >= chunk_list.size()) {
    // There is no "next chunk" the chunk list for this sequence.
    // NOTE: this has nothing to do with the "ChunkID is not consecutive" check
    // which is performed below. This is a more basic failure mode where we just
    // don't have any chunks at all, whether they are consecutive or not.
    return nullptr;
  }

  // At this point we need to work out if the sequence of ChunkID(s) is
  // contiguous or we have gaps. There are two scenarios here:
  // 1) We are iterating and consuming as part of ReadNextTracePacket(). When
  //    we do this, each iteration erases the last chunk before moving onto the
  //    next one. We can't use the SequenceState.chunks because the upcoming
  //    chunk will always be the "first" in this case. However, we can look at
  //    last_chunk_consumed.
  // 2) We are iterating read-only as part of ReassembleFragmentedPacket(). In
  //    this case we are not consuming any chunk, and we can use the combination
  //    of SequenceState.chunks[SequenceState.next_seq_idx].
  std::optional<ChunkID> last_chunk_id;
  if (chunk_->is_padding()) {
    if (seq_->last_chunk_consumed.has_value())
      last_chunk_id = seq_->last_chunk_consumed->chunk_id;  // Case 1.
  } else {
    last_chunk_id = chunk_->chunk_id;  // Case 2
  }

  size_t next_chunk_off = chunk_list.at(next_list_idx);      // O(1)
  TBChunk* next_chunk = buf_->GetTBChunkAt(next_chunk_off);  // O(1)

  // ReassembleFragmentedPacket() uses this flag to detect missing fragments.
  // Update it for each pair of chunks so an earlier gap doesn't affect the
  // packet we are reading.
  sequence_gap_detected_ = !seq_->is_smb_v2 && last_chunk_id.has_value() &&
                           next_chunk->chunk_id != *last_chunk_id + 1;

  chunk_ = next_chunk;
  list_idx_ = next_list_idx;
  return next_chunk;
}

void ChunkSeqIterator::EraseCurrentChunk() {
  // At the time of writing we only support erasing the first chunk of the
  // sequence. Erasing from the middle is possible but requires more efforts
  // to keep in sync the SequenceState.chunks with our list_idx_.
  PERFETTO_CHECK(list_idx_ == 0 &&
                 *seq_->chunks.begin() == buf_->OffsetOf(chunk_));
  buf_->EraseFrontChunk(seq_);

  // list_idx_ points to the current index, but we just deleted it.
  // Point it to -1, so the next time that is incremented it goes back to the
  // 0th element, which is the one after the one being deleted.
  list_idx_ = static_cast<size_t>(-1);
}

// +---------------------------------------------------------------------------+
// | ChunkSeqReader                                                            |
// +---------------------------------------------------------------------------+

ChunkSeqReader::ChunkSeqReader(TraceBufferV2* buf,
                               TBChunk* end_chunk,
                               Mode mode)
    : buf_(buf),
      mode_(mode),
      end_(end_chunk),
      seq_(buf_->GetSeqForChunk(end_chunk)),
      seq_iter_(buf, seq_),
      iter_(seq_iter_.chunk()),  // Points to the first chunk of the sequence.
      frag_iter_(iter_) {
  PERFETTO_DCHECK(!iter_->is_padding());
  TRACE_BUFFER_V2_DLOG("ChunkSeqReader() last_id=%u iter_=%u end_=%u",
                       seq_->last_chunk_consumed.has_value()
                           ? seq_->last_chunk_consumed->chunk_id
                           : 0,
                       iter_->chunk_id, end_->chunk_id);

  ReportReadGapBeforeChunk(seq_, iter_);
}

bool ChunkSeqReader::ReadNextPacketInSeqOrder(TracePacket* out_packet) {
  PERFETTO_DCHECK(!iter_->is_padding());
  PERFETTO_DCHECK(frag_iter_.next_frag_off() >= iter_->unread_payload_off());
  PERFETTO_DCHECK(frag_iter_.next_frag_off() <= iter_->payload_size);

  // skip_in_generation is set when we detect a situation that requires
  // "stalling" (i.e. skipping) the sequence: a fragment with no further data;
  // a kNeedsPatching chunk; a kChunkIncomplete.
  if (seq_->skip_in_generation == buf_->read_generation_ && mode_ == kReadMode)
    return false;

  // It is very important that this loop terminates only after having visited
  // all the fragments of all the chunks in the sequence up to `end_` (which is
  // the chunk passed initially to the ChunkSeqReader's ctor).
  // This is because this class is used both while doing readbacks and,
  // importantly, in EvictChunksWithReader() when overwriting.
  for (;;) {
    // Report an SMB v2 gap when we reach the chunk after it. Clear the
    // flag so later packets in this chunk do not report the same gap again.
    if (PERFETTO_UNLIKELY(iter_->flags & kChunkLossBefore)) {
      seq_->AddDataLoss(DataLossReason::DATA_LOSS_READ_GAP);
      iter_->flags &= static_cast<uint8_t>(~kChunkLossBefore);
    }
    std::optional<Frag> maybe_frag = frag_iter_.NextFragmentInChunk();
    if (!maybe_frag.has_value()) {
      // Once we exhaust all fragments, move to the next chunk in the sequence.
      bool end_reached = iter_ == end_;

      if (frag_iter_.chunk_corrupted()) {
        seq_->AddDataLoss(DataLossReason::DATA_LOSS_CHUNK_CORRUPTED);
      }

      // If a chunk is incomplete, this is the point where we stop processing
      // the sequence (unless it is a deletion, in which case, complete or not,
      // we have to go over it anyways because we need space for a new chunk).
      if ((iter_->flags & kChunkIncomplete) && mode_ == kReadMode) {
        // If the chunk is incomplete, we don't want to read past it.
        seq_->skip_in_generation = buf_->read_generation_;
        end_reached = true;
      } else {
        // Report a writer abort once the chunk's packets are read, so the next
        // packet in the sequence gets it.
        if (PERFETTO_UNLIKELY(iter_->flags & kChunkWriterAbortAfter)) {
          seq_->AddDataLoss(DataLossReason::DATA_LOSS_WRITER_ABORT);
        }
        // We read all the fragments for the current chunk. Erase it.
        seq_iter_.EraseCurrentChunk();
      }
      if (end_reached)
        return false;  // We reached our target chunk (or an incomplete chunk).
      TBChunk* next_chunk = seq_iter_.NextChunkInSequence();
      if (!next_chunk)
        return false;  // There are no more chunks in the sequence.
      iter_ = next_chunk;
      frag_iter_ = FragIterator(next_chunk);
      ReportReadGapBeforeChunk(seq_, iter_);
      continue;
    }

    Frag& frag = *maybe_frag;
    switch (frag.type) {
      case Frag::kFragWholePacket:
        ConsumeFragment(iter_, &frag);
        // It's questionable whether we should propagate out empty packets. Here
        // we match the behavior of the legacy TraceBufferV1. Some clients might
        // be relying on the fact that empty packets don't bloat the final trace
        // file size.
        if (frag.size == 0) {
          break;  // Breaks the switch(), continues the loop.
        }
        if (out_packet)
          out_packet->AddSlice(frag.begin, frag.size);
        TRACE_BUFFER_V2_DLOG(
            "  ReadNextPacketInSeqOrder -> true (whole packet)");
        return true;

      case Frag::kFragContinue:
      case Frag::kFragEnd:
        // We should never hit these cases while iterating in this loop.
        // In nominal conditions we should only see kFragBegin, and then we
        // should iterate over the Continue/End in ReassembleFragmentedPacket(),
        // which performs the lookahead. If we hit this code path, either a
        // producer emitted a chunk sequence like [kWholePacket],[kFragEnd]
        // or, more realistically, we had a data loss and missed the chunk with
        // the kFragBegin.
        seq_->AddDataLoss(DataLossReason::DATA_LOSS_ORPHAN_CONTINUATION);
        ConsumeFragment(iter_, &frag);
        break;  // Break the switch, continue the loop.

      case Frag::kFragBegin:
        auto reassembly = ReassembleFragmentedPacket(out_packet, &frag);
        if (reassembly.result == FragReassemblyResult::kSuccess) {
          buf_->stats_.set_readaheads_succeeded(
              buf_->stats_.readaheads_succeeded() + 1);

          // We found and consumed all the fragments for the packet.
          // On the next ReadNextTracePacket() call, NextFragmentInChunk() will
          // return nullopt (because, modulo client bugs, the kFragBegin here
          // is the last fragment of the chunk). That code branch above will
          // erase the chunk and continue with the next chunk (either in buffer
          // or sequence order).
          TRACE_BUFFER_V2_DLOG(
              "  ReadNextPacketInSeqOrder -> true (reassembly)");
          return true;
        }

        // Reassembly failed: kNotEnoughData or kDataLoss.

        buf_->stats_.set_readaheads_failed(buf_->stats_.readaheads_failed() +
                                           1);

        if (reassembly.result == FragReassemblyResult::kNotEnoughData &&
            mode_ == kReadMode) {
          // If we got no more chunks, there is no point insisting with this
          // chunk, give up and let the caller try other chunks in buffer order.
          // Note that if we get this, it does NOT mean there are no other
          // chunks next in the sequence. We might have hit a "needs patching"
          // chunk.
          seq_->skip_in_generation = buf_->read_generation_;
          return false;
          // If mode_ == kEraseMode, we want to continue the loop and let the
          // prologue of the loop EraseCurrentChunk().
        }

        // If we get here either we have a kDataLoss, or
        // kNotEnoughData && mode_ == kEraseMode.
        // In either case we want to continue the loop and let the prologue of
        // the next loop iteration do EraseCurrentChunk().
        PERFETTO_DCHECK(
            reassembly.result == FragReassemblyResult::kDataLoss ||
            (reassembly.result == FragReassemblyResult::kNotEnoughData &&
             mode_ == kEraseMode));

        // If we detect a data loss, ReassembleFragmentedPacket() consumes all
        // fragments up until the discontinuity point, so they don't trigger
        // further error stats when we iterate over them again.
        // The break below will continue with the next chunk in sequence, if
        // any. Keep this case in mind here:
        // - We start the read cycle
        // - On the first chunk we find there are prior in-sequence chunks,
        //   so we rewind (we go back on the sequence's chunk list).
        // - Then we find that, in this sequence, there is a "broken" packet.
        // We should keep going on the same sequence and mark the data loss.
        if (reassembly.result == FragReassemblyResult::kDataLoss) {
          seq_->AddDataLoss(reassembly.reason);
        } else {
          // kNotEnoughData + kEraseMode: begin fragment evicted by ring-buffer
          // wrap while its continuation chunks were missing or unpatched.
          seq_->AddDataLoss(DataLossReason::DATA_LOSS_OVERWRITE);
        }
        break;  // case kFragBegin
    }  // switch(frag.type)
  }  // for(;;)
}

void ChunkSeqReader::ConsumeFragment(TBChunk* chunk, Frag* frag) {
  // We must consume fragments in order (and no more than once).
  uintptr_t payload_addr = reinterpret_cast<uintptr_t>(frag->begin);
  uintptr_t chunk_addr = reinterpret_cast<uintptr_t>(chunk->fragments_begin());
  PERFETTO_DCHECK(payload_addr > chunk_addr);
  uintptr_t payload_off = payload_addr - chunk_addr;
  PERFETTO_DCHECK(payload_off == chunk->unread_payload_off() + frag->hdr_size);

  PERFETTO_DCHECK(chunk->payload_avail >= frag->size_with_header());
  chunk->payload_avail -= frag->size_with_header();

  if (chunk->payload_avail == 0) {
    TRACE_BUFFER_V2_DLOG("  Fully consumed chunk @ %zu", buf_->OffsetOf(chunk));
    auto& stats = buf_->stats_;
    if (mode_ == kReadMode) {
      stats.set_chunks_read(stats.chunks_read() + 1);
      stats.set_bytes_read(stats.bytes_read() + chunk->outer_size());
    } else if (mode_ == kEraseMode) {
      stats.set_chunks_overwritten(stats.chunks_overwritten() + 1);
      stats.set_bytes_overwritten(stats.bytes_overwritten() +
                                  chunk->outer_size());
    }
  }
}

// Tries to reassemble the packet following the chunks in sequence order (by
// cloning the ChunkSeqIterator). If there is a data loss, it consumes anyways
// the fragments. If there isn't enough data, leaves the fragments untouched.
ChunkSeqReader::FragReassemblyOutcome
ChunkSeqReader::ReassembleFragmentedPacket(TracePacket* out_packet,
                                           Frag* initial_frag) {
  PERFETTO_DCHECK(initial_frag->type == Frag::kFragBegin);
  TBChunk* initial_chunk = seq_iter_.chunk();

  struct FragAndChunk {
    FragAndChunk(Frag f, TBChunk* c) : frag(std::move(f)), chunk(c) {}
    Frag frag;
    TBChunk* chunk;
  };
  base::SmallVector<FragAndChunk, 8> frags;
  frags.emplace_back(*initial_frag, initial_chunk);
  ChunkSeqIterator chunk_iter = seq_iter_;  // Make copy.

  // Iterate over chunks using the linked list, unless the chunk needs patching
  // in which case we skip down leaving the default outcome (kNotEnoughData).
  FragReassemblyOutcome outcome;
  const bool chunk_needs_patching = initial_chunk->flags & kChunkNeedsPatch;
  while (!chunk_needs_patching) {
    PERFETTO_DCHECK((chunk_iter.valid()));
    TBChunk* next_chunk = chunk_iter.NextChunkInSequence();
    if (!next_chunk || next_chunk->flags & kChunkNeedsPatch) {
      outcome.result = FragReassemblyResult::kNotEnoughData;
      break;
    }
    if (PERFETTO_UNLIKELY(chunk_iter.sequence_gap_detected() ||
                          (next_chunk->flags & kChunkLossBefore))) {
      // SMB sequences detect gaps via chunk_id discontinuity.
      // SMB v2 sequences use the kChunkLossBefore flag instead.
      outcome.result = FragReassemblyResult::kDataLoss;
      outcome.reason = DataLossReason::DATA_LOSS_REASSEMBLY_GAP;
      break;
    }
    FragIterator frag_iter = FragIterator(next_chunk);
    // When we reassemble a fragmented packets we only care about one fragment
    // per chunk. We never need to iterate (more than once) over fragments in a
    // chunk but only look at the first one. Think about it, either:
    // 1. The packet spans across two chunks, so we move to the next chunk,
    //    read the first fragment, and realize that it doesn't continue further.
    // 2. If the packet spans across chunks [0, N], the chunks [1, N-1] must
    //    have only one fragment, with both kFirstPacketContFromPrevChunk
    //    and kLastPacketContOnNextChunk flags.
    std::optional<Frag> frag = frag_iter.NextFragmentInChunk();
    if (!frag.has_value()) {
      if (frag_iter.chunk_corrupted()) {
        outcome.result = FragReassemblyResult::kDataLoss;
        outcome.reason = DataLossReason::DATA_LOSS_CHUNK_CORRUPTED;
        break;
      }
      // The chunk is empty because the writer aborted the packet we are
      // reassembling, so it can never complete.
      if (PERFETTO_UNLIKELY(next_chunk->flags & kChunkWriterAbortAfter)) {
        outcome.result = FragReassemblyResult::kDataLoss;
        outcome.reason = DataLossReason::DATA_LOSS_WRITER_ABORT;
        break;
      }
      // This can happen if a chunk in the middle of a sequence is empty. Rare
      // but technically possible. See test Fragments_EmptyChunkInTheMiddle.
      continue;
    }

    const auto& frag_type = frag->type;
    if (frag_type == Frag::kFragContinue) {
      frags.emplace_back(*frag, next_chunk);
      continue;
    }
    if (frag_type == Frag::kFragEnd) {
      frags.emplace_back(*frag, next_chunk);

      outcome.result = FragReassemblyResult::kSuccess;
      break;
    }
    // else: kFragBegin or kFragWholePacket
    // This is a very weird case: the sequence id is contiguous but somehow the
    // chain of continue-onto-next/prev is broken.
    // In this case we want to leave frags these untouched as they don't belong
    // to us. The next ReadNextPacketInSeqOrder calls will deal with them. Our
    // job here is to consume only fragments for the packet we are trying to
    // reassemble.
    outcome.result = FragReassemblyResult::kDataLoss;
    outcome.reason = DataLossReason::DATA_LOSS_REASSEMBLY_BROKEN_CHAIN;
    break;
  }  // for (chunk in list)

  const auto& res = outcome.result;
  for (FragAndChunk& fc : frags) {
    Frag& f = fc.frag;
    if (res == FragReassemblyResult::kSuccess && f.size > 0) {
      if (out_packet)
        out_packet->AddSlice(f.begin, f.size);
    }
    if (res == FragReassemblyResult::kSuccess ||
        res == FragReassemblyResult::kDataLoss ||
        (res == FragReassemblyResult::kNotEnoughData && mode_ == kEraseMode)) {
      ConsumeFragment(fc.chunk, &f);
    }
  }
  return outcome;
}

}  // namespace internal

// +---------------------------------------------------------------------------+
// | TraceBuffer                                                               |
// +---------------------------------------------------------------------------+

// static
std::unique_ptr<TraceBufferV2> TraceBufferV2::Create(size_t size_in_bytes,
                                                     OverwritePolicy pol) {
  // The size and alignment of TBChunk have implications on the memory
  // efficiency.
  static_assert(sizeof(TBChunk) == 16);
  static_assert(alignof(TBChunk) == 4);
  // CloneReadOnly() and MaybeCompact() copy chunks as raw bytes.
  static_assert(std::is_trivially_copyable_v<TBChunk>);
  std::unique_ptr<TraceBufferV2> trace_buffer(new TraceBufferV2(pol));
  if (!trace_buffer->Initialize(size_in_bytes))
    return nullptr;
  return trace_buffer;
}

TraceBufferV2::TraceBufferV2(OverwritePolicy pol) : overwrite_policy_(pol) {}

bool TraceBufferV2::Initialize(size_t size) {
  size = base::AlignUp(std::max(size, size_t(1)), 4096);
  // The size must be <= 4GB because we use 32 bit offsets everywhere (e.g. in
  // the TBChunk linked list) to reduce memory overhead.
  PERFETTO_CHECK(size <= UINT32_MAX);
  data_ = base::PagedMemory::Allocate(
      size, base::PagedMemory::kMayFail | base::PagedMemory::kDontCommit);
  if (!data_.IsValid()) {
    PERFETTO_ELOG("Trace buffer allocation failed (size: %zu)", size);
    return false;
  }
  size_ = size;
  wr_ = 0;
  used_size_ = 0;
  stats_.set_buffer_size(size);
  return true;
}

void TraceBufferV2::BeginRead() {
  // Start the read at the first chunk after the write cursor. However, if
  // due to out-of-order commits there is another chunk in the same sequence
  // prior to that (even if it's physically after in the buffer) start there
  // to respect sequence FIFO-ness.
  TRACE_BUFFER_V2_DLOG("BeginRead(), wr_=%zu", wr_);
  rd_ = wr_ == used_size_ ? 0 : wr_;
  chunk_seq_reader_.reset();
  ++read_generation_;
}

bool TraceBufferV2::ReadNextTracePacket(
    TracePacket* out_packet,
    PacketSequenceProperties* sequence_properties,
    uint32_t* previous_packet_on_sequence_dropped) {
  *sequence_properties = {0, ClientIdentity(), 0};
  *previous_packet_on_sequence_dropped = 0;

  // When reading back chunks, we visit the buffer in two layers
  // (see /docs/design-docs/trace-buffer.md):
  // - The outer layer (this function) iterates in buffer order, starting from
  //   the wr_cursor, as that respects global FIFO-ness.
  // - The inner layer (ChunkSeqReader::ReadNextPacketInSeqOrder()) iterates in
  //   sequence order: it visits all the chunks until the target `chunk` has
  //   been reached.
  for (;;) {
    size_t next_rd = 0;
    // chunk_seq_reader_ is created every time we step on the outer layer, stays
    // alive as long as we are iterating in sequence order, and is destroyed
    // before moving again in buffer order.
    if (!chunk_seq_reader_.has_value()) {
      // Note: in the edge case when the buffer is completely empty, TBChunk
      // is designed in a way such that GetTBChunkAt(0) returns an empty padding
      // chunk with a valid (zero) checksum.
      // This is so we don't need extra branches to deal with this rare case.
      TBChunk* chunk = GetTBChunkAt(rd_);
      if (!chunk->is_padding()) {
        // Starts the inner walk in sequence order.
        chunk_seq_reader_.emplace(this, chunk, ChunkSeqReader::kReadMode);
        continue;
      }
      // If this chunk is empty, try with the next chunk in buffer order.
      next_rd = rd_ + chunk->outer_size();
      // Continues after the else block below...
    } else {
      // ReadNextPacketInSeqOrder() reads only packets up to the current chunk.
      // Eventually it might go back to previous chunks in the sequence (even if
      // they are ahead in buffer order) and might go a bit futher if the last
      // fragment of the chunk is a fragmented packet and continues beyond.
      // But, +- edge cases, it logically reads only up to `chunk`.
      // If it returns false, we should continue in buffer order.
      if (chunk_seq_reader_->ReadNextPacketInSeqOrder(out_packet)) {
        SequenceState& s = *chunk_seq_reader_->seq();
        if (s.is_smb_v2) {
          if (out_packet->size() == 0)
            continue;  // Skip empty fragments.

          if (PERFETTO_UNLIKELY(!RewriteProtoGroupPacket(out_packet))) {
            out_packet->Clear();
            s.AddDataLoss(DataLossReason::DATA_LOSS_CHUNK_CORRUPTED);
            continue;
          }
        }
        *sequence_properties = s.properties;
        *previous_packet_on_sequence_dropped = s.TakeDataLoss();
        return true;
      }
      // If ReadNextPacketInSeqOrder rans out of data, skip to the block below
      // which will try with the next chunk in buffer order.
      TBChunk* chunk = chunk_seq_reader_->end();
      next_rd = OffsetOf(chunk) + chunk->outer_size();
    }

    // The buffer-order walk resumes here.
    PERFETTO_DCHECK(next_rd > 0);
    const bool wrap = next_rd >= used_size_;
    chunk_seq_reader_.reset();
    if (next_rd == wr_ || (wrap && wr_ == 0)) {
      // We tried every possible chunk and hit the write cursor. There's no data
      // to read in the buffer.
      return false;
    }
    rd_ = wrap ? 0 : next_rd;
  }  // for(;;)
}

void TraceBufferV2::MaybeCompact() {
  TRACE_BUFFER_V2_DLOG("MaybeCompact(), wr_=%zu", wr_);
  chunk_seq_reader_.reset();
  if (read_only_) {
    return;
  }

  // The read cycle is complete, so usually only a few chunks remain.
  size_t num_chunks = 0;
  for (const auto& seq_entry : sequence_states_)
    num_chunks += seq_entry.second.chunks.size();

  // Store pointers to the chunk offsets in each SequenceState::chunks queue
  // so we can update those offsets without another lookup.
  // TODO(sashwinbalaji): Using these queues avoids scanning the buffer but
  // leaves removed padding unaccounted for in padding_bytes_cleared.
  std::vector<size_t*> chunk_offset_ptrs;
  chunk_offset_ptrs.reserve(num_chunks);
  for (auto& seq_entry : sequence_states_) {
    for (size_t& chunk_offset : seq_entry.second.chunks)
      chunk_offset_ptrs.emplace_back(&chunk_offset);
  }

  // Sort the pointer vector by chunk offset, from lowest to highest.
  // This reorders only the vector, so the queue entries stay in sequence order.
  // The loop below updates each chunk's offset in its original queue entry.
  std::sort(chunk_offset_ptrs.begin(), chunk_offset_ptrs.end(),
            [](const size_t* lhs, const size_t* rhs) { return *lhs < *rhs; });

  // If live chunks are on both sides of wr_, skip compaction.
  // The chunks at or after wr_ are older, so address order is not ring order.
  //
  // In this diagram and the ones below:
  // - [C0], [D0], [C1], ... are live chunks of two sequences, C and D.
  //   The number is the order of the chunk within its sequence.
  // - "." is padding (read chunks).
  // - "~" is unused space, past the new used_size_.
  //
  //   0                        wr_                      used_size_
  //   |..[C1]..[D1]..[C2]......|..[C0]....[D0]..........|
  const bool chunks_on_both_sides = !chunk_offset_ptrs.empty() &&
                                    *chunk_offset_ptrs.front() < wr_ &&
                                    *chunk_offset_ptrs.back() >= wr_;
  if (PERFETTO_UNLIKELY(chunks_on_both_sides)) {
    stats_.set_compactions_skipped(stats_.compactions_skipped() + 1);
    return;
  }

  // All live chunks are on one side of wr_, so address order is ring order.
  // Move each chunk to the lowest available offset, in address order.
  // Each destination starts at or before its source, so a move cannot
  // overwrite a chunk that comes later in address order.
  //
  // All live chunks are before wr_:
  //
  //   0                        wr_                      used_size_
  //   |.[C0].[D0]..[C1]..[C2]..|........................|
  //
  // All live chunks are at or after wr_ because reads consumed every chunk
  // before wr_ after the write cursor wrapped.
  //
  //   0                        wr_                      used_size_
  //   |........................|.[C0].[D0]..[C1]..[C2]..|
  //
  // After compaction:
  //
  //   0                dst                              used_size_
  //   |[C0][D0][C1][C2]|~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~|
  size_t dst = 0;
  size_t prev_chunk_end = 0;
  for (size_t* offset_ptr : chunk_offset_ptrs) {
    const size_t src = *offset_ptr;
    TBChunk* chunk = GetTBChunkAt(src);
    PERFETTO_DCHECK(!chunk->is_padding());
    const size_t outer_size = chunk->outer_size();
    PERFETTO_CHECK(src >= prev_chunk_end);
    prev_chunk_end = src + outer_size;
    if (dst != src) {
      memmove(begin() + dst, chunk, outer_size);
      *offset_ptr = dst;
      TBChunk* moved_chunk = GetTBChunkAtUnchecked(dst);
      moved_chunk->checksum = TBChunk::Checksum(dst, moved_chunk->size);
    }
    dst += outer_size;
  }

  TRACE_BUFFER_V2_DLOG("Compacted %zu -> %zu bytes", used_size_, dst);
  const size_t old_used_size = used_size_;
  PERFETTO_CHECK(dst <= old_used_size && old_used_size <= size_);
  wr_ = dst;
  used_size_ = dst;

  // Bytes beyond |old_used_size| are zero from allocation or earlier
  // compactions.
  // Clear [dst, old_used_size) on each compaction so the unused tail stays zero
  // even when used_size_ shrinks.
  // ReadNextTracePacket() visits offset 0 even when the buffer is empty and so
  // if dst == 0, this also leaves the empty padding chunk that it needs.
  memset(begin() + dst, 0, old_used_size - dst);

  const size_t spare_size =
      std::min(old_used_size / kSpareCapacityDivisor, size_ - old_used_size);
  const size_t cur_madvise_begin = old_used_size + spare_size;

  // Writes since the last compaction touched pages up to |old_used_size|.
  prev_madvise_begin_ = std::max(prev_madvise_begin_, old_used_size);

  // Skip the madvise if it starts at or past |prev_madvise_begin_|, because
  // the pages from there on are already released.
  if (cur_madvise_begin < prev_madvise_begin_) {
    data_.AdviseDontNeedAfter(cur_madvise_begin);
    prev_madvise_begin_ = cur_madvise_begin;
  }
  stats_.set_compactions(stats_.compactions() + 1);
}

bool TraceBufferV2::RewriteProtoGroupPacket(TracePacket* packet) {
  PERFETTO_DCHECK(packet->size() > 0);

  // The packet's slices point into TBChunks. The rewriter reads them in
  // place, and writes the output into one slice that the packet owns.
  //
  // TODO(sashwinbalaji): Allocate the rewritten packets from an arena owned by
  // the read batch. Today each rewritten packet is one heap allocation.
  // Readers use packets in batches (an IPC reply or a file write) and drop
  // them together, so one arena per batch fits their lifetime.
  std::optional<Slice> rewritten;
  switch (rewriter_.Rewrite(packet->slices(), &rewritten)) {
    case tracing_v2::RewriteResult::kRewritten:
      break;
    case tracing_v2::RewriteResult::kUnchanged:
      return true;
    case tracing_v2::RewriteResult::kMalformedInput:
      stats_.set_abi_violations(stats_.abi_violations() + 1);
      return false;
    case tracing_v2::RewriteResult::kGroupTooLarge:
      stats_.set_oversized_packets_dropped(stats_.oversized_packets_dropped() +
                                           1);
      return false;
  }
  packet->Clear();
  packet->AddSlice(std::move(*rewritten));
  return true;
}

void TraceBufferV2::CopyChunkUntrusted(
    ProducerID producer_id_trusted,
    const ClientIdentity& client_identity_trusted,
    WriterID writer_id,
    ChunkID chunk_id,
    uint16_t num_fragments,
    uint8_t chunk_flags,
    bool chunk_complete,
    const uint8_t* src,
    size_t src_size) {
  TRACE_BUFFER_V2_DLOG("");
  TRACE_BUFFER_V2_DLOG("CopyChunkUntrusted(%zu) @ wr_=%zu", src_size, wr_);
  if (TRACE_BUFFER_V2_VERBOSE_LOGGING())
    DumpForTesting();

  PERFETTO_CHECK(!read_only_);

  if (PERFETTO_UNLIKELY(discard_writes_)) {
    stats_.set_chunks_discarded(stats_.chunks_discarded() + 1);
    return;
  }

  // Only ABI flags may come from the producer. In particular, loss markers
  // and the incomplete-chunk flag are set by the service.
  chunk_flags &= kFlagsMask;

  // chunk_complete is true in the majority of cases, and is false only when
  // the service performs SMB scraping (upon flush).
  // If the chunk hasn't been completed, we should only consider the first
  // |num_fragments - 1| packets. For simplicity, we simply disregard
  // the last one when we copy the chunk.
  if (PERFETTO_UNLIKELY(!chunk_complete)) {
    chunk_flags |= kChunkIncomplete;
    if (num_fragments > 0) {
      num_fragments--;
      // These flags should only affect the last packet in the chunk. We clear
      // them, so that TraceBuffer is able to look at the remaining packets in
      // this chunk.
      chunk_flags &= ~kLastPacketContOnNextChunk;
      chunk_flags &= ~kChunkNeedsPatch;
    }
  }

  // Compute the SUM(frags.size) without decoding fragment types, which are
  // only needed at readback.
  const ChunkPayloadScan scan =
      ComputeChunkPayloadSize(src, src_size, num_fragments);
  if (PERFETTO_UNLIKELY(scan.abi_violation)) {
    stats_.set_abi_violations(stats_.abi_violations() + 1);
    PERFETTO_DCHECK(suppress_client_dchecks_for_testing_);
  }
  if (PERFETTO_UNLIKELY(scan.trace_writer_data_drop)) {
    chunk_flags |= kChunkWriterAbortAfter;
  }
  if (PERFETTO_UNLIKELY(scan.has_empty_fragment)) {
    chunk_flags |= kChunkSlowEvict;
  }

  const size_t all_frags_size = scan.payload_size;
  PERFETTO_CHECK(all_frags_size <= src_size);
  const uint16_t all_frags_size_u16 = static_cast<uint16_t>(all_frags_size);

  // Make space in the buffer for the chunk we are about to copy.

  // If the chunk is incomplete (due to scraping), we want to reserve the
  // whole chunk space in the buffer, to allow later re-commits that will
  // increase the payload size.
  size_t tbchunk_size = chunk_complete ? all_frags_size : src_size;
  const size_t tbchunk_outer_size = TBChunk::OuterSize(tbchunk_size);

  if (PERFETTO_UNLIKELY(tbchunk_size > TBChunk::kMaxSize ||
                        tbchunk_outer_size > size_)) {
    // The chunk is bigger than the buffer. Extremely rare, but can happen, e.g.
    // if the user has specified a 16KB buffer and the SMB chunk is 32KB.
    stats_.set_abi_violations(stats_.abi_violations() + 1);
    PERFETTO_DCHECK(suppress_client_dchecks_for_testing_);
    return;
  }

  auto seq_key = MkProducerAndWriterID(producer_id_trusted, writer_id);
  writer_stats_.Insert(seq_key, static_cast<HistValue>(all_frags_size),
                       kProtocolAbiV1);

  SequenceState* seq = sequence_states_.FindOrInsert(
      seq_key, {producer_id_trusted, client_identity_trusted, writer_id},
      kProtocolAbiV1);
  // A sequence uses one input format. SMB v1 and SMB v2 writers share one
  // WriterID space per producer, so an SMB v2 sequence with this key
  // belongs to another writer. Leave that writer's sequence unchanged.
  if (PERFETTO_UNLIKELY(seq->is_smb_v2)) {
    stats_.set_abi_violations(stats_.abi_violations() + 1);
    return;
  }

  // Don't allow re-commit of chunks that have been consumed already, unless
  // the chunk was evicted while incomplete (scraped) and the new commit has
  // strictly more payload. In that case we re-admit it so the previously-
  // dropped fragments can be recovered. Keep this acceptance condition in
  // sync with the re-admit branch of the gap check in ReportReadGapBeforeChunk.
  //
  // When re-admitting, |previously_consumed_payload| records how many payload
  // bytes were already consumed before eviction, so we can skip them below.
  uint16_t previously_consumed_payload = 0;
  if (seq->last_chunk_consumed.has_value()) {
    int cmp = ChunkIdCompare(chunk_id, seq->last_chunk_consumed->chunk_id);
    if (PERFETTO_UNLIKELY(cmp <= 0)) {
      if (cmp == 0 && seq->last_chunk_consumed->was_incomplete &&
          seq->last_chunk_consumed->payload_size < all_frags_size) {
        previously_consumed_payload = seq->last_chunk_consumed->payload_size;
        if (previously_consumed_payload > 0)
          chunk_flags |= kChunkSlowEvict;
        TRACE_BUFFER_V2_DLOG("  Re-admitting chunk %u (prev_payload=%u)",
                             chunk_id, previously_consumed_payload);
      } else {
        // Older or same chunk with no new data to recover.
        // A scrape can copy a completed chunk before its commit arrives.
        // TBv3 bundling or a standalone read can consume that copy first.
        stats_.set_chunks_discarded(stats_.chunks_discarded() + 1);
        return;
      }
    }
  }

  // Chunks usually arrive in strictly increasing ChunkID order, so this cannot
  // be a recommit and still appends at the back even if MakeSpaceToWrite()
  // evicts older chunks from the front.
  auto& chunk_list = seq->chunks;
  const bool append_at_back =
      chunk_list.empty() ||
      ChunkIdCompare(chunk_id, GetTBChunkAt(chunk_list.back())->chunk_id) > 0;

  using InsIter = base::CircularQueue<size_t>::ReverseIterator;
  auto compute_insert_position = [&]() -> std::pair<InsIter, TBChunk*> {
    TBChunk* _recommit_chunk = nullptr;
    auto _insert_pos = chunk_list.rbegin();
    for (; _insert_pos != chunk_list.rend(); ++_insert_pos) {
      TBChunk* other_chunk = GetTBChunkAt(*_insert_pos);
      int cmp = ChunkIdCompare(chunk_id, other_chunk->chunk_id);
      if (cmp > 0)
        break;
      if (cmp == 0) {
        // The producer is trying to re-commit a previously copied chunk. This
        // can happen when the service does SMB scraping (the same chunk could
        // be scraped more than once), and later the producer does a commit.
        // We allow recommit only if the new chunk is larger than the existing.
        _recommit_chunk = other_chunk;
        break;
      }
    }
    return std::make_pair(_insert_pos, _recommit_chunk);
  };

  InsIter insert_pos;
  size_t chunk_list_size_before_remove = 0;
  if (PERFETTO_UNLIKELY(!append_at_back)) {
    // Search before MakeSpaceToWrite() so a recommit is handled in place before
    // eviction can erase the chunk we want to rewrite.
    chunk_list_size_before_remove = chunk_list.size();
    TBChunk* recommit_chunk = nullptr;
    std::tie(insert_pos, recommit_chunk) = compute_insert_position();

    if (recommit_chunk) {
      const uint8_t recommit_flags = recommit_chunk->flags & kFlagsMask;
      if (all_frags_size < recommit_chunk->payload_size ||
          all_frags_size > recommit_chunk->size ||
          (recommit_flags & chunk_flags) != recommit_flags) {
        // The payload should never shrink, cannot grow more than the original
        // chunk size. Flags can be added but not removed.
        stats_.set_abi_violations(stats_.abi_violations() + 1);
        PERFETTO_DCHECK(suppress_client_dchecks_for_testing_);
        return;
      }

      // Decide whether to relocate this re-commit rather than rewrite it in
      // place. A scraped chunk that has been fully read keeps its copy at the
      // offset where it was scraped, which can sit arbitrarily close to the
      // write cursor, so the recovered packets could be overwritten before the
      // next read. Relocating skips the already-consumed payload as in the
      // re-admit of evicted chunks above. See b/518755701 for more details.

      // The copy came from a scrape, so more payload may still be coming.
      const bool copy_is_scraped = recommit_chunk->flags & kChunkIncomplete;

      // Nothing for the erase to lose, nothing for the relocation to duplicate.
      const bool copy_fully_consumed = recommit_chunk->payload_avail == 0;

      // Any re-commit with new fragments, whether the producer's final commit
      // or a later scrape of the same still-open chunk.
      const bool commit_adds_new_data =
          all_frags_size > recommit_chunk->payload_size;

      // EraseFrontChunk() only supports the first chunk of a sequence. Later
      // chunks may stay physically ahead of the relocated one, which is fine
      // because reads follow chunk_list, which is ordered by ChunkID and not
      // by offset.
      const bool copy_is_first_chunk_of_seq =
          *chunk_list.begin() == OffsetOf(recommit_chunk);

      // Only a ring buffer laps, so only there can the stale copy be
      // overwritten. On kDiscard, routing the commit through the write path
      // below could also hit the end of the buffer, dropping the very fragments
      // we are recovering and sealing the buffer for good.
      const bool buffer_can_lap = overwrite_policy_ == kOverwrite;

      const bool should_relocate_chunk =
          copy_is_scraped && copy_fully_consumed && commit_adds_new_data &&
          copy_is_first_chunk_of_seq && buffer_can_lap;

      if (PERFETTO_LIKELY(!should_relocate_chunk)) {
        // Only clear kChunkIncomplete on real IPC recommits
        // (chunk_complete=true). During scraping the producer may still be
        // writing, so the chunk should remain incomplete until the producer
        // explicitly commits it.
        if (chunk_complete)
          recommit_chunk->flags &= ~kChunkIncomplete;
        // A writer abort adds no payload, so set the flag before we skip an
        // identical chunk below.
        if (PERFETTO_UNLIKELY(scan.trace_writer_data_drop))
          recommit_chunk->flags |= kChunkWriterAbortAfter;
        if (all_frags_size == recommit_chunk->payload_size) {
          TRACE_BUFFER_V2_DLOG("  skipping recommit of identical chunk");
          return;
        }
        uint16_t payload_consumed =
            recommit_chunk->payload_size - recommit_chunk->payload_avail;
        if (payload_consumed > 0)
          chunk_flags |= kChunkSlowEvict;
        recommit_chunk->payload_size = all_frags_size_u16;
        recommit_chunk->payload_avail = all_frags_size_u16 - payload_consumed;
        memcpy(recommit_chunk->fragments_begin(), src, all_frags_size);
        recommit_chunk->flags |= chunk_flags;
        stats_.set_chunks_rewritten(stats_.chunks_rewritten() + 1);
        return;
      }

      // Erase the stale copy and fall through to the write path below, which
      // re-creates the chunk at the write cursor.
      TRACE_BUFFER_V2_DLOG("  Relocating consumed scraped chunk %u", chunk_id);
      stats_.set_chunks_relocated(stats_.chunks_relocated() + 1);
      previously_consumed_payload = recommit_chunk->payload_size;
      if (previously_consumed_payload > 0)
        chunk_flags |= kChunkSlowEvict;
      EraseFrontChunk(seq);
    }  // if (recommit_chunk)
  }  // if (!append_at_back)

  if (!MakeSpaceToWrite(tbchunk_outer_size))
    return;

  // For out-of-order commits and relocations, |insert_pos| is invalid if
  // MakeSpaceToWrite() or EraseFrontChunk() removed a chunk from this sequence.
  if (PERFETTO_UNLIKELY(!append_at_back &&
                        chunk_list.size() != chunk_list_size_before_remove)) {
    std::tie(insert_pos, std::ignore) = compute_insert_position();
  }

  TBChunk* tbchunk = CreateTBChunk(wr_, tbchunk_size);
  tbchunk->payload_size = all_frags_size_u16;
  // Either 0 (normal write) or strictly less (re-admission or relocation).
  PERFETTO_DCHECK(previously_consumed_payload == 0 ||
                  (previously_consumed_payload < all_frags_size_u16 &&
                   (chunk_flags & kChunkSlowEvict)));
  // For re-admitted chunks, skip already-consumed payload (0 otherwise).
  tbchunk->payload_avail = all_frags_size_u16 - previously_consumed_payload;
  tbchunk->chunk_id = chunk_id;
  tbchunk->flags = chunk_flags;
  tbchunk->pri_wri_id = seq_key;
  auto* payload_begin = reinterpret_cast<uint8_t*>(tbchunk) + sizeof(TBChunk);
  uint8_t* wptr = payload_begin;

  // Copy all the (valid) fragments from the SMB chunk to the TBChunk.
  memcpy(wptr, src, all_frags_size);

  PERFETTO_DCHECK(wr_ == OffsetOf(tbchunk));
  if (PERFETTO_LIKELY(append_at_back)) {
    chunk_list.emplace_back(wr_);
  } else {
    if (insert_pos != chunk_list.rbegin()) {
      stats_.set_chunks_committed_out_of_order(
          stats_.chunks_committed_out_of_order() + 1);
    }
    chunk_list.InsertAfter(insert_pos, wr_);
  }
  has_data_ = true;

  TRACE_BUFFER_V2_DLOG(" END OF CopyChunkUntrusted(%zu) @ wr=%zu", src_size,
                       wr_);

  wr_ += tbchunk_outer_size;
  PERFETTO_DCHECK(wr_ <= size_ && wr_ <= used_size_);

  stats_.set_chunks_written(stats_.chunks_written() + 1);
  stats_.set_bytes_written(stats_.bytes_written() + tbchunk_outer_size);

  // We purge SequenceStates(s) only here, because other parts of the readback
  // code (BeginRead()/ReadNextTracePacket()) need to cache SequenceState*
  // pointers via seq_iter_ acros invocations.
  MaybePruneSequences();
}

bool TraceBufferV2::supports_tracing_v2() const {
  return true;
}

bool TraceBufferV2::CopyChunkV2Untrusted(
    const PacketSequenceProperties& sequence,
    const protozero::ConstBytes* fragments,
    size_t num_fragments,
    bool first_continues_from_prev,
    bool last_continues_on_next) {
  PERFETTO_CHECK(!read_only_);

  if (PERFETTO_UNLIKELY(num_fragments == 0))
    return false;

  // Each rejection site updates its own stats. This only records the gap.
  auto reject = [&] {
    RecordChunkV2DataLoss(sequence.producer_id_trusted, sequence.writer_id);
    return false;
  };
  auto reject_abi_violation = [&] {
    stats_.set_abi_violations(stats_.abi_violations() + 1);
    return reject();
  };

  if (PERFETTO_UNLIKELY(discard_writes_)) {
    stats_.set_chunks_discarded(stats_.chunks_discarded() + 1);
    return reject();
  }

  if (!fragments)
    return reject_abi_violation();

  // ProtoVM expects length-delimited protobuf on the overwrite path.
  if (protovms_.HasProducer(sequence.producer_id_trusted)) {
    stats_.set_chunks_discarded(stats_.chunks_discarded() + 1);
    return reject();
  }

  // The batch becomes one TBChunk with the same payload layout as an SMB chunk,
  // so readback uses FragIterator for both:
  //
  //   +---------+-----------+--------+-----------+--------+-----+---------+
  //   | TBChunk | varint s0 | frag 0 | varint s1 | frag 1 | ... | padding |
  //   +---------+-----------+--------+-----------+--------+-----+---------+
  //             |<----------- total_payload <= kMaxSize ------->|
  //
  // Validate the entire batch before making space: a rejected batch must not
  // evict any buffered packets. A batch larger than one TBChunk breaks the
  // writer's chunk contract. Each addend is at most kMaxSize + 3, so
  // |total_payload| cannot overflow.
  size_t total_payload = 0;
  bool has_empty_fragment = false;
  for (size_t i = 0; i < num_fragments; i++) {
    const size_t frag_size = fragments[i].size;
    if ((frag_size && !fragments[i].data) || frag_size > TBChunk::kMaxSize)
      return reject_abi_violation();
    if (PERFETTO_UNLIKELY(frag_size == 0))
      has_empty_fragment = true;
    uint8_t varint[3];  // A varint up to TBChunk::kMaxSize takes 3 bytes.
    const size_t varint_size = static_cast<size_t>(
        proto_utils::WriteVarInt(frag_size, varint) - varint);
    total_payload += varint_size + frag_size;
    if (total_payload > TBChunk::kMaxSize)
      return reject_abi_violation();
  }

  // As in CopyChunkUntrusted(): a chunk larger than the whole buffer. Rare,
  // e.g. a 16 KB buffer and a 32 KB ring chunk.
  const size_t tbchunk_outer_size = TBChunk::OuterSize(total_payload);
  if (PERFETTO_UNLIKELY(tbchunk_outer_size > size_))
    return reject_abi_violation();

  auto seq_key =
      MkProducerAndWriterID(sequence.producer_id_trusted, sequence.writer_id);
  writer_stats_.Insert(seq_key, static_cast<HistValue>(total_payload),
                       kProtocolAbiV2);

  SequenceState* seq =
      sequence_states_.FindOrInsert(seq_key, sequence, kProtocolAbiV2);
  if (!seq->is_smb_v2) {
    // As in CopyChunkUntrusted(), a sequence uses one input format. The SMB
    // sequence belongs to another writer, so no loss is recorded on it.
    return reject_abi_violation();
  }

  if (!MakeSpaceToWrite(tbchunk_outer_size))
    return reject();

  TBChunk* chunk = CreateTBChunk(wr_, total_payload);
  chunk->pri_wri_id = seq_key;
  chunk->payload_size = static_cast<uint16_t>(total_payload);
  chunk->payload_avail = static_cast<uint16_t>(total_payload);

  uint8_t flags = 0;
  if (PERFETTO_UNLIKELY(seq->pending_chunk_v2_data_loss)) {
    flags |= kChunkLossBefore;
    seq->pending_chunk_v2_data_loss = false;
  }
  if (first_continues_from_prev)
    flags |= kFirstPacketContFromPrevChunk;
  if (last_continues_on_next)
    flags |= kLastPacketContOnNextChunk;
  if (PERFETTO_UNLIKELY(has_empty_fragment))
    flags |= kChunkSlowEvict;
  chunk->flags = flags;

  // Copy fragment data into the chunk payload with varint length prefixes.
  uint8_t* dst = chunk->fragments_begin();
  for (size_t i = 0; i < num_fragments; i++) {
    const size_t frag_size = fragments[i].size;
    dst = protozero::proto_utils::WriteVarInt(frag_size, dst);
    if (frag_size > 0) {
      memcpy(dst, fragments[i].data, frag_size);
      dst += frag_size;
    }
  }
  PERFETTO_DCHECK(static_cast<size_t>(dst - chunk->fragments_begin()) ==
                  total_payload);

  // Append after eviction, which can remove earlier chunks from this sequence.
  seq->chunks.emplace_back(wr_);
  has_data_ = true;

  wr_ += tbchunk_outer_size;
  PERFETTO_DCHECK(wr_ <= size_ && wr_ <= used_size_);

  stats_.set_chunks_written(stats_.chunks_written() + 1);
  stats_.set_bytes_written(stats_.bytes_written() + tbchunk_outer_size);

  MaybePruneSequences();

  return true;
}

void TraceBufferV2::RecordChunkV2DataLoss(ProducerID producer_id,
                                          WriterID writer_id) {
  PERFETTO_CHECK(!read_only_);

  // SMB v1 and SMB v2 writers share one WriterID space per producer. An SMB v1
  // sequence with this key therefore belongs to another writer.
  SequenceState* seq =
      sequence_states_.Find(MkProducerAndWriterID(producer_id, writer_id));
  if (seq && seq->is_smb_v2)
    seq->pending_chunk_v2_data_loss = true;
}

void TraceBufferV2::RecordAbiViolation() {
  PERFETTO_CHECK(!read_only_);
  stats_.set_abi_violations(stats_.abi_violations() + 1);
}

TraceBufferV2::TBChunk* TraceBufferV2::CreateTBChunk(size_t off, size_t size) {
  DcheckIsAlignedAndWithinBounds(off);
  size_t end = off + TBChunk::OuterSize(size);
  if (PERFETTO_UNLIKELY(end > used_size_)) {
    used_size_ = end;
    data_.EnsureCommitted(end);
  }
  TBChunk* chunk = GetTBChunkAtUnchecked(off);
  return new (chunk) TBChunk(off, size);
}

bool TraceBufferV2::WriteWouldWrapOrOverwrite(size_t payload_size) const {
  if (TBChunk::OuterSize(payload_size) > size_to_end())
    return true;
  return overwrite_policy_ == kOverwrite && wr_ < used_size_;
}

bool TraceBufferV2::MakeSpaceToWrite(size_t size) {
  PERFETTO_DCHECK(size <= size_);

  // If the chunk does not fit at the end, clear the remaining tail and wrap.
  // In discard mode, reaching the end stops all further writes.
  const size_t tail_size = size_to_end();
  if (PERFETTO_UNLIKELY(size > tail_size)) {
    if (overwrite_policy_ == kDiscard) {
      StopAcceptingWrites();
      stats_.set_chunks_discarded(stats_.chunks_discarded() + 1);
      return false;
    }
    // A previous write can land exactly at the end, leaving no tail to clear.
    if (tail_size > 0)
      DeleteNextChunksFor(tail_size);
    wr_ = 0;
    stats_.set_write_wrap_count(stats_.write_wrap_count() + 1);
    PERFETTO_DCHECK(size_to_end() >= size);
  }
  DeleteNextChunksFor(size);
  return true;
}

void TraceBufferV2::EraseFrontChunk(SequenceState* seq) {
  PERFETTO_CHECK(!seq->chunks.empty());
  const size_t chunk_off = seq->chunks.front();
  TBChunk* chunk = GetTBChunkAtUnchecked(chunk_off);
  PERFETTO_DCHECK(chunk->IsChecksumValid(chunk_off));
  TRACE_BUFFER_V2_DLOG("EraseFrontChunk() id=%u off=%zu", chunk->chunk_id,
                       chunk_off);

  const uint16_t chunk_size = chunk->size;
  const uint16_t old_payload_size = chunk->payload_size;
  const bool was_incomplete = chunk->flags & kChunkIncomplete;
  seq->last_chunk_consumed = SequenceState::ConsumedChunkInfo{
      chunk->chunk_id, old_payload_size, was_incomplete};
  seq->chunks.pop_front();

  // Zero all the fields of the chunk and keep its size so buffer-order walks
  // can step over the padding slot.
  TBChunk* cleared_chunk = CreateTBChunk(chunk_off, chunk_size);
  cleared_chunk->payload_size = old_payload_size;
}

void TraceBufferV2::EvictChunksWithReader(TBChunk* chunk, EvictMode mode) {
  // Reads all packets up to |chunk| in sequence order, including any earlier
  // out-of-order chunks and any trailing fragmented packet that continues into
  // subsequent chunks.
  ChunkSeqReader csr(this, chunk, ChunkSeqReader::kEraseMode);
  bool has_cleared_unconsumed_fragments = false;
  for (;;) {
    TracePacket* maybe_packet = nullptr;
    if (mode == EvictMode::kFeedProtoVm) {
      overwritten_packet_.Clear();
      maybe_packet = &overwritten_packet_;
    }
    if (!csr.ReadNextPacketInSeqOrder(maybe_packet)) {
      break;
    }
    if (maybe_packet) {
      protovms_.MaybeProcessOverwrittenPacket(
          *maybe_packet, csr.seq()->properties.producer_id_trusted);
    }
    has_cleared_unconsumed_fragments = true;
  }

  // In future this branch should become "&& !protovm_has_consumed_packet".
  // We shouldn't report a data loss if ProtoVM merged the outgoing packet.
  if (has_cleared_unconsumed_fragments) {
    csr.seq()->AddDataLoss(DataLossReason::DATA_LOSS_OVERWRITE);
  }
}

// Deletes (by marking the record invalid and removing from the index) all
// chunks from wr_ to (wr_ + bytes_to_clear).
// Graphically, assume the initial situation is the following (|wptr_| = 10).
// |0        |10 (wptr_)       |30       |40                 |60
// +---------+-----------------+---------+-------------------+---------+
// | Chunk 1 | Chunk 2         | Chunk 3 | Chunk 4           | Chunk 5 |
// +---------+-----------------+---------+-------------------+---------+
//           |_________Deletion range_______|~~padding chunk~~|
//
// A call to DeleteNextChunksFor(32) will remove chunks 2,3,4 and create a
// 18 bytes (60 - 42) padding chunk, between the end of the deletion range and
// the beginning of Chunk 5.
// Unlike the old v1 impl, here DeleteNextChunksFor also takes care of writing
// the padding chunk in case of truncation.
void TraceBufferV2::DeleteNextChunksFor(size_t bytes_to_clear) {
  TRACE_BUFFER_V2_DLOG("DeleteNextChunksFor(%zu) @ wr=%zu", bytes_to_clear,
                       wr_);
  PERFETTO_CHECK(!discard_writes_);
  PERFETTO_DCHECK(bytes_to_clear >= sizeof(TBChunk));
  PERFETTO_DCHECK((bytes_to_clear % TBChunk::alignment()) == 0);

  DcheckIsAlignedAndWithinBounds(wr_);
  const size_t clear_end = wr_ + bytes_to_clear;
  PERFETTO_DCHECK(clear_end <= size_);

  size_t last_chunk_end = 0;
  for (size_t off = wr_, next_off = 0; off < clear_end; off = next_off) {
    if (PERFETTO_UNLIKELY(off >= used_size_)) {
      // On the first pass over the buffer, or after MaybeCompact() shrinks
      // |used_size_|, there are no chunks left in this range.
      break;
    }
    TBChunk* chunk = GetTBChunkAt(off);
    const auto chunk_outer_size = chunk->outer_size();
    next_off = off + chunk_outer_size;
    last_chunk_end = next_off;
    if (chunk->is_padding()) {
      stats_.set_padding_bytes_cleared(stats_.padding_bytes_cleared() +
                                       chunk_outer_size);
      continue;
    }

    SequenceState* seq = GetSeqForChunk(chunk);
    PERFETTO_CHECK(seq);
    if (PERFETTO_UNLIKELY(!protovms_.empty()) && !seq->is_smb_v2 &&
        protovms_.HasProducer(seq->properties.producer_id_trusted)) {
      EvictChunksWithReader(chunk, EvictMode::kFeedProtoVm);
    } else {
      // Direct eviction when every unread byte is a valid non-empty packet.
      // Erase |seq->chunks| in FIFO order through |chunk|, falling back to
      // EvictChunksWithReader() on any chunk matching kChunkSlowEvictMask.
      for (;;) {
        PERFETTO_CHECK(!seq->chunks.empty());
        const size_t front_off = seq->chunks.front();
        const bool is_target = (front_off == off);
        TBChunk* c = is_target ? chunk : GetTBChunkAt(front_off);

        if (PERFETTO_UNLIKELY(c->flags & kChunkSlowEvictMask)) {
          EvictChunksWithReader(chunk, EvictMode::kDiscardPackets);
          break;
        }

        ReportReadGapBeforeChunk(seq, c);
        if (PERFETTO_UNLIKELY(c->flags & kChunkLossBefore)) {
          seq->AddDataLoss(DataLossReason::DATA_LOSS_READ_GAP);
        }
        if (c->payload_avail > 0) {
          stats_.set_chunks_overwritten(stats_.chunks_overwritten() + 1);
          stats_.set_bytes_overwritten(stats_.bytes_overwritten() +
                                       c->outer_size());
          seq->AddDataLoss(DataLossReason::DATA_LOSS_OVERWRITE);
        }
        if (PERFETTO_UNLIKELY(c->flags & kChunkWriterAbortAfter)) {
          seq->AddDataLoss(DataLossReason::DATA_LOSS_WRITER_ABORT);
        }

        EraseFrontChunk(seq);
        if (PERFETTO_LIKELY(is_target))
          break;
      }
    }

    PERFETTO_DCHECK(chunk->is_padding());
  }

  // If the last erased chunk extended past |clear_end|, fill the leftover tail
  // with a padding chunk so buffer-order walks stay contiguous.
  if (last_chunk_end > clear_end) {
    PERFETTO_DCHECK(last_chunk_end - clear_end >= sizeof(TBChunk));
    TBChunk* pad_chunk =
        CreateTBChunk(clear_end, last_chunk_end - clear_end - sizeof(TBChunk));
    stats_.set_padding_bytes_written(stats_.padding_bytes_written() +
                                     pad_chunk->outer_size());
  }
}

bool TraceBufferV2::TryPatchChunkContents(ProducerID producer_id,
                                          WriterID writer_id,
                                          ChunkID chunk_id,
                                          const Patch* patches,
                                          size_t patches_size,
                                          bool other_patches_pending) {
  PERFETTO_CHECK(!read_only_);

  ProducerAndWriterID seq_key = MkProducerAndWriterID(producer_id, writer_id);
  SequenceState* seq = sequence_states_.Find(seq_key);
  if (!seq || seq->is_smb_v2) {
    stats_.set_patches_failed(stats_.patches_failed() + 1);
    return false;
  }

  // We have to do a linear search to find the chunk to patch. In the majority
  // of cases the chunk to patch is one of the last ones committed, so we walk
  // the list backwards.
  auto& chunk_list = seq->chunks;
  TBChunk* chunk = nullptr;
  for (auto it = chunk_list.rbegin(); it != chunk_list.rend(); ++it) {
    TBChunk* it_chunk = GetTBChunkAt(*it);
    if (it_chunk->chunk_id == chunk_id) {
      chunk = it_chunk;
      break;
    }
  }

  if (chunk == nullptr) {
    // A late patch can target a chunk already read or evicted. Only count
    // missing chunks newer than the last consumed chunk, or with no history.
    if (!seq->last_chunk_consumed.has_value() ||
        ChunkIdCompare(chunk_id, seq->last_chunk_consumed->chunk_id) > 0) {
      stats_.set_patches_failed(stats_.patches_failed() + 1);
    }
    return false;
  }

  size_t payload_size = chunk->payload_size;

  static_assert(Patch::kSize == SharedMemoryABI::kPacketHeaderSize,
                "Patch::kSize out of sync with SharedMemoryABI");

  for (size_t i = 0; i < patches_size; i++) {
    const size_t offset_untrusted = patches[i].offset_untrusted;
    if (payload_size < Patch::kSize ||
        offset_untrusted > payload_size - Patch::kSize) {
      // Either the IPC was so slow and in the meantime the writer managed to
      // wrap over |chunk_id| or the producer sent a malicious IPC.
      stats_.set_patches_failed(stats_.patches_failed() + 1);
      return false;
    }
    PERFETTO_DCHECK(offset_untrusted >= payload_size - chunk->payload_avail);
    TRACE_BUFFER_V2_DLOG("PatchChunk {%" PRIu32 ",%" PRIu32
                         ",%u} size=%zu @ %zu with {%02x %02x %02x %02x}",
                         producer_id, writer_id, chunk_id,
                         size_t(chunk->payload_size), offset_untrusted,
                         patches[i].data[0], patches[i].data[1],
                         patches[i].data[2], patches[i].data[3]);
    uint8_t* dst = chunk->fragments_begin() + offset_untrusted;
    memcpy(dst, &patches[i].data[0], Patch::kSize);
    chunk->flags |= kChunkSlowEvict;
  }
  TRACE_BUFFER_V2_DLOG(
      "Chunk raw (after patch): %s",
      base::HexDump(chunk->fragments_begin(), chunk->payload_size).c_str());
  stats_.set_patches_succeeded(stats_.patches_succeeded() + patches_size);
  if (!other_patches_pending) {
    chunk->flags &= ~kChunkNeedsPatch;
  }
  return true;
}

void TraceBufferV2::StopAcceptingWrites() {
  PERFETTO_DCHECK(overwrite_policy_ == kDiscard);
  discard_writes_ = true;
  TRACE_BUFFER_V2_DLOG("  stopping writes");
}

// We have to defer the deletion of SequenceState outside of
// ReadNextTracePacket() calls, as that caches SequenceState* pointers in
// chunk_seq_reader_. This is called only at the end of CopyChunkUntrusted()
// and CopyChunkV2Untrusted().
void TraceBufferV2::MaybePruneSequences() {
  if (!sequence_states_.MaybePrune())
    return;

  // This is not really required in the current implementation and is here just
  // to spot bugs while refactoring the code in future. This function is
  // called only by writes, but the chunk_seq_reader_ (which can
  // hold onto a SequenceState* pointer) is reset by every BeginRead() call.
  // By design BeginRead()/ReadNextTracePacket() cannot overlap with writes.
  chunk_seq_reader_.reset();
}

std::unique_ptr<TraceBuffer> TraceBufferV2::CloneReadOnly() const {
  std::unique_ptr<TraceBufferV2> buf(new TraceBufferV2(CloneCtor(), *this));
  if (!buf->data_.IsValid())
    return nullptr;  // PagedMemory::Allocate() failed. We are out of memory.
  return buf;
}

TraceBufferProtoVms* TraceBufferV2::protovms() {
  return &protovms_;
}

size_t TraceBufferV2::GetMemoryUsageBytes() const {
  return size() + protovms_.GetMemoryUsageBytes();
}

TraceBufferV2::TraceBufferV2(CloneCtor, const TraceBufferV2& src)
    : overwrite_policy_(src.overwrite_policy_),
      sequence_states_(src.sequence_states_),
      read_generation_(src.read_generation_),
      read_only_(true),
      discard_writes_(src.discard_writes_) {
  if (!Initialize(src.data_.size()))
    return;  // TraceBufferV2::Clone() will check |data_| and return nullptr.

  // The assignments below must be done after Initialize().

  data_.EnsureCommitted(src.used_size_);
  memcpy(data_.Get(), src.data_.Get(), src.used_size_);
  used_size_ = src.used_size_;
  has_data_ = src.has_data_;
  wr_ = src.wr_;

  stats_ = src.stats_;
  stats_.set_bytes_read(0);
  stats_.set_chunks_read(0);
  stats_.set_readaheads_failed(0);
  stats_.set_readaheads_succeeded(0);

  // Finally copy over the WriterStats map.
  // WriterStats must be copied because EmitTraceProvenance() derives the
  // producer->sequence mapping from it, until b/568173038 is addressed.
  writer_stats_ = src.writer_stats_;

  protovms_.CloneReadOnlyFrom(src.protovms_);
}

void TraceBufferV2::DumpForTesting() {
  PERFETTO_DLOG(
      "------------------- DUMP BEGIN ------------------------------");
  PERFETTO_DLOG("wr=%zu, size=%zu, used_size=%zu", wr_, size_, used_size_);
  if (chunk_seq_reader_.has_value()) {
    PERFETTO_DLOG("rd=%zu, target=%zu", OffsetOf(chunk_seq_reader_->iter()),
                  OffsetOf(chunk_seq_reader_->end()));
  } else {
    PERFETTO_DLOG("rd=invalid");
  }
  for (size_t rd = 0; rd < size_;) {
    TBChunk* c = GetTBChunkAtUnchecked(rd);
    bool checksum_valid = c->IsChecksumValid(rd);
    if (checksum_valid) {
      PERFETTO_DLOG(
          "[%06zu-%06zu] size=%05u(%05u) id=%05u pr_wr=%08x flags=%08x", rd,
          rd + c->outer_size(), c->payload_size,
          static_cast<unsigned>(c->payload_size - c->payload_avail),
          c->chunk_id, c->pri_wri_id, c->flags);
      rd += c->outer_size();
      continue;
    }
    size_t zero_start = rd;
    // Count zeros.
    for (; rd < size_ && begin()[rd] == 0; rd++) {
    }
    PERFETTO_DLOG("%zu zeros, %zu left", rd - zero_start, size_ - rd);
    break;
  }
  PERFETTO_DLOG("------------------------------------------------------------");
}

}  // namespace perfetto
