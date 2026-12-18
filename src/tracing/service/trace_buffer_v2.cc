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
#include <cstring>
#include <memory>
#include <type_traits>

#include "perfetto/base/compiler.h"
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

// Slow path of ParseFragHeader() for uncommon header encodings. Kept out of
// line (and returning by value, so |out_value| doesn't escape) to keep the
// register pressure of the generic varint loop away from the fast path.
struct FragHeader {
  uint64_t size;
  uint8_t hdr_size;
};
PERFETTO_NO_INLINE FragHeader ParseFragHeaderSlow(const uint8_t* begin,
                                                  const uint8_t* end) {
  FragHeader res{};
  const uint8_t* pos = ParseVarInt(begin, end, &res.size);
  res.hdr_size = static_cast<uint8_t>(pos - begin);
  return res;
}

// Parses the varint fragment header at |begin| and returns its size in bytes.
// Semantically identical to ParseVarInt(begin, end, out_value), including
// malformed inputs (too long, or truncated at |end|), for which it returns 0
// and sets |out_value| = 0. It has fast paths for the two common encodings:
// - 4-byte redundant varint: TraceWriterImpl reserves kPacketHeaderSize (4)
//   bytes for each fragment header and backfills it via WriteRedundantVarInt.
// - 1-byte varint (small fragments written by other producers, e.g. tests).
// Anything else falls back to the generic byte loop.
PERFETTO_ALWAYS_INLINE inline uint8_t ParseFragHeader(const uint8_t* begin,
                                                      const uint8_t* end,
                                                      uint64_t* out_value) {
  static_assert(SharedMemoryABI::kPacketHeaderSize == 4, "Fix the fast path");
  if (PERFETTO_LIKELY(end - begin >= 4)) {
    uint32_t w;
    memcpy(&w, begin, sizeof(w));
    w = base::LEToHost(w);  // Byte 0 of the varint is now in the low 8 bits.
    // 4-byte varint: bytes 0-2 have the continuation bit set, byte 3 doesn't.
    if (PERFETTO_LIKELY((w & 0x80808080u) == 0x00808080u)) {
      // Pack the 7-bit groups pairwise: first into two 14-bit halves, then
      // into the final 28-bit value.
      uint32_t x = (w & 0x007F007Fu) | ((w >> 1) & 0x3F803F80u);
      *out_value = (x & 0x3FFFu) | ((x >> 2) & 0x0FFFC000u);
      return 4;
    }
  }
  if (PERFETTO_LIKELY(begin < end && !(*begin & 0x80))) {
    *out_value = *begin;
    return 1;
  }
  FragHeader res = ParseFragHeaderSlow(begin, end);
  *out_value = res.size;
  return res.hdr_size;
}

// Controls how much spare capacity compaction retains so later writes can
// reuse pages and avoid page faults.
constexpr size_t kSpareCapacityDivisor = 4;

}  // namespace.

namespace internal {

// +---------------------------------------------------------------------------+
// | FragIterator                                                              |
// +---------------------------------------------------------------------------+

FragIterator::FragIterator(const uint8_t* begin,
                           size_t size,
                           size_t next_frag_off,
                           uint8_t flags)
    : chunk_begin_(begin),
      chunk_end_(begin + size),
      next_hdr_(begin + next_frag_off),
      first_frag_type_((flags & kFirstPacketContFromPrevChunk) ? Frag::kFragEnd
                                                               : 0),
      last_frag_type_((flags & kLastPacketContOnNextChunk) ? Frag::kFragBegin
                                                           : 0) {
  PERFETTO_DCHECK(next_frag_off <= size);
  // NextFragmentInChunk() relies on this. See the kPacketSizeDropPacket check.
  PERFETTO_DCHECK(size <= TBChunk::kMaxSize);
}

FragIterator::FragIterator(TBChunk* chunk)
    : FragIterator(chunk->fragments_begin(),
                   chunk->payload_size,
                   chunk->unread_payload_off(),
                   chunk->flags) {}

FragIterator::FragIterator(const uint8_t* begin, size_t size, uint8_t flags)
    : FragIterator(begin, size, 0, flags) {}

PERFETTO_ALWAYS_INLINE bool FragIterator::NextFragmentInChunk(Frag* frag) {
  // This function must always visit all the fragments without ever returning
  // early. If some early return is needed, it must be done by the caller.
  PERFETTO_DCHECK(next_hdr_ <= chunk_end_);
  const uint8_t* hdr_begin = next_hdr_;
  if (hdr_begin >= chunk_end_)
    return false;

  // The structure of a fragment is the following:
  // [ varint header ] [ payload                       ]
  // frag_begin:  points at the beginning of the payload.
  // hdr_size     is the size in bytes of the varint header (1 or more bytes).
  // frag_size    is the size of the payload, without counting the header.
  // The fragment header is just a varint stating its size.
  uint64_t frag_size_u64 = 0;
  uint8_t hdr_size = ParseFragHeader(hdr_begin, chunk_end_, &frag_size_u64);
  const uint8_t* frag_begin = hdr_begin + hdr_size;

  // If the varint header is too long (e.g. ff ff .. ff) or truncated at the
  // end of the chunk, ParseFragHeader() returns 0.
  if (PERFETTO_UNLIKELY(hdr_size == 0)) {
    chunk_corrupted_ = true;
    return false;
  }

  // We don't need to do anything special about padding chunks, because their
  // payload_avail is always 0. We naturally return false on the check below.
  if (PERFETTO_UNLIKELY(frag_size_u64 >
                        static_cast<size_t>(chunk_end_ - frag_begin))) {
    // In BufferExhaustedPolicy::kDrop mode, Since Android R, TraceWriter may
    // abort a fragmented packet by writing an invalid size in the last
    // fragment's header. We should handle this case without recording an ABI
    // violation. kPacketSizeDropPacket is larger than any chunk (see the
    // static_assert below), so checking it only here, when the size is out of
    // bounds, keeps it off the hot path.
    static_assert(SharedMemoryABI::kPacketSizeDropPacket > TBChunk::kMaxSize);
    if (frag_size_u64 == SharedMemoryABI::kPacketSizeDropPacket) {
      trace_writer_data_drop_ = true;
    } else {
      chunk_corrupted_ = true;
    }
    return false;
  }

  uint16_t frag_size = static_cast<uint16_t>(frag_size_u64);
  next_hdr_ = frag_begin + frag_size;

  // Only the first and the last fragment of the chunk can be anything other
  // than kFragWholePacket. Keeping the common (middle fragment) case a
  // constant allows the callers' switch on the type to be folded away.
  uint8_t frag_type = Frag::kFragWholePacket;
  if (PERFETTO_UNLIKELY(hdr_begin == chunk_begin_)) {
    frag_type = first_frag_type_;
    if (next_hdr_ >= chunk_end_)
      frag_type |= last_frag_type_;
  } else if (PERFETTO_UNLIKELY(next_hdr_ >= chunk_end_)) {
    frag_type = last_frag_type_;
  }

  frag->begin = frag_begin;
  frag->type = static_cast<Frag::FragType>(frag_type);
  frag->hdr_size = hdr_size;
  frag->size = frag_size;
  return true;
}

// +---------------------------------------------------------------------------+
// | ChunkSeqIterator                                                          |
// +---------------------------------------------------------------------------+

// Inlined into the ChunkSeqReader ctor, which runs once per chunk overwritten.
PERFETTO_ALWAYS_INLINE ChunkSeqIterator::ChunkSeqIterator(
    TraceBufferV2* buf,
    SequenceState* seq,
    TBChunk* validated_chunk)
    : buf_(buf), seq_(seq) {
  auto& chunk_list = seq_->chunks;
  PERFETTO_CHECK(!chunk_list.empty());
  size_t first_off = *chunk_list.begin();
  // In the common case of in-order chunks, the first chunk of the sequence is
  // the one the caller has just validated.
  TBChunk* first_chunk_of_seq = buf->OffsetOf(validated_chunk) == first_off
                                    ? validated_chunk
                                    : buf->GetTBChunkAt(first_off);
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
  size_t chunk_off = buf_->OffsetOf(chunk_);
  TRACE_BUFFER_V2_DLOG("EraseChunk() id=%u off=%zu", chunk_->chunk_id,
                       chunk_off);
  const bool was_incomplete = chunk_->flags & kChunkIncomplete;
  seq_->last_chunk_consumed = SequenceState::ConsumedChunkInfo{
      chunk_->chunk_id, chunk_->payload_size, was_incomplete};

  auto& chunk_list = seq_->chunks;

  // At the time of writing we only support erasing the first chunk of the
  // sequence. Erasing from the middle is possible but requires more efforts
  // to keep in sync the SequenceState.chunks with our list_idx_.
  PERFETTO_CHECK(list_idx_ == 0 && *chunk_list.begin() == chunk_off);
  chunk_list.pop_front();

  // list_idx_ points to the current index, but we just deleted it.
  // Point it to -1, so the next time that is incremented it goes back to the
  // 0th element, which is the one after the one being deleted.
  list_idx_ = static_cast<size_t>(-1);

  // Turn the chunk into a padding chunk by zeroing all its fields except
  // |size|, |payload_size| and |checksum|. Since neither the offset nor the
  // size change, the (valid) checksum stays the same. This is equivalent to
  // a CreateTBChunk(chunk_off, chunk->size) that preserves payload_size.
  PERFETTO_DCHECK(chunk_->IsChecksumValid(chunk_off));
  chunk_->chunk_id = 0;
  chunk_->pri_wri_id = 0;
  chunk_->payload_avail = 0;
  chunk_->flags = 0;

  // NOTE Stats are NOT updated here. The right place to update stat is in the
  // callers, specifically DeleteNextChunksFor (when we overwrite) and
  // ConsumeFragment (when we read).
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
      seq_iter_(buf, seq_, end_chunk),
      iter_(seq_iter_.chunk()),  // Points to the first chunk of the sequence.
      frag_iter_(iter_) {
  PERFETTO_DCHECK(!iter_->is_padding());
  TRACE_BUFFER_V2_DLOG("ChunkSeqReader() last_id=%u iter_=%u end_=%u",
                       seq_->last_chunk_consumed.has_value()
                           ? seq_->last_chunk_consumed->chunk_id
                           : 0,
                       iter_->chunk_id, end_->chunk_id);

  ReportReadGapBeforeChunk();
}

void ChunkSeqReader::ReportReadGapBeforeChunk() {
  // Skip the gap check in these three cases.
  // 1) SMB v2 chunks have no ChunkID and use kChunkLossBefore instead.
  // 2) We already consumed payload from this chunk, so a new reader must not
  //    report the same gap again.
  // 3) There is no last_chunk_consumed, so we have no previous ChunkID to
  //    compare with iter_->chunk_id.
  if (seq_->is_smb_v2 || iter_->unread_payload_off() != 0 ||
      !seq_->last_chunk_consumed.has_value()) {
    return;
  }

  const auto& last = *seq_->last_chunk_consumed;
  // If an incomplete chunk was evicted, CopyChunkUntrusted() accepts it again
  // when it has more payload. It keeps the same chunk_id, so we must not
  // report a gap here.
  bool readmit = last.was_incomplete && iter_->chunk_id == last.chunk_id;
  if (!readmit && iter_->chunk_id != last.chunk_id + 1) {
    seq_->AddDataLoss(DataLossReason::DATA_LOSS_READ_GAP);
  }
}

void ChunkSeqReader::ReportChunkLossBefore() {
  if (PERFETTO_UNLIKELY(iter_->flags & kChunkLossBefore)) {
    seq_->AddDataLoss(DataLossReason::DATA_LOSS_READ_GAP);
    iter_->flags &= static_cast<uint8_t>(~kChunkLossBefore);
  }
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

  // Report an SMB v2 gap when we reach the chunk after it. Clear the flag so
  // later packets in this chunk do not report the same gap again. The flag is
  // set only when a chunk is created, so it is enough to check it on entry and
  // when moving onto the next chunk below, not for every fragment.
  ReportChunkLossBefore();

  // Set when the fast-forward at the end of the loop has consumed a kFragBegin
  // fragment, so that the next iteration does the readahead for it.
  bool pending_readahead = false;

  // It is very important that this loop terminates only after having visited
  // all the fragments of all the chunks in the sequence up to `end_` (which is
  // the chunk passed initially to the ChunkSeqReader's ctor).
  // This is because this class is used both while doing readbacks and,
  // importantly, in DeleteNextChunksFor() when overwriting.
  for (;;) {
    Frag frag;
    if (frag_iter_.NextFragmentInChunk(&frag)) {
      // Handled by the switch below.
    } else if (PERFETTO_UNLIKELY(pending_readahead)) {
      // Do the readahead as if we had just tokenized the kFragBegin. Its null
      // |begin| tells ReassembleFragmentedPacket() that it's consumed already.
      pending_readahead = false;
      frag.type = Frag::kFragBegin;
    } else {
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
      ReportReadGapBeforeChunk();
      ReportChunkLossBefore();
      continue;
    }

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
        has_consumed_packets_ = true;
        if (!out_packet)
          break;  // Nobody wants the packet: keep going (see header).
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
        // Pass a Frag rebuilt field-by-field rather than `frag` itself: this
        // keeps `frag` in scalar registers in the hot path above (passing it
        // either by pointer or as a copy makes clang spill / repack it).
        auto reassembly = ReassembleFragmentedPacket(
            out_packet, Frag{frag.begin, frag.type, frag.hdr_size, frag.size});
        if (reassembly.result == FragReassemblyResult::kSuccess) {
          buf_->stats_.set_readaheads_succeeded(
              buf_->stats_.readaheads_succeeded() + 1);

          // We found and consumed all the fragments for the packet.
          // On the next iteration (or ReadNextTracePacket() call),
          // NextFragmentInChunk() will return false (because, modulo client
          // bugs, the kFragBegin here is the last fragment of the chunk). That
          // code branch above will erase the chunk and continue with the next
          // chunk (either in buffer or sequence order).
          has_consumed_packets_ = true;
          if (!out_packet)
            continue;  // Nobody wants the packet: keep going (see header).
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
        // The continue below will go on with the next chunk in sequence, if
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
        // A kFragBegin is always the last fragment of the chunk, so there is
        // nothing to fast-forward (below) after it.
        continue;
    }  // switch(frag.type)

    // Fast-forward: when erasing without |out_packet| (overwriting without
    // ProtoVM) nobody needs the packets. Once the first fragment of the chunk
    // has been handled above (only that one can be an orphan continuation),
    // consume the rest of the chunk in one go, without tokenizing it. The
    // readahead doesn't need it either: the continuation of the last packet
    // is at the start of the next chunks. We can't tell whether the skipped
    // fragments hold only empty packets, so we assume they don't.
    if (!out_packet && mode_ == kEraseMode && iter_->payload_avail > 0) {
      PERFETTO_DCHECK(frag_iter_.next_frag_off() ==
                      iter_->unread_payload_off());
      frag_iter_.SkipToEnd();
      ConsumePayload(iter_, iter_->payload_avail);
      has_consumed_packets_ = true;
      pending_readahead = iter_->flags & kLastPacketContOnNextChunk;
    }
  }  // for(;;)
}

void ChunkSeqReader::ConsumeFragment(TBChunk* chunk, Frag* frag) {
  // We must consume fragments in order (and no more than once).
  uintptr_t payload_addr = reinterpret_cast<uintptr_t>(frag->begin);
  uintptr_t chunk_addr = reinterpret_cast<uintptr_t>(chunk->fragments_begin());
  PERFETTO_DCHECK(payload_addr > chunk_addr);
  uintptr_t payload_off = payload_addr - chunk_addr;
  PERFETTO_DCHECK(payload_off == chunk->unread_payload_off() + frag->hdr_size);

  ConsumePayload(chunk, frag->size_with_header());
}

void ChunkSeqReader::ConsumePayload(TBChunk* chunk, uint16_t size) {
  PERFETTO_DCHECK(chunk->payload_avail >= size);
  chunk->payload_avail -= size;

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
// the fragments. If there isn't enough data, leaves the fragments untouched
// in kReadMode and consumes them in kEraseMode.
// If |initial_frag|.begin is nullptr, the initial fragment has been consumed
// already by the fast-forward in ReadNextPacketInSeqOrder().
ChunkSeqReader::FragReassemblyOutcome
ChunkSeqReader::ReassembleFragmentedPacket(TracePacket* out_packet,
                                           Frag initial_frag) {
  PERFETTO_DCHECK(initial_frag.type == Frag::kFragBegin);
  TBChunk* initial_chunk = seq_iter_.chunk();

  // In kEraseMode every outcome (kSuccess, kDataLoss, kNotEnoughData) consumes
  // all the fragments visited. We need to remember the fragments in |frags|
  // only to: (1) decide whether to consume them once the outcome is known
  // (kReadMode); (2) add them to |out_packet| on success. When erasing without
  // |out_packet| (the common overwrite case, no ProtoVM) we consume each
  // fragment as soon as we visit it instead. This avoids filling |frags|, and
  // spilling it to the heap for packets that span more than 8 chunks.
  const bool consume_now = mode_ == kEraseMode && !out_packet;
  struct FragAndChunk {
    FragAndChunk(Frag f, TBChunk* c) : frag(std::move(f)), chunk(c) {}
    Frag frag;
    TBChunk* chunk;
  };
  base::SmallVector<FragAndChunk, 8> frags;
  auto visit_frag = [&](Frag* frag, TBChunk* chunk) {
    if (consume_now) {
      ConsumeFragment(chunk, frag);
    } else {
      frags.emplace_back(*frag, chunk);
    }
  };
  PERFETTO_DCHECK(initial_frag.begin || consume_now);
  if (initial_frag.begin)
    visit_frag(&initial_frag, initial_chunk);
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
    Frag frag;
    if (!frag_iter.NextFragmentInChunk(&frag)) {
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

    const auto& frag_type = frag.type;
    if (frag_type == Frag::kFragContinue) {
      visit_frag(&frag, next_chunk);
      continue;
    }
    if (frag_type == Frag::kFragEnd) {
      visit_frag(&frag, next_chunk);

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

  // Nothing left to do if we consumed the fragments as we visited them.
  PERFETTO_DCHECK(!consume_now || frags.empty());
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

  // A TBChunk can't hold more than kMaxSize bytes and SMB chunks are smaller
  // than that (kMaxPageSize). FragIterator relies on this too (see the
  // kPacketSizeDropPacket check in NextFragmentInChunk()).
  if (PERFETTO_UNLIKELY(src_size > TBChunk::kMaxSize)) {
    stats_.set_abi_violations(stats_.abi_violations() + 1);
    PERFETTO_DCHECK(suppress_client_dchecks_for_testing_);
    return;
  }

  // Compute the SUM(frags.size).
  size_t all_frags_size = 0;
  internal::FragIterator frag_iter(src, src_size, chunk_flags);
  for (uint16_t frag_idx = 0; frag_idx < num_fragments; frag_idx++) {
    Frag f;
    if (!frag_iter.NextFragmentInChunk(&f)) {
      // Either we found less fragments than what the header said, or some
      // fragment is out of bounds. The exception is a TraceWriter that
      // deliberately aborted the packet (kPacketSizeDropPacket), which is not
      // an ABI violation and is reported via DATA_LOSS_WRITER_ABORT.
      if (!frag_iter.trace_writer_data_drop()) {
        stats_.set_abi_violations(stats_.abi_violations() + 1);
        PERFETTO_DCHECK(suppress_client_dchecks_for_testing_);
      }
      break;
    }
    all_frags_size += f.size_with_header();
    TRACE_BUFFER_V2_DLOG("  Frag %u: %p - %p", frag_idx,
                         static_cast<const void*>(f.begin),
                         static_cast<const void*>(f.begin + f.size));
  }
  const bool trace_writer_data_drop = frag_iter.trace_writer_data_drop();
  if (PERFETTO_UNLIKELY(trace_writer_data_drop)) {
    chunk_flags |= kChunkWriterAbortAfter;
  }

  PERFETTO_CHECK(all_frags_size <= src_size);
  const uint16_t all_frags_size_u16 = static_cast<uint16_t>(all_frags_size);

  // Make space in the buffer for the chunk we are about to copy.

  // If the chunk is incomplete (due to scraping), we want to reserve the
  // whole chunk space in the buffer, to allow later re-commits that will
  // increase the payload size.
  size_t tbchunk_size = chunk_complete ? all_frags_size : src_size;
  const size_t tbchunk_outer_size = TBChunk::OuterSize(tbchunk_size);

  if (PERFETTO_UNLIKELY(tbchunk_outer_size > size_)) {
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
  if (seq->is_smb_v2) {
    stats_.set_abi_violations(stats_.abi_violations() + 1);
    return;
  }

  // Don't allow re-commit of chunks that have been consumed already, unless
  // the chunk was evicted while incomplete (scraped) and the new commit has
  // strictly more payload. In that case we re-admit it so the previously-
  // dropped fragments can be recovered. Keep this acceptance condition in
  // sync with the re-admit branch of the gap check in ChunkSeqReader's ctor.
  //
  // When re-admitting, |previously_consumed_payload| records how many payload
  // bytes were already consumed before eviction, so we can skip them below.
  uint16_t previously_consumed_payload = 0;
  if (seq->last_chunk_consumed.has_value()) {
    int cmp = ChunkIdCompare(chunk_id, seq->last_chunk_consumed->chunk_id);
    if (cmp == 0 && seq->last_chunk_consumed->was_incomplete &&
        seq->last_chunk_consumed->payload_size < all_frags_size) {
      previously_consumed_payload = seq->last_chunk_consumed->payload_size;
      TRACE_BUFFER_V2_DLOG("  Re-admitting chunk %u (prev_payload=%u)",
                           chunk_id, previously_consumed_payload);
    } else if (cmp <= 0) {
      // Older or same chunk with no new data to recover.
      // A scrape can copy a completed chunk before its commit arrives.
      // TBv3 bundling or a standalone read can consume that copy first.
      stats_.set_chunks_discarded(stats_.chunks_discarded() + 1);
      return;
    }
  }

  // Find the insert position in the SequenceState's chunk list. We iterate the
  // list in reverse order as in the majority of cases chunks arrive naturally
  // in order. SMB scraping is really the only thing that might commit chunks
  // slightly out of order.
  //
  // This search runs BEFORE the wrap path / DeleteNextChunksFor below: a
  // re-commit must be handled in place, and the eviction below could
  // otherwise destroy the chunk we'd want to rewrite (silent duplication
  // when the consumer has already drained an incomplete copy).
  auto& chunk_list = seq->chunks;
  size_t chunk_list_size_before_remove = chunk_list.size();

  using InsIter = base::CircularQueue<size_t>::ReverseIterator;
  auto compute_insert_position = [&]() -> std::pair<InsIter, TBChunk*> const {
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

  auto [insert_pos, recommit_chunk] = compute_insert_position();

  // The common case: the chunk goes after all the others in the sequence.
  // This stays true if chunks are removed below, because removals only happen
  // at the front of the list (see EraseCurrentChunk()).
  const bool append_to_seq = insert_pos == chunk_list.rbegin();

  // In the case of a re-commit we don't need to create a new chunk, we just
  // want to overwrite the existing one.
  if (PERFETTO_UNLIKELY(recommit_chunk)) {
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

    // Any re-commit with new fragments, whether the producer's final commit or
    // a later scrape of the same still-open chunk.
    const bool commit_adds_new_data =
        all_frags_size > recommit_chunk->payload_size;

    // EraseCurrentChunk() only supports the first chunk of a sequence. Later
    // chunks may stay physically ahead of the relocated one, which is fine:
    // reads follow chunk_list, which is ordered by ChunkID and not by offset.
    const bool copy_is_first_chunk_of_seq =
        *chunk_list.begin() == OffsetOf(recommit_chunk);

    // Only a ring buffer laps, so only there can the stale copy be overwritten.
    // On kDiscard, routing the commit through the write path below could also
    // hit the end of the buffer, dropping the very fragments we are recovering
    // and sealing the buffer for good.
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
      if (PERFETTO_UNLIKELY(trace_writer_data_drop))
        recommit_chunk->flags |= kChunkWriterAbortAfter;
      if (all_frags_size == recommit_chunk->payload_size) {
        TRACE_BUFFER_V2_DLOG("  skipping recommit of identical chunk");
        return;
      }
      uint16_t payload_consumed =
          recommit_chunk->payload_size - recommit_chunk->payload_avail;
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
    internal::ChunkSeqIterator(this, seq, recommit_chunk).EraseCurrentChunk();
  }  // if (recommit_chunk)

  if (!MakeSpaceToWrite(tbchunk_outer_size))
    return;

  // |insert_pos| is invalid if any chunk was removed from this sequence since
  // it was computed: either by MakeSpaceToWrite() above, or by the
  // relocation erase. This doesn't matter if |append_to_seq|.
  // Why don't we compute the insert_pos here? Because we also need to check
  // for re-commits (which are rare, but possible) and don't want to iterate
  // over the chunk list twice in most cases.
  if (PERFETTO_UNLIKELY(!append_to_seq &&
                        chunk_list.size() != chunk_list_size_before_remove)) {
    std::tie(insert_pos, std::ignore) = compute_insert_position();
  }

  TBChunk* tbchunk = CreateTBChunk(wr_, tbchunk_size);
  tbchunk->payload_size = all_frags_size_u16;
  // Either 0 (normal write) or strictly less (re-admission).
  PERFETTO_DCHECK(previously_consumed_payload == 0 ||
                  previously_consumed_payload < all_frags_size_u16);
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
  if (PERFETTO_LIKELY(append_to_seq)) {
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
  for (size_t i = 0; i < num_fragments; i++) {
    const size_t frag_size = fragments[i].size;
    if ((frag_size && !fragments[i].data) || frag_size > TBChunk::kMaxSize)
      return reject_abi_violation();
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

void TraceBufferV2::CrashOnInvalidChunk(size_t off) {
  TBChunk* tbchunk = GetTBChunkAtUnchecked(off);
  PERFETTO_CHECK(tbchunk->outer_size() <= (size_ - off));
  PERFETTO_CHECK(tbchunk->IsChecksumValid(off));
  PERFETTO_FATAL("Unreachable: invalid chunk @ %zu", off);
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

// Deletes (by marking the record invalid and removing form the index) all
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

  // This loop erases all the existing chunks in the clear range.
  // Erasing a chunk turns it into a padding chunk of the same size (see
  // EraseCurrentChunk()), so the chunk boundaries in the range don't change
  // while we iterate. After the loop, |next_off| is the end of the last chunk
  // visited (or 0 if none was visited).
  size_t next_off = 0;
  for (size_t off = wr_; off < clear_end; off = next_off) {
    if (PERFETTO_UNLIKELY(off >= used_size_)) {
      // This happens on the first round of writing, or after MaybeCompact()
      // shrinks |used_size_|, when there are no chunks in this range.
      // There is nothing to delete here, easy.
      break;
    }
    TBChunk* chunk = GetTBChunkAt(off);
    const auto chunk_outer_size = chunk->outer_size();
    next_off = off + chunk_outer_size;
    if (chunk->is_padding()) {
      stats_.set_padding_bytes_cleared(stats_.padding_bytes_cleared() +
                                       chunk_outer_size);
      continue;
    }
    // Reads all the packets up to the current chunk:
    // If there are chunks prior to this (due to OOO) reads first those
    // If the last fragment continues in the next chunk, reads that as well
    // (but then stops and doesn't read fully the subsequent chunk).
    ChunkSeqReader csr(this, chunk, ChunkSeqReader::kEraseMode);
    for (;;) {
      // If we have ProtoVMs, we need to readout each packet and pass to
      // protovm. If not, we still need to do reads, but without having to
      // accumulated data in a packet. With a nullptr packet, a single
      // ReadNextPacketInSeqOrder() call consumes all the packets up to |chunk|
      // and returns false.
      TracePacket* maybe_packet = nullptr;
      if (!protovms_.empty() && !csr.seq()->is_smb_v2) {
        overwritten_packet_.Clear();
        maybe_packet = &overwritten_packet_;
      }
      if (!csr.ReadNextPacketInSeqOrder(maybe_packet)) {
        break;
      }
      PERFETTO_DCHECK(maybe_packet);
      protovms_.MaybeProcessOverwrittenPacket(
          *maybe_packet, csr.seq()->properties.producer_id_trusted);
    }

    // In future this branch should become "&& !protovm_has_consumed_packet"
    // We shouldn't report a data loss if ProtoVM merged the outgoing packet.
    if (csr.has_consumed_packets()) {
      csr.seq()->AddDataLoss(DataLossReason::DATA_LOSS_OVERWRITE);
    }

    // ChunkSeqReader(kEraseMode) must delete the chunk once
    // ReadNextPacketInSeqOrder() returns false.
    PERFETTO_DCHECK(chunk->is_padding());
  }

  // If the last chunk erased above straddles |clear_end|, create a zero
  // padding chunk for its remainder after |clear_end|.
  if (next_off > clear_end) {
    PERFETTO_DCHECK(next_off - clear_end >= sizeof(TBChunk));
    TBChunk* pad_chunk =
        CreateTBChunk(clear_end, next_off - clear_end - sizeof(TBChunk));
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
