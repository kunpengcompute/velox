/*
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include "velox/common/memory/Memory.h"
#include "velox/common/process/ProcessBase.h"
#include "velox/dwio/common/Adaptor.h"
#include "velox/dwio/common/DataBuffer.h"
#include "velox/dwio/common/DecoderUtil.h"
#include "velox/dwio/common/IntDecoder.h"
#include "velox/dwio/common/exception/Exception.h"

#include <vector>

namespace facebook::velox::dwrf {

/*
 * OmniSubOperator rlev2 micro-operator seam (nextBatch-skipPending).
 *
 * The library plugin (librlev2_velox_plugin.so, loaded via Gluten's
 * udfLibraryPaths) installs two hooks at startup:
 *   omniSubOpSetRlev2NextBatchHook / omniSubOpSetRlev2SkipHook
 * Once installed, the batch decode paths (readWithVisitor's bulk/batch
 * loops, feeding on nextBatch below) and every skip (funnelled through
 * the virtual skipPending) route through the shared kernel. Without the
 * plugin every new path below is gated off and behavior is
 * byte-identical to the baseline.
 *
 * Rlev2DecodeState is the neutral state handed across the plugin
 * boundary: a pure C aggregate with no OmniSubOperator dependency. A
 * byte-compatible twin lives in the plugin
 * (OmniSubOperator src/adapters/velox/Rlev2Batch.h); both sides map it
 * field-for-field and are kept in lockstep.
 */
struct Rlev2DecodeState {
  /* run state */
  int32_t type;
  uint8_t first_byte;
  uint64_t byte_size;
  uint64_t bit_size;
  uint64_t run_length;
  uint64_t run_read;
  int64_t base_value;
  /* bit cursor + window */
  uint64_t cur_byte;
  uint32_t bits_left;
  const uint8_t* buf_start;
  const uint8_t* buf_end;
  /* DELTA */
  int64_t first_value;
  int64_t prev_value;
  int64_t delta_base;
  /* PATCHED_BASE */
  uint32_t patch_bit_size;
  uint64_t patch_mask;
  uint64_t cur_gap;
  uint64_t cur_patch;
  uint64_t actual_gap;
  uint64_t patch_idx;
  uint64_t unpacked_idx;
  /* caller scratch */
  int64_t* unpacked;
  int64_t* unpacked_patch;
  uint32_t unpacked_capacity;
  uint32_t is_signed;
  /* kernel implementation extensions (see the kernel's
   * OmniSubOpRlev2State): PATCHED pre-decode lifecycle + the
   * NEED_INPUT carry state (header staging / partial value staging) */
  uint32_t phase;
  uint32_t patch_list_len;
  uint32_t patch_list_bit_width;
  uint8_t hdr_stage[32];
  uint32_t hdr_stage_len;
  uint64_t val_stage;
  uint32_t val_stage_bits;
  uint32_t reserved;
};

using Rlev2NextBatchHook = int32_t (*)(
    Rlev2DecodeState*,
    int64_t*,
    int32_t,
    int32_t*);
using Rlev2SkipHook = int32_t (*)(Rlev2DecodeState*, uint64_t, uint64_t*);

/* True when the plugin installed the hooks. */
bool rlev2SubOpHooksInstalled();

template <bool isSigned>
class RleDecoderV2 : public dwio::common::IntDecoder<isSigned> {
 public:
  enum EncodingType {
    SHORT_REPEAT = 0,
    DIRECT = 1,
    PATCHED_BASE = 2,
    DELTA = 3
  };

  RleDecoderV2(
      std::unique_ptr<dwio::common::SeekableInputStream> input,
      memory::MemoryPool& pool);

  /**
   * Seek to a specific row group.
   */
  void seekToRowGroup(dwio::common::PositionProvider&) override;

  void skipPending() override;

  /**
   * Read a number of values into the batch.
   */
  void next(int64_t* data, uint64_t numValues, const uint64_t* nulls) override;

  /**
   * Batch decode up to numValues values through the OmniSubOperator
   * kernel (blueprint #66 nextBatch semantics). All callers are gated by
   * rlev2SubOpHooksInstalled(); returns the number of values decoded.
   */
  uint64_t nextBatch(int64_t* data, int32_t numValues);

  void nextLengths(int32_t* const data, const int32_t numValues) override {
    skipPending();
    for (int i = 0; i < numValues; ++i) {
      data[i] = readValue();
    }
  }

  template <bool hasNulls, typename Visitor>
  void readWithVisitor(const uint64_t* nulls, Visitor visitor) {
    skipPending();

    // Dense filtered reads decode the whole range in batches and run the
    // shared SIMD filter/extract path instead of the per-value loop below
    // (blueprint #79). Requires the rlev2 plugin hooks; without them every
    // path here is the original per-value loop.
    if constexpr (
        Visitor::dense && Visitor::kSupportsDecoderBulkRead &&
        Visitor::kHasFilter) {
      if (rlev2SubOpHooksInstalled() &&
          dwio::common::useDecoderBulkPath<Visitor, hasNulls>(visitor)) {
        bulkReadDense<hasNulls>(nulls, visitor);
        return;
      }
    }

    int32_t current = visitor.start();
    this->template skip<hasNulls>(current, 0, nulls);

    int32_t toSkip;
    bool atEnd = false;
    const bool allowNulls = hasNulls && visitor.allowNulls();

    if (useBatchRead<hasNulls>(visitor)) {
      batchReadLoop<hasNulls>(nulls, visitor, current, atEnd, allowNulls);
      return;
    }

    for (;;) {
      if (hasNulls && allowNulls && bits::isBitNull(nulls, current)) {
        toSkip = visitor.processNull(atEnd);
      } else {
        if (hasNulls && !allowNulls) {
          toSkip = visitor.checkAndSkipNulls(nulls, current, atEnd);
          if (!Visitor::dense) {
            this->template skip<false>(toSkip, current, nullptr);
          }
          if (atEnd) {
            return;
          }
        }

        // We are at a non-null value on a row to visit.
        auto value = readValue();
        toSkip = visitor.process(value, atEnd);
      }

      ++current;
      if (toSkip) {
        this->template skip<hasNulls>(toSkip, current, nulls);
        current += toSkip;
      }
      if (atEnd) {
        return;
      }
    }
  }

 private:
  /* ---- OmniSubOperator seam helpers (impl in RLEv2.cpp) ---- */

  // Packs the engine member state into subopState_ on every kernel entry
  // (design: assemble per call): native per-value reads and kernel calls
  // may interleave on one decoder, so the state is packed/synced around
  // each call instead of being sticky. Also wires the run scratch (max
  // run 512 + patch list) and loads the first window after construction
  // or seekToRowGroup (both leave the engine window null).
  void packMembersIntoSubop();

  // Refills the kernel window from the decoder's own input stream.
  void refillSubop();

  // Writes the kernel state back into the engine members so native
  // per-value paths (readValue/next/doNext) stay coherent with calls that
  // went through the kernel.
  void syncMembersFromSubop();

  /* ---- batch paths (blueprint #66/#79 ports, hook-gated) ---- */

  /// Gate for the batched decode loop. Requires dense rows: the batch path
  /// pre-decodes a run of consecutive non-null rows assuming they map to
  /// consecutive decoder values with no gaps, which holds only for dense
  /// rows (where process() returns toSkip==0 for adjacent rows). For
  /// sparse rows process() may return toSkip>0 (gaps), which would
  /// invalidate the pre-decoded buffer, so sparse falls back to per-value.
  /// Additionally requires the plugin hooks (batch decode runs on the
  /// shared kernel; without it this loop is not taken at all).
  template <bool hasNulls, typename Visitor>
  bool useBatchRead(Visitor& visitor) {
    return Visitor::dense && rlev2SubOpHooksInstalled() &&
        process::hasSimd() &&
        !std::is_same_v<typename Visitor::DataType, int128_t> &&
        Visitor::FilterType::deterministic;
  }

  /// Batched version of the per-value loop. Walks rows exactly like the
  /// fallback (same null checks, same visitor calls, same skip logic), but
  /// when it reaches a non-null row it peeks ahead in the null bitmap to
  /// find the longest run of consecutive non-null rows and decodes them
  /// with a single nextBatch call into a scratch buffer, then processes
  /// each value. This amortizes the per-value readValue() dispatch over
  /// the run length. Null handling is unchanged: null rows go through
  /// processNull / checkAndSkipNulls exactly as before, and decoder skips
  /// between non-contiguous rows use the same skip<hasNulls> (funnelled
  /// into the kernel-backed skipPending).
  template <bool hasNulls, typename Visitor>
  void batchReadLoop(
      const uint64_t* nulls,
      Visitor& visitor,
      int32_t current,
      bool& atEnd,
      bool allowNulls) {
    using T = typename Visitor::DataType;
    int32_t toSkip;
    for (;;) {
      if (hasNulls && allowNulls && bits::isBitNull(nulls, current)) {
        toSkip = visitor.processNull(atEnd);
        ++current;
        if (toSkip) {
          this->template skip<hasNulls>(toSkip, current, nulls);
          current += toSkip;
        }
        if (atEnd) {
          return;
        }
        continue;
      }
      if (hasNulls && !allowNulls) {
        toSkip = visitor.checkAndSkipNulls(nulls, current, atEnd);
        if (!Visitor::dense) {
          this->template skip<false>(toSkip, current, nullptr);
        }
        if (atEnd) {
          return;
        }
      }
      // We are at a non-null row. Peek ahead to find the longest run of
      // consecutive non-null rows starting at 'current' (bounded by the
      // visitor's remaining rows). nextBatch reads that many consecutive
      // decoder values. This is correct because decoder values are 1:1
      // with non-null rows, and consecutive non-null rows map to
      // consecutive decoder values.
      int32_t numValues = visitor.numRows() - visitor.rowIndex();
      if (hasNulls && numValues > 1) {
        // Count consecutive non-nulls in [current+1, current+numValues).
        int32_t contiguous = 1;
        while (contiguous < numValues &&
               !bits::isBitNull(nulls, current + contiguous)) {
          ++contiguous;
        }
        numValues = contiguous;
      }
      if (numValues > 1) {
        // Batch decode numValues values into scratch, then process each.
        if (bulkScratch_.size() < static_cast<uint64_t>(numValues)) {
          bulkScratch_.resize(static_cast<uint64_t>(numValues));
        }
        int64_t* buf = bulkScratch_.data();
        // Decode consecutive values. nextBatch advances the run state
        // across run boundaries as needed, so this works even if the
        // contiguous non-null run spans multiple RLE runs.
        nextBatch(buf, numValues);
        for (int32_t i = 0; i < numValues; ++i) {
          toSkip = visitor.process(static_cast<T>(buf[i]), atEnd);
          ++current;
          if (toSkip) {
            // For dense rows toSkip is normally 0 (adjacent rows). If
            // non-zero (e.g. filter dropped trailing rows), the remaining
            // pre-decoded values are at wrong decoder positions, so skip
            // the gap and break to re-enter single-value mode. The skipped
            // decoder values were NOT pre-decoded (nextBatch decoded
            // exactly numValues), so the gap skip is correct.
            this->template skip<hasNulls>(toSkip, current, nulls);
            current += toSkip;
          }
          if (atEnd) {
            return;
          }
          if (toSkip) {
            break; // re-enter loop; remaining buffered values are discarded
          }
        }
      } else {
        // Single non-null row (or last in run): per-value decode.
        auto value = readValue();
        toSkip = visitor.process(value, atEnd);
        ++current;
        if (toSkip) {
          this->template skip<hasNulls>(toSkip, current, nulls);
          current += toSkip;
        }
        if (atEnd) {
          return;
        }
      }
    }
  }

  /// Decodes 'numValues' consecutive values into 'dst', narrowing from
  /// the kernel's int64 output when the visitor's data type is narrower.
  /// Always goes through nextBatch (the shared kernel).
  template <typename T>
  void decodeToValues(T* dst, int32_t numValues) {
    if constexpr (std::is_same_v<T, int64_t>) {
      nextBatch(reinterpret_cast<int64_t*>(dst), numValues);
    } else {
      constexpr int32_t kChunk = 1024;
      int32_t done = 0;
      while (done < numValues) {
        const int32_t chunk = std::min(kChunk, numValues - done);
        if (bulkScratch_.size() < static_cast<uint64_t>(chunk)) {
          bulkScratch_.resize(static_cast<uint64_t>(chunk));
        }
        nextBatch(bulkScratch_.data(), chunk);
        for (int32_t i = 0; i < chunk; ++i) {
          dst[done + i] = static_cast<T>(bulkScratch_[i]);
        }
        done += chunk;
      }
    }
  }

  /// Bulk decode for dense, filtered reads: decodes the values of the
  /// whole range (or of all non-null rows when 'hasNulls') into the
  /// visitor's output buffer and applies the filter plus extraction with
  /// the shared SIMD path (processFixedWidthRun), mirroring
  /// DirectDecoder::fastPath. This removes the per-value process() and
  /// per-gap skip work from the visitor loop (blueprint #79).
  template <bool hasNulls, typename Visitor>
  void bulkReadDense(const uint64_t* nulls, Visitor& visitor) {
    using T = typename Visitor::DataType;
    constexpr bool filterOnly = Visitor::kFilterOnly;
    constexpr bool hasHook = Visitor::kHasHook;
    const int32_t numRows = visitor.numRows();
    const auto* rows = visitor.rows();
    auto rowsAsRange = folly::Range<const int32_t*>(rows, numRows);
    auto* values = visitor.rawValues(numRows);
    int32_t* filterHits = visitor.outputRows(numRows);
    int32_t numValues = 0;

    if (hasNulls) {
      auto* outerRows = &visitor.outerNonNullRows();
      dwio::common::nonNullRowsFromDense(nulls, numRows, *outerRows);
      const int32_t numNonNull = outerRows->size();
      if (numNonNull == 0) {
        visitor.setAllNull(0);
        return;
      }
      if (hasHook && visitor.numValuesBias() > 0) {
        for (auto& row : *outerRows) {
          row += visitor.numValuesBias();
        }
      }
      decodeToValues<T>(values, numNonNull);
      dwio::common::processFixedWidthRun<T, filterOnly, true, Visitor::dense>(
          folly::Range<const int32_t*>(rows, numNonNull),
          0,
          numNonNull,
          outerRows->data(),
          values,
          filterHits,
          numValues,
          visitor.filter(),
          visitor.hook());
    } else {
      decodeToValues<T>(values, numRows);
      dwio::common::processFixedWidthRun<T, filterOnly, false, Visitor::dense>(
          rowsAsRange,
          0,
          numRows,
          hasHook ? velox::iota(
                        numRows,
                        visitor.innerNonNullRows(),
                        visitor.numValuesBias())
                  : nullptr,
          values,
          filterHits,
          numValues,
          visitor.filter(),
          visitor.hook());
    }
    visitor.setNumValues(numValues);
  }

  // Used by PATCHED_BASE
  void adjustGapAndPatch() {
    curGap_ = static_cast<uint64_t>(unpackedPatch_[patchIdx_]) >> patchBitSize_;
    curPatch_ = unpackedPatch_[patchIdx_] & patchMask_;
    actualGap_ = 0;

    // special case: gap is >255 then patch value will be 0.
    // if gap is <=255 then patch value cannot be 0
    while (curGap_ == 255 && curPatch_ == 0) {
      actualGap_ += 255;
      ++patchIdx_;
      curGap_ =
          static_cast<uint64_t>(unpackedPatch_[patchIdx_]) >> patchBitSize_;
      curPatch_ = unpackedPatch_[patchIdx_] & patchMask_;
    }
    // add the left over gap
    actualGap_ += curGap_;
  }

  void resetReadLongs() {
    bitsLeft_ = 0;
    curByte_ = 0;
  }

  void resetRun() {
    resetReadLongs();
    bitSize_ = 0;
    firstByte_ = readByte();
    type_ = static_cast<EncodingType>((firstByte_ >> 6) & 0x03);
  }

  unsigned char readByte() {
    if (dwio::common::IntDecoder<isSigned>::bufferStart_ ==
        dwio::common::IntDecoder<isSigned>::bufferEnd_) {
      int32_t bufferLength;
      const void* bufferPointer;
      const bool ret = dwio::common::IntDecoder<isSigned>::inputStream_->Next(
          &bufferPointer, &bufferLength);
      VELOX_CHECK(
          ret,
          "bad read in RleDecoderV2::readByte, ",
          dwio::common::IntDecoder<isSigned>::inputStream_->getName());
      dwio::common::IntDecoder<isSigned>::bufferStart_ =
          static_cast<const char*>(bufferPointer);
      dwio::common::IntDecoder<isSigned>::bufferEnd_ =
          dwio::common::IntDecoder<isSigned>::bufferStart_ + bufferLength;
    }

    unsigned char result = static_cast<unsigned char>(
        *dwio::common::IntDecoder<isSigned>::bufferStart_++);
    return result;
  }

  int64_t readLongBE(uint64_t bsz);
  uint64_t readLongs(
      int64_t* data,
      uint64_t offset,
      uint64_t len,
      uint64_t fb,
      const uint64_t* nulls = nullptr) {
    uint64_t ret = 0;

    // TODO: unroll to improve performance
    for (uint64_t i = offset; i < (offset + len); i++) {
      // skip null positions
      if (nulls && bits::isBitNull(nulls, i)) {
        continue;
      }
      uint64_t result = 0;
      uint64_t bitsLeftToRead = fb;
      while (bitsLeftToRead > bitsLeft_) {
        result <<= bitsLeft_;
        result |= curByte_ & ((1 << bitsLeft_) - 1);
        bitsLeftToRead -= bitsLeft_;
        curByte_ = readByte();
        bitsLeft_ = 8;
      }

      // handle the left over bits
      if (bitsLeftToRead > 0) {
        result <<= bitsLeftToRead;
        bitsLeft_ -= static_cast<uint32_t>(bitsLeftToRead);
        result |= (curByte_ >> bitsLeft_) & ((1 << bitsLeftToRead) - 1);
      }
      data[i] = static_cast<int64_t>(result);
      ++ret;
    }

    return ret;
  }

  uint64_t nextShortRepeats(
      int64_t* data,
      uint64_t offset,
      uint64_t numValues,
      const uint64_t* nulls);
  uint64_t nextDirect(
      int64_t* data,
      uint64_t offset,
      uint64_t numValues,
      const uint64_t* nulls);
  uint64_t nextPatched(
      int64_t* data,
      uint64_t offset,
      uint64_t numValues,
      const uint64_t* nulls);
  uint64_t nextDelta(
      int64_t* data,
      uint64_t offset,
      uint64_t numValues,
      const uint64_t* nulls);

  int64_t readValue();

  void doNext(
      int64_t* const data,
      const uint64_t numValues,
      const uint64_t* const nulls);

  unsigned char firstByte_;
  uint64_t runLength_;
  uint64_t runRead_;
  int64_t deltaBase_; // Used by DELTA
  uint64_t byteSize_; // Used by SHORT_REPEAT and PATCHED_BASE
  int64_t firstValue_; // Used by SHORT_REPEAT and DELTA
  int64_t prevValue_; // Used by DELTA
  uint32_t bitSize_; // Used by DIRECT, PATCHED_BASE and DELTA
  uint32_t bitsLeft_; // Used by anything that uses readLongs
  uint32_t curByte_; // Used by anything that uses readLongs
  uint32_t patchBitSize_; // Used by PATCHED_BASE
  uint64_t unpackedIdx_; // Used by PATCHED_BASE
  uint64_t patchIdx_; // Used by PATCHED_BASE
  int64_t base_; // Used by PATCHED_BASE
  uint64_t curGap_; // Used by PATCHED_BASE
  int64_t curPatch_; // Used by PATCHED_BASE
  int64_t patchMask_; // Used by PATCHED_BASE
  int64_t actualGap_; // Used by PATCHED_BASE
  EncodingType type_;
  dwio::common::DataBuffer<int64_t> unpacked_; // Used by PATCHED_BASE
  dwio::common::DataBuffer<int64_t> unpackedPatch_; // Used by PATCHED_BASE

  /* OmniSubOperator kernel state, persistent across calls so the stream
   * stays sticky (design D4): re-initialized on first use and after every
   * seekToRowGroup. Engine members are synced back after each kernel
   * call, so the native per-value paths stay coherent. */
  Rlev2DecodeState subopState_;
  dwio::common::DataBuffer<int64_t> bulkScratch_; // batch path scratch
};

} // namespace facebook::velox::dwrf
