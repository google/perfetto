/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "src/tracing/service/proto_group_rewriter.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <memory>
#include <utility>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/protozero/proto_utils.h"
#include "perfetto/public/pb_utils.h"

namespace perfetto::tracing_v2 {
namespace {

namespace pu = ::protozero::proto_utils;

// Reads nonempty slices as one byte stream. At the packet end,
// read_ptr_ equals current_slice_end_.
class SliceCursor {
 public:
  explicit SliceCursor(const Slices& slices)
      : next_slice_(slices.data()),
        slice_list_end_(slices.data() + slices.size()) {
    for (const Slice& slice : slices)
      input_size_ += slice.size;

    LoadNextSlice();
  }

  // Total input bytes across all slices.
  size_t input_size() const { return input_size_; }
  size_t offset() const { return offset_; }
  bool at_end() const { return read_ptr_ == current_slice_end_; }

  // Before this call, at_end() must be false.
  uint8_t PeekByte() const { return *read_ptr_; }

  // Read one varint across slice boundaries. Failure can advance the cursor.
  bool ReadVarInt(uint64_t* value) {
    const uint8_t* next_ptr =
        pu::ParseVarIntFast(read_ptr_, current_slice_end_, value);
    if (PERFETTO_LIKELY(next_ptr)) {
      AdvanceTo(next_ptr);
      return true;
    }

    // No complete varint was found in this slice. If at least 10 bytes
    // remain, reject it: a 64-bit varint must end within 10 bytes.
    if (PERFETTO_UNLIKELY(slice_bytes_left() >=
                          PERFETTO_PB_VARINT_MAX_SIZE_64)) {
      return false;
    }

    // Read one byte at a time across slices.
    // As in ParseVarInt(), only the low bit of the tenth byte contributes.
    uint64_t decoded_value = 0;
    for (uint32_t shift = 0; shift < 64 && !at_end(); shift += 7) {
      const uint8_t byte = *read_ptr_;
      AdvanceTo(read_ptr_ + 1);

      // Place the seven data bits at this byte's bit offset in the value.
      decoded_value |= static_cast<uint64_t>(byte & 0b0111'1111) << shift;

      // A clear high bit marks the last byte of the varint.
      if ((byte & 0b1000'0000) == 0) {
        *value = decoded_value;
        return true;
      }
    }
    return false;
  }

  // Skip bytes across slices. Return false without advancing on truncated
  // input.
  bool Skip(uint64_t num_bytes) {
    if (PERFETTO_LIKELY(num_bytes <= slice_bytes_left())) {
      AdvanceTo(read_ptr_ + num_bytes);
      return true;
    }
    if (num_bytes > input_bytes_left())
      return false;

    CopyOrSkipAcrossSlices(/*dst=*/nullptr, static_cast<size_t>(num_bytes));
    return true;
  }

  // Copy bytes across slices. The input and |dst| must have enough space.
  void CopyTo(uint8_t* dst, size_t num_bytes) {
    PERFETTO_DCHECK(num_bytes <= input_bytes_left());
    if (PERFETTO_LIKELY(num_bytes <= slice_bytes_left())) {
      memcpy(dst, read_ptr_, num_bytes);
      AdvanceTo(read_ptr_ + num_bytes);
      return;
    }
    CopyOrSkipAcrossSlices(dst, num_bytes);
  }

 private:
  size_t input_bytes_left() const { return input_size_ - offset(); }

  size_t slice_bytes_left() const {
    return static_cast<size_t>(current_slice_end_ - read_ptr_);
  }

  // |next_ptr| must be in [read_ptr_, current_slice_end_].
  // At the slice end, select the next slice, if available.
  PERFETTO_ALWAYS_INLINE void AdvanceTo(const uint8_t* next_ptr) {
    PERFETTO_DCHECK(next_ptr >= read_ptr_ && next_ptr <= current_slice_end_);
    offset_ += static_cast<size_t>(next_ptr - read_ptr_);
    read_ptr_ = next_ptr;

    if (PERFETTO_UNLIKELY(read_ptr_ == current_slice_end_))
      LoadNextSlice();
  }

  void LoadNextSlice() {
    if (next_slice_ == slice_list_end_)
      return;

    PERFETTO_DCHECK(next_slice_->size > 0);
    read_ptr_ = static_cast<const uint8_t*>(next_slice_->start);
    current_slice_end_ = read_ptr_ + next_slice_->size;
    ++next_slice_;
  }

  // The caller checks the input size. A null |dst| skips bytes without a copy.
  void CopyOrSkipAcrossSlices(uint8_t* dst, size_t num_bytes) {
    while (num_bytes > 0) {
      const size_t chunk_size = std::min(num_bytes, slice_bytes_left());
      if (dst) {
        memcpy(dst, read_ptr_, chunk_size);
        dst += chunk_size;
      }
      num_bytes -= chunk_size;
      AdvanceTo(read_ptr_ + chunk_size);
    }
  }

  // The next slice to load. read_ptr_ already points into the current slice.
  const Slice* next_slice_;
  const Slice* const slice_list_end_;
  const uint8_t* current_slice_end_ = nullptr;
  const uint8_t* read_ptr_ = nullptr;
  size_t offset_ = 0;
  size_t input_size_ = 0;
};

PERFETTO_NO_INLINE void GrowOutputBuffer(std::unique_ptr<uint8_t[]>* buf,
                                         size_t* capacity,
                                         size_t input_size,
                                         size_t output_size,
                                         size_t required_capacity) {
  size_t new_capacity;
  if (*capacity == 0) {
    // First-allocation heuristic: input size, 1/16 spare for groups that grow,
    // and 64 bytes for length slots reserved before groups close.
    new_capacity = input_size + input_size / 16 + 64;
  } else {
    new_capacity = *capacity * 2;
  }
  new_capacity = std::max(new_capacity, required_capacity);

  std::unique_ptr<uint8_t[]> larger(new uint8_t[new_capacity]);
  if (output_size) {
    memcpy(larger.get(), buf->get(), output_size);
  }
  *buf = std::move(larger);
  *capacity = new_capacity;
}

// Converts group boundaries and copies the input between them.
// BeginGroup() allocates output on the first group and reserves a length slot.
// EndGroup() writes the length and removes 3 slot bytes for short messages.
//
//   Open group:      ... | tag | _ _ _ _ | contents ... |
//   Contents <= 127: ... | tag | length  | contents ... |
//   Contents > 127:  ... | tag | L L L L | contents ... |
//
// Group stack offsets stay valid if the output buffer moves.
class OutputWriter {
 public:
  using GroupLengthOffsets = base::SmallVector<size_t, 128>;

  OutputWriter(const SliceCursor& input_cursor,
               GroupLengthOffsets& group_length_offsets,
               std::unique_ptr<uint8_t[]>* output_buffer,
               size_t* output_capacity)
      : copy_cursor_(input_cursor),
        open_group_length_offsets_(group_length_offsets),
        output_buffer_(output_buffer),
        output_capacity_(output_capacity) {}

  // Convert the start tag. Return false if the group exceeds the nesting limit.
  bool BeginGroup(size_t tag_start_offset, size_t tag_size) {
    if (PERFETTO_UNLIKELY(open_group_length_offsets_.size() >=
                          ProtoGroupRewriter::kMaxNestingDepth)) {
      return false;
    }

    // Copy the input fields before this group's start tag.
    CopyInputUntil(tag_start_offset);

    // Reserve space for the tag and the group's length slot.
    EnsureAdditionalCapacity(tag_size + pu::kMessageLengthFieldSize);

    // Copy the start tag and change its wire type to length-delimited.
    uint8_t* const tag_ptr = output_buffer_->get() + output_size_;
    copy_cursor_.CopyTo(tag_ptr, tag_size);
    // Clear bit 0 to change wire type 3 to 2 while preserving the field ID
    // and continuation bit in the same byte.
    PERFETTO_DCHECK(pu::GetTagFieldType(*tag_ptr) == pu::kWireTypeStartGroup);
    *tag_ptr &= 0b1111'1110;
    output_size_ += tag_size;

    // Save the length slot offset for EndGroup() and leave space for its value.
    open_group_length_offsets_.emplace_back(output_size_);
    output_size_ += pu::kMessageLengthFieldSize;
    return true;
  }

  // Close the innermost group and fill its length slot.
  RewriteResult EndGroup(size_t end_byte_offset) {
    if (PERFETTO_UNLIKELY(!HasOpenGroups()))
      return RewriteResult::kMalformedInput;

    // The group contains output already written and input fields not yet
    // copied. Measure both parts to calculate the final group length.
    const size_t group_length_offset = open_group_length_offsets_.back();
    const size_t group_content_offset =
        group_length_offset + pu::kMessageLengthFieldSize;
    const size_t content_bytes_written = output_size_ - group_content_offset;
    PERFETTO_DCHECK(end_byte_offset >= copy_cursor_.offset());
    const size_t pending_input_size = end_byte_offset - copy_cursor_.offset();

    // Check both sizes before adding them to prevent overflow.
    if (PERFETTO_UNLIKELY(content_bytes_written > pu::kMaxMessageLength))
      return RewriteResult::kGroupTooLarge;
    const size_t max_pending_bytes =
        pu::kMaxMessageLength - content_bytes_written;
    if (PERFETTO_UNLIKELY(pending_input_size > max_pending_bytes)) {
      return RewriteResult::kGroupTooLarge;
    }
    const size_t content_size = content_bytes_written + pending_input_size;

    // Copy the remaining contents and skip the group's end byte.
    CopyInputUntil(end_byte_offset);
    copy_cursor_.Skip(1);

    // CopyInputUntil() can allocate a larger buffer and invalidate old
    // pointers. Use the saved offset to get a pointer into the current buffer.
    uint8_t* const length_ptr = output_buffer_->get() + group_length_offset;

    // Write the final length into the reserved slot.
    if (content_size > pu::kMaxOneByteMessageLength) {
      pu::WriteRedundantVarInt(static_cast<uint32_t>(content_size), length_ptr);
    } else {
      // The length needs only one of the four reserved bytes.
      // Move the contents 3 bytes earlier to close the gap after the length.
      uint8_t* const content_ptr = output_buffer_->get() + group_content_offset;
      memmove(length_ptr + 1, content_ptr, content_size);
      *length_ptr = static_cast<uint8_t>(content_size);
      output_size_ -= (pu::kMessageLengthFieldSize - 1);
    }

    // Remove the closed group from the stack.
    open_group_length_offsets_.pop_back();
    return RewriteResult::kRewritten;
  }

  // Finalize the output after the parser validates and closes all groups.
  size_t Finish() {
    PERFETTO_DCHECK(HasRewrittenGroups() && !HasOpenGroups());

    // Copy any fields after the last group. Input offsets start at zero.
    CopyInputUntil(copy_cursor_.input_size());
    return output_size_;
  }

  bool HasOpenGroups() const { return !open_group_length_offsets_.empty(); }

  // True after the first BeginGroup(). Only BeginGroup() appends bytes, and
  // the buffer itself may already be allocated for scratch reuse.
  bool HasRewrittenGroups() const { return output_size_ > 0; }

 private:
  // Append input bytes before |input_end_offset| to the output.
  // The parser has validated these bytes.
  void CopyInputUntil(size_t input_end_offset) {
    PERFETTO_DCHECK(input_end_offset >= copy_cursor_.offset());
    const size_t bytes_to_copy = input_end_offset - copy_cursor_.offset();
    if (bytes_to_copy == 0)
      return;

    // Reserve space before taking a pointer into the output buffer.
    EnsureAdditionalCapacity(bytes_to_copy);

    // Append the bytes. CopyTo() advances the input cursor.
    copy_cursor_.CopyTo(output_buffer_->get() + output_size_, bytes_to_copy);
    output_size_ += bytes_to_copy;
  }

  // Ensure room for |additional_bytes| after the current output.
  // Buffer growth invalidates pointers into the old buffer.
  void EnsureAdditionalCapacity(size_t additional_bytes) {
    const size_t required_capacity = output_size_ + additional_bytes;
    if (PERFETTO_LIKELY(required_capacity <= *output_capacity_))
      return;
    GrowOutputBuffer(output_buffer_, output_capacity_,
                     copy_cursor_.input_size(), output_size_,
                     required_capacity);
  }

  // Next input byte to copy. The parser can be ahead of this cursor.
  SliceCursor copy_cursor_;
  GroupLengthOffsets& open_group_length_offsets_;
  std::unique_ptr<uint8_t[]>* output_buffer_;
  // Used output bytes, including reserved length slots.
  size_t output_size_ = 0;
  // Allocated bytes in *output_buffer_.
  size_t* output_capacity_;
};

// Parse field boundaries. A 0x04 inside a field value is ordinary data.
RewriteResult RewriteFields(SliceCursor input_cursor, OutputWriter* writer) {
  // A tag value has 32 bits: 29 for the field ID and 3 for the wire type.
  constexpr uint64_t kMaxFieldId = UINT32_MAX >> pu::kFieldTypeNumBits;

  while (!input_cursor.at_end()) {
    // The bare end byte has no field ID. Handle it before tag validation.
    if (input_cursor.PeekByte() == pu::kProtoGroupEndByte) {
      const RewriteResult result = writer->EndGroup(input_cursor.offset());
      PERFETTO_DCHECK(result != RewriteResult::kUnchanged);
      if (PERFETTO_UNLIKELY(result != RewriteResult::kRewritten))
        return result;
      input_cursor.Skip(1);
      continue;
    }

    // Save the start before ReadVarInt() advances past the tag.
    const size_t tag_start_offset = input_cursor.offset();
    uint64_t tag = 0;
    if (PERFETTO_UNLIKELY(!input_cursor.ReadVarInt(&tag)))
      return RewriteResult::kMalformedInput;

    const uint64_t field_id = pu::GetTagFieldId(tag);
    if (PERFETTO_UNLIKELY(field_id == 0 || field_id > kMaxFieldId))
      return RewriteResult::kMalformedInput;

    uint64_t value = 0;
    bool valid = false;
    switch (pu::GetTagFieldType(tag)) {
      case pu::kWireTypeStartGroup:
        valid = writer->BeginGroup(tag_start_offset,
                                   input_cursor.offset() - tag_start_offset);
        break;
      case static_cast<uint32_t>(pu::ProtoWireType::kVarInt):
        valid = input_cursor.ReadVarInt(&value);
        break;
      case static_cast<uint32_t>(pu::ProtoWireType::kFixed64):
        valid = input_cursor.Skip(sizeof(uint64_t));
        break;
      case static_cast<uint32_t>(pu::ProtoWireType::kFixed32):
        valid = input_cursor.Skip(sizeof(uint32_t));
        break;
      case static_cast<uint32_t>(pu::ProtoWireType::kLengthDelimited):
        valid = input_cursor.ReadVarInt(&value) && input_cursor.Skip(value);
        break;
      default:
        // Only the bare byte 0x04 closes a group.
        // Reject standard end-group tags. Wire types 6 and 7 are undefined.
        return RewriteResult::kMalformedInput;
    }

    if (PERFETTO_UNLIKELY(!valid))
      return RewriteResult::kMalformedInput;
  }

  if (writer->HasOpenGroups())
    return RewriteResult::kMalformedInput;

  return writer->HasRewrittenGroups() ? RewriteResult::kRewritten
                                      : RewriteResult::kUnchanged;
}

// Fast path for single-slice inputs without SliceCursor boundary checks.
// Reserves 4 length bytes per group (same as OutputWriter) so closing a group
// larger than 127 bytes writes in place without memmove amplification.
RewriteResult RewriteSingleSlice(
    const uint8_t* const input_begin,
    const size_t input_size,
    OutputWriter::GroupLengthOffsets& open_group_length_offsets,
    std::unique_ptr<uint8_t[]>* buf,
    size_t* capacity,
    size_t* output_size) {
  constexpr uint64_t kMaxFieldId = UINT32_MAX >> pu::kFieldTypeNumBits;

  const uint8_t* ptr = input_begin;
  const uint8_t* const end = input_begin + input_size;
  const uint8_t* copy_ptr = input_begin;
  size_t out_size = 0;
  uint8_t* out = buf->get();

  auto ensure_capacity = [&](size_t additional) PERFETTO_ALWAYS_INLINE {
    const size_t req = out_size + additional;
    if (PERFETTO_UNLIKELY(req > *capacity)) {
      GrowOutputBuffer(buf, capacity, input_size, out_size, req);
      out = buf->get();
    }
  };

  while (ptr < end) {
    const uint8_t b0 = *ptr;
    if (b0 == pu::kProtoGroupEndByte) {
      if (PERFETTO_UNLIKELY(open_group_length_offsets.empty())) {
        return RewriteResult::kMalformedInput;
      }

      const size_t group_length_offset = open_group_length_offsets.back();
      const size_t group_content_offset =
          group_length_offset + pu::kMessageLengthFieldSize;
      const size_t content_bytes_written = out_size - group_content_offset;
      const size_t pending_input_size = static_cast<size_t>(ptr - copy_ptr);
      if (PERFETTO_UNLIKELY(content_bytes_written > pu::kMaxMessageLength ||
                            pending_input_size > pu::kMaxMessageLength -
                                                     content_bytes_written)) {
        return RewriteResult::kGroupTooLarge;
      }

      const size_t content_size = content_bytes_written + pending_input_size;
      if (pending_input_size > 0) {
        ensure_capacity(pending_input_size);
        memcpy(out + out_size, copy_ptr, pending_input_size);
        out_size += pending_input_size;
      }

      uint8_t* const length_ptr = out + group_length_offset;
      if (content_size > pu::kMaxOneByteMessageLength) {
        pu::WriteRedundantVarInt(static_cast<uint32_t>(content_size),
                                 length_ptr);
      } else {
        // Close the 3 unused bytes of the reserved 4-byte length slot.
        // content_size is at most 127 bytes here, bounding the memmove.
        memmove(length_ptr + 1, length_ptr + pu::kMessageLengthFieldSize,
                content_size);
        *length_ptr = static_cast<uint8_t>(content_size);
        out_size -= (pu::kMessageLengthFieldSize - 1);
      }

      open_group_length_offsets.pop_back();
      ++ptr;
      copy_ptr = ptr;
      continue;
    }

    const uint8_t* const tag_start = ptr;
    uint64_t tag = 0;
    if (PERFETTO_LIKELY(b0 < 0x80)) {
      tag = b0;
      ++ptr;
    } else if (PERFETTO_LIKELY(ptr + 1 < end && ptr[1] < 0x80)) {
      tag = static_cast<uint64_t>(b0 & 0x7fu) |
            (static_cast<uint64_t>(ptr[1]) << 7);
      ptr += 2;
    } else {
      ptr = pu::ParseVarIntFast(ptr, end, &tag);
      if (PERFETTO_UNLIKELY(!ptr)) {
        return RewriteResult::kMalformedInput;
      }
    }

    const uint64_t field_id = pu::GetTagFieldId(tag);
    if (PERFETTO_UNLIKELY(field_id == 0 || field_id > kMaxFieldId)) {
      return RewriteResult::kMalformedInput;
    }

    switch (pu::GetTagFieldType(tag)) {
      case pu::kWireTypeStartGroup: {
        if (PERFETTO_UNLIKELY(open_group_length_offsets.size() >=
                              ProtoGroupRewriter::kMaxNestingDepth)) {
          return RewriteResult::kMalformedInput;
        }
        const size_t prefix_len = static_cast<size_t>(tag_start - copy_ptr);
        const size_t tag_size = static_cast<size_t>(ptr - tag_start);
        ensure_capacity(prefix_len + tag_size + pu::kMessageLengthFieldSize);
        if (prefix_len > 0) {
          memcpy(out + out_size, copy_ptr, prefix_len);
          out_size += prefix_len;
        }
        uint8_t* const tag_dst = out + out_size;
        if (PERFETTO_LIKELY(tag_size == 1)) {
          *tag_dst = static_cast<uint8_t>(b0 & 0xFE);
        } else {
          memcpy(tag_dst, tag_start, tag_size);
          *tag_dst &= 0xFE;
        }
        out_size += tag_size;
        open_group_length_offsets.emplace_back(out_size);
        out_size += pu::kMessageLengthFieldSize;
        copy_ptr = ptr;
        break;
      }
      case static_cast<uint32_t>(pu::ProtoWireType::kVarInt): {
        if (PERFETTO_LIKELY(ptr < end && *ptr < 0x80)) {
          ++ptr;
        } else {
          uint64_t unused = 0;
          ptr = pu::ParseVarIntFast(ptr, end, &unused);
          if (PERFETTO_UNLIKELY(!ptr)) {
            return RewriteResult::kMalformedInput;
          }
        }
        break;
      }
      case static_cast<uint32_t>(pu::ProtoWireType::kFixed64): {
        if (PERFETTO_UNLIKELY(static_cast<size_t>(end - ptr) <
                              sizeof(uint64_t))) {
          return RewriteResult::kMalformedInput;
        }
        ptr += sizeof(uint64_t);
        break;
      }
      case static_cast<uint32_t>(pu::ProtoWireType::kFixed32): {
        if (PERFETTO_UNLIKELY(static_cast<size_t>(end - ptr) <
                              sizeof(uint32_t))) {
          return RewriteResult::kMalformedInput;
        }
        ptr += sizeof(uint32_t);
        break;
      }
      case static_cast<uint32_t>(pu::ProtoWireType::kLengthDelimited): {
        uint64_t len = 0;
        if (PERFETTO_LIKELY(ptr < end && *ptr < 0x80)) {
          len = *ptr++;
        } else {
          ptr = pu::ParseVarIntFast(ptr, end, &len);
          if (PERFETTO_UNLIKELY(!ptr)) {
            return RewriteResult::kMalformedInput;
          }
        }
        if (PERFETTO_UNLIKELY(len > static_cast<uint64_t>(end - ptr))) {
          return RewriteResult::kMalformedInput;
        }
        ptr += static_cast<size_t>(len);
        break;
      }
      default:
        return RewriteResult::kMalformedInput;
    }
  }

  if (PERFETTO_UNLIKELY(!open_group_length_offsets.empty())) {
    return RewriteResult::kMalformedInput;
  }

  if (out_size == 0) {
    return RewriteResult::kUnchanged;
  }

  const size_t tail_len = static_cast<size_t>(end - copy_ptr);
  if (tail_len > 0) {
    ensure_capacity(tail_len);
    memcpy(out + out_size, copy_ptr, tail_len);
    out_size += tail_len;
  }

  *output_size = out_size;
  return RewriteResult::kRewritten;
}

}  // namespace

RewriteResult ProtoGroupRewriter::RewriteIntoOutputBuffer(const Slices& input,
                                                          size_t* output_size) {
  open_group_length_offsets_.clear();

  if (PERFETTO_LIKELY(input.size() == 1)) {
    return RewriteSingleSlice(static_cast<const uint8_t*>(input[0].start),
                              input[0].size, open_group_length_offsets_,
                              &output_buf_, &output_capacity_, output_size);
  }

  // Cursor over the input for RewriteFields() to read and validate fields.
  const SliceCursor initial_cursor(input);
  // Writes validated fields to |output_buf_| and replaces group boundaries.
  OutputWriter writer(initial_cursor, open_group_length_offsets_, &output_buf_,
                      &output_capacity_);

  const RewriteResult result = RewriteFields(initial_cursor, &writer);
  if (result != RewriteResult::kRewritten)
    return result;

  *output_size = writer.Finish();
  return RewriteResult::kRewritten;
}

RewriteResult ProtoGroupRewriter::Rewrite(const Slices& input,
                                          std::optional<Slice>* output) {
  size_t output_size = 0;
  const RewriteResult result = RewriteIntoOutputBuffer(input, &output_size);
  if (result == RewriteResult::kRewritten) {
    output->emplace(Slice::TakeOwnership(std::move(output_buf_), output_size));
    output_capacity_ = 0;
  } else if (output_capacity_ > kMaxScratchInputSize) {
    // Drop an oversized buffer so a large rejected packet is not retained.
    output_buf_.reset();
    output_capacity_ = 0;
  }
  return result;
}

RewriteResult ProtoGroupRewriter::RewriteIntoScratch(
    const Slices& input,
    std::optional<Slice>* output) {
  size_t total_size = 0;
  for (const Slice& slice : input) {
    if (slice.size > kMaxScratchInputSize - total_size)
      return Rewrite(input, output);
    total_size += slice.size;
  }

  size_t output_size = 0;
  const RewriteResult result = RewriteIntoOutputBuffer(input, &output_size);
  if (result == RewriteResult::kRewritten) {
    output->emplace(output_buf_.get(), output_size);
  }
  return result;
}

}  // namespace perfetto::tracing_v2
