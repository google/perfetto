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

#include "src/trace_processor/core/exec/expression.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "perfetto/base/compiler.h"
#include "perfetto/base/logging.h"
#include "perfetto/base/status.h"
#include "perfetto/ext/base/flat_hash_map.h"
#include "perfetto/ext/base/regex.h"
#include "perfetto/ext/base/span.h"
#include "perfetto/ext/base/utils.h"
#include "src/trace_processor/containers/string_pool.h"
#include "src/trace_processor/core/common/filter_kernels.h"
#include "src/trace_processor/core/common/filter_value_cast.h"
#include "src/trace_processor/core/common/op_types.h"
#include "src/trace_processor/core/common/storage_types.h"
#include "src/trace_processor/core/exec/column_chunk.h"
#include "src/trace_processor/core/exec/filter.h"
#include "src/trace_processor/core/exec/functions.h"
#include "src/trace_processor/core/exec/operator.h"
#include "src/trace_processor/core/exec/row_batch.h"
#include "src/trace_processor/core/util/bit_vector.h"
#include "src/trace_processor/core/util/flex_vector.h"

namespace perfetto::trace_processor::core::exec {
namespace {

using Op = ExprStep::Op;

// The value of one step at every row of a batch: batch row r's value is at
// `start + r` of `data`, present unless `validity` is set and that bit is
// clear. A register read straight from a batch column shares its storage.
struct Register {
  const void* data = nullptr;
  const BitVector* validity = nullptr;
  uint32_t start = 0;
  // The storage the register is in, null if it borrows storage which
  // outlives the run.
  ColumnBuffer buffer;

  template <typename T>
  const T* Values() const {
    return static_cast<const T*>(data) + start;
  }
  bool Valid(uint32_t row) const {
    return !validity || validity->is_set(start + row);
  }
};

// Integer division or remainder by a divisor which is not zero. False if the
// result does not fit, which only INT64_MIN / -1 does not.
bool Div(int64_t x, int64_t y, bool remainder, int64_t* o) {
  if (y == -1) {
    *o = 0;
    return remainder || base::CheckedSub(0, x, o);
  }
  *o = remainder ? x % y : x / y;
  return true;
}

// Whether the integer `op` fails at some row the batch keeps where `out`
// holds a value. The loops compute every row, so this only runs once one of
// them has failed somewhere.
PERFETTO_NO_INLINE bool KeptRowFails(Op op,
                                     const int64_t* x,
                                     const int64_t* y,
                                     const Register& out,
                                     const Selection& selection) {
  for (uint32_t i = 0; i < selection.size(); ++i) {
    uint32_t r = selection[i];
    if (!out.Valid(r)) {
      continue;
    }
    int64_t o;
    bool fits = op == Op::kAdd   ? base::CheckedAdd(x[r], y[r], &o)
                : op == Op::kSub ? base::CheckedSub(x[r], y[r], &o)
                : op == Op::kMul ? base::CheckedMul(x[r], y[r], &o)
                                 : Div(x[r], y[r], op == Op::kMod, &o);
    if (!fits) {
      return true;
    }
  }
  return false;
}

// The loops, one per operation and type, kept to the arithmetic itself so
// that each copy is small: everything else is shared. Each returns false if
// any row did not fit, checking once at the end rather than at each row.
template <typename T, typename F>
PERFETTO_NO_INLINE bool Loop(const T* x, const T* y, T* o, uint32_t rows, F f) {
  bool fits = true;
  for (uint32_t r = 0; r < rows; ++r) {
    fits &= f(x[r], y[r], &o[r]);
  }
  return fits;
}

// As Loop, for an operation which vector instructions do not speed up, such as
// a checked multiplication or a division.
template <typename F>
PERFETTO_NO_INLINE bool ScalarLoop(const int64_t* x,
                                   const int64_t* y,
                                   int64_t* o,
                                   uint32_t rows,
                                   F f) {
  bool fits = true;
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t r = 0; r < rows; ++r) {
    fits &= f(x[r], y[r], &o[r]);
  }
  return fits;
}

template <typename From, typename To>
PERFETTO_NO_INLINE void Convert(const From* x, To* o, uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] = static_cast<To>(x[r]);
  }
}

// Runs once per run rather than per batch, so is kept small rather than fast.
template <typename T>
PERFETTO_NO_INLINE void Fill(T* o, T value) {
  PERFETTO_NO_VECTORIZE_LOOP
  for (uint32_t r = 0; r < kMaxBatchRows; ++r) {
    o[r] = value;
  }
}

PERFETTO_NO_INLINE void Sequence(uint32_t start, int64_t* o, uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] = start + r;
  }
}

bool IntArithmetic(Op op,
                   const int64_t* x,
                   const int64_t* y,
                   int64_t* o,
                   uint32_t rows) {
  switch (op) {
    case Op::kAdd:
      return Loop(x, y, o, rows, [](int64_t a, int64_t b, int64_t* c) {
        return base::CheckedAdd(a, b, c);
      });
    case Op::kSub:
      return Loop(x, y, o, rows, [](int64_t a, int64_t b, int64_t* c) {
        return base::CheckedSub(a, b, c);
      });
    case Op::kMul:
      return ScalarLoop(x, y, o, rows, [](int64_t a, int64_t b, int64_t* c) {
        return base::CheckedMul(a, b, c);
      });
    case Op::kDiv:
    case Op::kMod: {
      // A zero divisor gives null, so any value will do for its row.
      bool remainder = op == Op::kMod;
      return ScalarLoop(x, y, o, rows,
                        [remainder](int64_t a, int64_t b, int64_t* c) {
                          return Div(a, b == 0 ? 1 : b, remainder, c);
                        });
    }
    case Op::kColumn:
    case Op::kConstant:
    case Op::kNull:
    case Op::kBound:
    case Op::kToDouble:
    case Op::kEq:
    case Op::kNe:
    case Op::kLt:
    case Op::kLe:
    case Op::kGt:
    case Op::kGe:
    case Op::kConstantWherePresent:
    case Op::kGlob:
    case Op::kRegexp:
    case Op::kIsNull:
    case Op::kIsNotNull:
    case Op::kAnd:
    case Op::kOr:
    case Op::kNot:
    case Op::kIn:
    case Op::kWhen:
    case Op::kCase:
    case Op::kArgument:
    case Op::kCall:
      break;
  }
  PERFETTO_FATAL("Not arithmetic");
}

void DoubleArithmetic(Op op,
                      const double* x,
                      const double* y,
                      double* o,
                      uint32_t rows) {
  switch (op) {
    case Op::kAdd:
      Loop(x, y, o, rows, [](double a, double b, double* c) {
        *c = a + b;
        return true;
      });
      return;
    case Op::kSub:
      Loop(x, y, o, rows, [](double a, double b, double* c) {
        *c = a - b;
        return true;
      });
      return;
    case Op::kMul:
      Loop(x, y, o, rows, [](double a, double b, double* c) {
        *c = a * b;
        return true;
      });
      return;
    case Op::kDiv:
      Loop(x, y, o, rows, [](double a, double b, double* c) {
        *c = a / b;
        return true;
      });
      return;
    case Op::kMod:
    case Op::kColumn:
    case Op::kConstant:
    case Op::kNull:
    case Op::kBound:
    case Op::kToDouble:
    case Op::kEq:
    case Op::kNe:
    case Op::kLt:
    case Op::kLe:
    case Op::kGt:
    case Op::kGe:
    case Op::kConstantWherePresent:
    case Op::kGlob:
    case Op::kRegexp:
    case Op::kIsNull:
    case Op::kIsNotNull:
    case Op::kAnd:
    case Op::kOr:
    case Op::kNot:
    case Op::kIn:
    case Op::kWhen:
    case Op::kCase:
    case Op::kArgument:
    case Op::kCall:
      break;
  }
  PERFETTO_FATAL("Not double arithmetic");
}

template <typename T, typename F>
PERFETTO_NO_INLINE void CompareLoop(const T* x,
                                    const T* y,
                                    int64_t* o,
                                    uint32_t rows,
                                    F f) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] = f(x[r], y[r]);
  }
}

// Eq, Lt or Le: the others come from these (see ExprEvaluator::Compare), so
// that there are fewer copies of the loop.
template <typename T>
void CompareNumbers(Op op, const T* x, const T* y, int64_t* o, uint32_t rows) {
  if (op == Op::kEq) {
    CompareLoop(x, y, o, rows, std::equal_to<T>());
  } else if (op == Op::kLt) {
    CompareLoop(x, y, o, rows, std::less<T>());
  } else {
    CompareLoop(x, y, o, rows, std::less_equal<T>());
  }
}

// Writes the `rows` bits of `bits` from `start` as 0 or 1 each.
PERFETTO_NO_INLINE void BitsToBools(const BitVector& bits,
                                    uint32_t start,
                                    int64_t* o,
                                    uint32_t rows) {
  for (uint32_t r = 0; r < rows; r += 64) {
    uint32_t n = std::min(64u, rows - r);
    uint64_t word = bits.ReadBits(start + r, n);
    for (uint32_t i = 0; i < n; ++i) {
      o[r + i] = static_cast<int64_t>((word >> i) & 1);
    }
  }
}

// Sets each row of `o` from `x` where `take_x` is 1, else from `y`.
template <typename T>
PERFETTO_NO_INLINE void Blend(const T* x,
                              const T* y,
                              const int64_t* take_x,
                              T* o,
                              uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    T a = x[r];
    T b = y[r];
    o[r] = take_x[r] ? a : b;
  }
}

PERFETTO_NO_INLINE void NonZero(const int64_t* x, int64_t* o, uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] = x[r] != 0;
  }
}

// Clears each 1 of `o` where `x` is zero.
PERFETTO_NO_INLINE void AndNonZero(const int64_t* x,
                                   int64_t* o,
                                   uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] &= x[r] != 0;
  }
}

PERFETTO_NO_INLINE void FlipBools(int64_t* o, uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    o[r] ^= 1;
  }
}

// The bits of the `n` rows from `r` of `x` which are not zero.
uint64_t NonZeroBits(const int64_t* x, uint32_t r, uint32_t n) {
  uint64_t bits = 0;
  for (uint32_t i = 0; i < n; ++i) {
    bits |= static_cast<uint64_t>(x[r + i] != 0) << i;
  }
  return bits;
}

using InSet = base::FlatHashMapV2<int64_t, bool>;

// Whether each row's key is one of `values`, looked up in `set` if given.
template <typename Key>
PERFETTO_NO_INLINE void InList(Key key,
                               const int64_t* values,
                               uint32_t count,
                               const InSet* set,
                               int64_t* o,
                               uint32_t rows) {
  for (uint32_t r = 0; r < rows; ++r) {
    int64_t k = key(r);
    bool found = false;
    if (set) {
      found = set->Find(k) != nullptr;
    } else {
      for (uint32_t i = 0; i < count; ++i) {
        found |= values[i] == k;
      }
    }
    o[r] = found;
  }
}

}  // namespace

// Runs one program over batches, keeping a register per step.
class ExprEvaluator {
 public:
  ExprEvaluator(const ExprProgram& program,
                Context& context,
                const StringPool* pool)
      : program_(&program), context_(&context), pool_(pool) {
    regs_.resize(program.steps.size());
    globs_.resize(program.patterns.size());
    regexes_.resize(program.patterns.size());
    constants_.resize(program.steps.size());
    sets_.resize(program.steps.size());
    for (uint32_t i = 0; i < program.steps.size(); ++i) {
      const ExprStep& step = program.steps[i];
      if (step.op == Op::kGlob) {
        globs_[step.b] = std::make_unique<GlobMatch>(program.patterns[step.b]);
        if (program.match_pool) {
          globs_[step.b]->MatchPool(*pool);
        }
      }
      if (step.op == Op::kRegexp) {
        regexes_[step.b] = std::make_unique<base::Regex>(
            base::Regex::CreateOrCheck(program.patterns[step.b]));
      }
      if (step.op == Op::kIn && step.c > filter::kFilterInKeyScanThreshold) {
        sets_[i] = std::make_unique<InSet>();
        for (uint32_t k = 0; k < step.c; ++k) {
          sets_[i]->Insert(program.values[step.b + k], true);
        }
      }
      reads_bound_ |= step.op == Op::kBound;
      if (step.op != Op::kConstant && step.op != Op::kNull) {
        continue;
      }
      Register& out = constants_[i];
      if (step.type.Is<Double>()) {
        Fill(Alloc<double>(out), step.double_value);
      } else if (step.type.Is<String>()) {
        Fill(Alloc<StringPool::Id>(out),
             StringPool::Id::Raw(static_cast<uint32_t>(step.int_value)));
      } else {
        Fill(Alloc<int64_t>(out), step.int_value);
      }
      if (step.op == Op::kNull) {
        AllocValidity(out)->ClearAllBits();
      }
    }
  }

  // Computes every step for `batch`. False if the program failed, after
  // failing `state`'s run.
  bool Run(const RowBatch& batch, OperatorState* state) {
    if (PERFETTO_UNLIKELY(reads_bound_ && !bound_filled_)) {
      FillBound();
      bound_filled_ = true;
    }
    rows_ = batch.row_count();
    for (uint32_t i = 0; i < program_->steps.size(); ++i) {
      regs_[i] = Register();
      if (!RunStep(program_->steps[i], batch, regs_[i])) {
        state->Fail(base::ErrStatus("integer overflow"));
        return false;
      }
    }
    return true;
  }

  // Narrows `selection` to the rows where the result is true.
  void KeepTrue(Selection* selection) const {
    const Register& reg = regs_.back();
    const int64_t* x = reg.Values<int64_t>();
    uint32_t positions[kMaxBatchRows];
    uint32_t kept = 0;
    for (uint32_t k = 0; k < selection->size(); ++k) {
      uint32_t r = (*selection)[k];
      positions[kept] = k;
      kept += reg.Valid(r) && x[r] != 0;
    }
    selection->Keep(base::Span<const uint32_t>(positions, positions + kept));
  }

  const Register& result() const { return regs_.back(); }

  // Ends a run (see NewForRun()): the registers let go of their
  // buffers.
  void EndRun(uint64_t) {
    for (Register& reg : regs_) {
      reg = Register();
    }
    bound_filled_ = false;
  }
  StorageType result_type() const { return program_->steps.back().type; }

 private:
  // Fills the registers of the run's params the program reads, as constants.
  void FillBound() {
    for (uint32_t i = 0; i < program_->steps.size(); ++i) {
      const ExprStep& step = program_->steps[i];
      if (step.op != Op::kBound) {
        continue;
      }
      const ParamValue& param = context_->params()[step.a];
      bool valid = param.validity == filter::CastFilterValueResult::kValid;
      Register& out = constants_[i];
      if (step.type.Is<Double>()) {
        Fill(Alloc<double>(out), valid ? std::get<double>(param.value) : 0.0);
      } else if (step.type.Is<String>()) {
        Fill(Alloc<StringPool::Id>(out),
             valid ? param.string_id : StringPool::Id::Null());
      } else {
        Fill(Alloc<int64_t>(out),
             valid ? std::get<int64_t>(param.value) : int64_t{0});
      }
      if (!valid) {
        AllocValidity(out)->ClearAllBits();
      }
    }
  }

  // A buffer for `out` to hold its values in, with no validity yet.
  template <typename T>
  T* Alloc(Register& out) {
    return static_cast<T*>(AllocBuffer(out, sizeof(T)));
  }
  PERFETTO_NO_INLINE void* AllocBuffer(Register& out, uint32_t width) {
    out.buffer = context_->TakeBuffer(width);
    out.validity = nullptr;
    out.start = 0;
    uint8_t* values = out.buffer.chunk().Values<uint8_t>();
    out.data = values;
    return values;
  }

  // The register's own validity, sized for any batch. Call after Alloc.
  static BitVector* AllocValidity(Register& out) {
    ColumnChunk& chunk = out.buffer.chunk();
    chunk.SizeValidity();
    out.validity = &chunk.validity;
    return &chunk.validity;
  }

  // Sets `out` present where `a` and, if given, `b` are, and for a division
  // where `b` is not zero. Leaves `out` without validity if it would hold
  // every row.
  PERFETTO_NO_INLINE void Validity(const Register& a,
                                   const Register* b,
                                   bool division,
                                   bool doubles,
                                   Register& out) const {
    if (!division && !a.validity && !(b && b->validity)) {
      return;
    }
    BitVector* v = AllocValidity(out);
    const Register* first = a.validity ? &a : b;
    const Register* second = a.validity && b && b->validity ? b : nullptr;
    if (!first || !first->validity) {
      v->FillBits(0, rows_, true);
    } else if (first->start % 64 == 0 && (!second || second->start % 64 == 0)) {
      // Nearly always: only RowStore shifts where a batch's column starts.
      v->CopyWordsFrom(*first->validity, first->start, rows_);
      if (second) {
        v->AndWordsFrom(*second->validity, second->start, rows_);
      }
    } else {
      v->FillBits(0, rows_, true);
      v->AndBitsFrom(0, *first->validity, first->start, rows_);
      if (second) {
        v->AndBitsFrom(0, *second->validity, second->start, rows_);
      }
    }
    if (!division) {
      return;
    }
    // Division by zero is null, as in SQLite.
    if (doubles) {
      const double* y = b->Values<double>();
      for (uint32_t r = 0; r < rows_; ++r) {
        if (base::IsZero(y[r])) {
          v->clear(r);
        }
      }
    } else {
      const int64_t* y = b->Values<int64_t>();
      for (uint32_t r = 0; r < rows_; ++r) {
        if (y[r] == 0) {
          v->clear(r);
        }
      }
    }
  }

  PERFETTO_NO_INLINE void LoadColumn(const ColumnView& column,
                                     const ColumnBuffer& buffer,
                                     Register& out) {
    PERFETTO_CHECK(!column.kind().Is<ColumnView::VariantColumn>());
    StorageType type = column.type();
    if (column.kind().Is<ColumnView::FlatColumn>() &&
        (type.Is<Int64>() || type.Is<Double>() || type.Is<String>())) {
      out.data = column.data();
      out.validity = column.validity();
      out.start = column.start();
      out.buffer = buffer;
      return;
    }
    int64_t* o = Alloc<int64_t>(out);
    if (column.kind().Is<ColumnView::SequenceColumn>()) {
      Sequence(column.start(), o, rows_);
    } else if (type.Is<Uint32>()) {
      Convert(column.Values<uint32_t>(), o, rows_);
    } else {
      PERFETTO_CHECK(type.Is<Int32>());
      Convert(column.Values<int32_t>(), o, rows_);
    }
    Register in;
    in.validity = column.validity();
    in.start = column.start();
    Validity(in, nullptr, false, false, out);
  }

  // Makes the NaN rows of `o`, the values of `out`, null, as in SQLite.
  PERFETTO_NO_INLINE void NullNans(const double* o, Register& out) const {
    uint32_t r = 0;
    while (r < rows_ && !std::isnan(o[r])) {
      ++r;
    }
    if (r == rows_) {
      return;
    }
    bool had_validity = out.validity != nullptr;
    BitVector* v = AllocValidity(out);
    if (!had_validity) {
      v->FillBits(0, rows_, true);
    }
    for (; r < rows_; ++r) {
      if (std::isnan(o[r])) {
        v->clear(r);
      }
    }
  }

  // False if an integer result did not fit at a row the batch keeps.
  PERFETTO_NO_INLINE bool Arithmetic(const ExprStep& step,
                                     const Selection& selection,
                                     Register& out) {
    const Register& a = regs_[step.a];
    const Register& b = regs_[step.b];
    bool division = step.op == Op::kDiv || step.op == Op::kMod;
    bool doubles = step.type.Is<Double>();
    if (doubles) {
      double* o = Alloc<double>(out);
      Validity(a, &b, division, doubles, out);
      DoubleArithmetic(step.op, a.Values<double>(), b.Values<double>(), o,
                       rows_);
      NullNans(o, out);
      return true;
    }
    int64_t* o = Alloc<int64_t>(out);
    Validity(a, &b, division, doubles, out);
    const int64_t* x = a.Values<int64_t>();
    const int64_t* y = b.Values<int64_t>();
    return IntArithmetic(step.op, x, y, o, rows_) ||
           !KeptRowFails(step.op, x, y, out, selection);
  }

  // Equal strings are one string in the pool, so only an ordering reads them.
  PERFETTO_NO_INLINE void CompareStrings(Op op,
                                         const Register& a,
                                         const Register& b,
                                         int64_t* o) const {
    static_assert(sizeof(StringPool::Id) == sizeof(uint32_t));
    const StringPool::Id* x = a.Values<StringPool::Id>();
    const StringPool::Id* y = b.Values<StringPool::Id>();
    if (op == Op::kEq) {
      CompareLoop(reinterpret_cast<const uint32_t*>(x),
                  reinterpret_cast<const uint32_t*>(y), o, rows_,
                  std::equal_to<uint32_t>());
      return;
    }
    for (uint32_t r = 0; r < rows_; ++r) {
      if (!a.Valid(r) || !b.Valid(r)) {
        o[r] = 0;
        continue;
      }
      // In the order the dataframe's filters compare strings in.
      NullTermStringView right = pool_->Get(y[r]);
      o[r] =
          op == Op::kLt
              ? filter::comparators::StringComparator<Lt>{pool_}(x[r], right)
              : filter::comparators::StringComparator<Le>{pool_}(x[r], right);
    }
  }

  PERFETTO_NO_INLINE void Glob(const ExprStep& step, Register& out) {
    const Register& a = regs_[step.a];
    int64_t* o = Alloc<int64_t>(out);
    Validity(a, nullptr, false, false, out);
    const StringPool::Id* x = a.Values<StringPool::Id>();
    const GlobMatch& glob = *globs_[step.b];
    for (uint32_t r = 0; r < rows_; ++r) {
      o[r] = a.Valid(r) && glob.Matches(x[r], *pool_);
    }
  }

  PERFETTO_NO_INLINE void Regexp(const ExprStep& step, Register& out) {
    const Register& a = regs_[step.a];
    int64_t* o = Alloc<int64_t>(out);
    Validity(a, nullptr, false, false, out);
    const StringPool::Id* x = a.Values<StringPool::Id>();
    const base::Regex& regex = *regexes_[step.b];
    for (uint32_t r = 0; r < rows_; ++r) {
      o[r] = a.Valid(r) && regex.PartialMatch(pool_->Get(x[r]));
    }
  }

  // Everything is computed as Eq, Lt or Le: a > b is b < a, a >= b is b <= a
  // and a != b is the opposite of a == b, which holds for doubles too.
  PERFETTO_NO_INLINE void Compare(const ExprStep& step, Register& out) {
    bool swap = step.op == Op::kGt || step.op == Op::kGe;
    const Register& a = regs_[swap ? step.b : step.a];
    const Register& b = regs_[swap ? step.a : step.b];
    Op op = step.op == Op::kNe   ? Op::kEq
            : step.op == Op::kGt ? Op::kLt
            : step.op == Op::kGe ? Op::kLe
                                 : step.op;
    int64_t* o = Alloc<int64_t>(out);
    Validity(a, &b, false, false, out);
    switch (program_->steps[step.a].type.index()) {
      case StorageType::GetTypeIndex<Int64>():
        CompareNumbers(op, a.Values<int64_t>(), b.Values<int64_t>(), o, rows_);
        break;
      case StorageType::GetTypeIndex<Double>():
        CompareNumbers(op, a.Values<double>(), b.Values<double>(), o, rows_);
        break;
      case StorageType::GetTypeIndex<String>():
        CompareStrings(op, a, b, o);
        break;
      default:
        PERFETTO_FATAL("Not a type steps compute");
    }
    if (step.op == Op::kNe) {
      FlipBools(o, rows_);
    }
  }

  // Sets the values of `out` from `x` where `take_x` is 1, else from `y`.
  PERFETTO_NO_INLINE void BlendValues(StorageType type,
                                      const Register& x,
                                      const Register& y,
                                      const int64_t* take_x,
                                      Register& out) {
    switch (type.index()) {
      case StorageType::GetTypeIndex<Int64>():
        return Blend(x.Values<int64_t>(), y.Values<int64_t>(), take_x,
                     Alloc<int64_t>(out), rows_);
      case StorageType::GetTypeIndex<Double>():
        return Blend(x.Values<double>(), y.Values<double>(), take_x,
                     Alloc<double>(out), rows_);
      case StorageType::GetTypeIndex<String>():
        static_assert(sizeof(StringPool::Id) == sizeof(uint32_t));
        return Blend(
            reinterpret_cast<const uint32_t*>(x.Values<StringPool::Id>()),
            reinterpret_cast<const uint32_t*>(y.Values<StringPool::Id>()),
            take_x, reinterpret_cast<uint32_t*>(Alloc<StringPool::Id>(out)),
            rows_);
      default:
        PERFETTO_FATAL("Not a type steps compute");
    }
  }

  // Going through the branches from the last, each overwrites the rows it
  // takes, so the first wins.
  PERFETTO_NO_INLINE void Case(const ExprStep& step, Register& out) {
    const ExprStep* whens = &program_->steps[step.a];
    Register current = regs_[step.c];
    Register take_reg;
    int64_t* take = Alloc<int64_t>(take_reg);
    for (uint32_t k = step.b; k-- > 0;) {
      const ExprStep& when = whens[k];
      const Register& value = regs_[when.b];
      if (when.a == ExprStep::kPresent) {
        if (!value.validity) {
          // Every row takes it.
          current = value;
          continue;
        }
        BitsToBools(*value.validity, value.start, take, rows_);
      } else {
        const Register& condition = regs_[when.a];
        if (condition.validity) {
          BitsToBools(*condition.validity, condition.start, take, rows_);
          AndNonZero(condition.Values<int64_t>(), take, rows_);
        } else {
          NonZero(condition.Values<int64_t>(), take, rows_);
        }
      }
      Register next;
      BlendValues(step.type, value, current, take, next);
      if (value.validity || current.validity) {
        BlendValidity(value, current, take, next);
      }
      current = next;
    }
    out = current;
  }

  // Sets the validity of `out` from `x` where `take_x` is 1, else from `y`.
  void BlendValidity(const Register& x,
                     const Register& y,
                     const int64_t* take_x,
                     Register& out) {
    BitVector* v = AllocValidity(out);
    v->FillBits(0, rows_, false);
    for (uint32_t r = 0; r < rows_; r += 64) {
      uint32_t n = std::min(64u, rows_ - r);
      uint64_t from_x = NonZeroBits(take_x, r, n);
      v->OrBits(
          r, (from_x & ValidBits(x, r, n)) | (~from_x & ValidBits(y, r, n)), n);
    }
  }

  PERFETTO_NO_INLINE void In(const ExprStep& step, Register& out) {
    const Register& a = regs_[step.a];
    int64_t* o = Alloc<int64_t>(out);
    Validity(a, nullptr, false, false, out);
    const int64_t* values = program_->values.data() + step.b;
    const InSet* set =
        sets_[static_cast<size_t>(&step - program_->steps.data())].get();
    switch (program_->steps[step.a].type.index()) {
      case StorageType::GetTypeIndex<Int64>(): {
        const int64_t* x = a.Values<int64_t>();
        InList([x](uint32_t r) { return x[r]; }, values, step.c, set, o, rows_);
        return;
      }
      case StorageType::GetTypeIndex<Double>(): {
        const double* x = a.Values<double>();
        InList(
            [x](uint32_t r) {
              return static_cast<int64_t>(base::CanonicalFloatBits(x[r]));
            },
            values, step.c, set, o, rows_);
        return;
      }
      case StorageType::GetTypeIndex<String>(): {
        const StringPool::Id* x = a.Values<StringPool::Id>();
        InList([x](uint32_t r) { return int64_t{x[r].raw_id()}; }, values,
               step.c, set, o, rows_);
        return;
      }
      default:
        PERFETTO_FATAL("Not a type steps compute");
    }
  }

  // Which of the `n` rows from `r` hold a value in `reg`.
  static uint64_t ValidBits(const Register& reg, uint32_t r, uint32_t n) {
    return reg.validity ? reg.validity->ReadBits(reg.start + r, n) : LowBits(n);
  }

  // The rows of `n` from `r` where `reg` is true, and where it is false.
  static void Truth(const Register& reg,
                    uint32_t r,
                    uint32_t n,
                    uint64_t* is_true,
                    uint64_t* is_false) {
    uint64_t valid = ValidBits(reg, r, n);
    uint64_t nonzero = NonZeroBits(reg.Values<int64_t>(), r, n);
    *is_true = valid & nonzero;
    *is_false = valid & ~nonzero;
  }

  // AND, OR or NOT, 64 rows at a time: SQL's three-valued logic is that of
  // the rows known true and those known false.
  PERFETTO_NO_INLINE void Logic(const ExprStep& step, Register& out) {
    const Register& a = regs_[step.a];
    const Register* b = step.op == Op::kNot ? nullptr : &regs_[step.b];
    int64_t* o = Alloc<int64_t>(out);
    BitVector* known = nullptr;
    for (uint32_t r = 0; r < rows_; r += 64) {
      uint32_t n = std::min(64u, rows_ - r);
      uint64_t a_true;
      uint64_t a_false;
      Truth(a, r, n, &a_true, &a_false);
      uint64_t is_true = a_false;
      uint64_t is_false = a_true;
      if (b) {
        uint64_t b_true;
        uint64_t b_false;
        Truth(*b, r, n, &b_true, &b_false);
        bool both = step.op == Op::kAnd;
        is_true = both ? a_true & b_true : a_true | b_true;
        is_false = both ? a_false | b_false : a_false & b_false;
      }
      for (uint32_t i = 0; i < n; ++i) {
        o[r + i] = static_cast<int64_t>((is_true >> i) & 1);
      }
      if ((is_true | is_false) == LowBits(n) && !known) {
        continue;
      }
      if (!known) {
        known = AllocValidity(out);
        known->FillBits(0, r, true);
      }
      known->FillBits(r, n, false);
      known->OrBits(r, is_true | is_false, n);
    }
  }

  PERFETTO_NO_INLINE void NullTest(const ExprStep& step, Register& out) {
    const Register& a = regs_[step.a];
    int64_t* o = Alloc<int64_t>(out);
    if (a.validity) {
      BitsToBools(*a.validity, a.start, o, rows_);
    } else {
      for (uint32_t r = 0; r < rows_; ++r) {
        o[r] = 1;
      }
    }
    if (step.op == Op::kIsNull) {
      FlipBools(o, rows_);
    }
  }

  PERFETTO_NO_INLINE void ConstantWherePresent(const ExprStep& step,
                                               Register& out) {
    int64_t* o = Alloc<int64_t>(out);
    Validity(regs_[step.a], nullptr, false, false, out);
    for (uint32_t r = 0; r < rows_; ++r) {
      o[r] = step.int_value;
    }
  }

  PERFETTO_NO_INLINE void Call(const ExprStep& step, Register& out) {
    void* o = AllocValues(step.type, out);
    call_arguments_.clear();
    BitVector* v = nullptr;
    for (uint32_t k = 0; k < step.b; ++k) {
      const Register& argument = regs_[step.a + k];
      call_arguments_.push_back(
          ValuesOf(program_->steps[step.a + k].type, argument));
      if (!argument.validity) {
        continue;
      }
      if (!v) {
        v = AllocValidity(out);
        v->FillBits(0, rows_, true);
      }
      v->AndBitsFrom(0, *argument.validity, argument.start, rows_);
    }
    ScalarInput in;
    in.rows = rows_;
    in.arguments = call_arguments_;
    in.pool = pool_;
    step.function->Compute(in, o);
    if (step.type.Is<Double>()) {
      NullNans(static_cast<const double*>(o), out);
    }
  }

  void* AllocValues(StorageType type, Register& out) {
    switch (type.index()) {
      case StorageType::GetTypeIndex<Int64>():
        return Alloc<int64_t>(out);
      case StorageType::GetTypeIndex<Double>():
        return Alloc<double>(out);
      case StorageType::GetTypeIndex<String>():
        return Alloc<StringPool::Id>(out);
      default:
        PERFETTO_FATAL("Not a type steps compute");
    }
  }

  static const void* ValuesOf(StorageType type, const Register& reg) {
    switch (type.index()) {
      case StorageType::GetTypeIndex<Int64>():
        return reg.Values<int64_t>();
      case StorageType::GetTypeIndex<Double>():
        return reg.Values<double>();
      case StorageType::GetTypeIndex<String>():
        return reg.Values<StringPool::Id>();
      default:
        PERFETTO_FATAL("Not a type steps compute");
    }
  }

  // False if the step failed.
  bool RunStep(const ExprStep& step, const RowBatch& batch, Register& out) {
    switch (step.op) {
      case Op::kColumn:
        LoadColumn(batch.column(step.a), batch.buffer(step.a), out);
        return true;
      case Op::kConstant:
      case Op::kNull:
      case Op::kBound:
        out = constants_[static_cast<size_t>(&step - program_->steps.data())];
        return true;
      case Op::kToDouble: {
        const Register& a = regs_[step.a];
        double* o = Alloc<double>(out);
        Validity(a, nullptr, false, false, out);
        Convert(a.Values<int64_t>(), o, rows_);
        return true;
      }
      case Op::kAdd:
      case Op::kSub:
      case Op::kMul:
      case Op::kDiv:
      case Op::kMod:
        return Arithmetic(step, batch.selection(), out);
      case Op::kEq:
      case Op::kNe:
      case Op::kLt:
      case Op::kLe:
      case Op::kGt:
      case Op::kGe:
        Compare(step, out);
        return true;
      case Op::kGlob:
        Glob(step, out);
        return true;
      case Op::kRegexp:
        Regexp(step, out);
        return true;
      case Op::kWhen:
        return true;
      case Op::kCase:
        Case(step, out);
        return true;
      case Op::kIsNull:
      case Op::kIsNotNull:
        NullTest(step, out);
        return true;
      case Op::kAnd:
      case Op::kOr:
      case Op::kNot:
        Logic(step, out);
        return true;
      case Op::kIn:
        In(step, out);
        return true;
      case Op::kConstantWherePresent:
        ConstantWherePresent(step, out);
        return true;
      case Op::kArgument:
        out = regs_[step.a];
        return true;
      case Op::kCall:
        Call(step, out);
        return true;
    }
    PERFETTO_FATAL("For GCC");
  }

  const ExprProgram* program_;
  Context* context_;
  const StringPool* pool_;
  // By pattern of the program. Behind pointers so nothing moves them.
  std::vector<std::unique_ptr<GlobMatch>> globs_;
  std::vector<std::unique_ptr<base::Regex>> regexes_;
  std::vector<Register> regs_;
  // By step, the register of each constant step, filled for every row once.
  std::vector<Register> constants_;
  // Whether the program reads a run's params, and whether this run's are in
  // `constants_`.
  bool reads_bound_ = false;
  bool bound_filled_ = false;
  // By step, the values of each kIn step too long to scan.
  std::vector<std::unique_ptr<InSet>> sets_;
  // The arguments of the kCall being run.
  std::vector<const void*> call_arguments_;
  // The number of rows of the batch being run.
  uint32_t rows_ = 0;
};

struct ComputeState : OperatorState {
  explicit ComputeState(Context& context) : OperatorState(context) {}
  FlexVector<ExprEvaluator*>& evaluators =
      NewForState<FlexVector<ExprEvaluator*>>();
};

ExprEvaluator& NewExprEvaluator(OperatorState& state,
                                const ExprProgram& program,
                                Context& context,
                                const StringPool* pool) {
  return state.NewForRun<ExprEvaluator>(program, context, pool);
}

bool KeepWhereTrue(ExprEvaluator& evaluator,
                   RowBatch* batch,
                   OperatorState* state) {
  if (!evaluator.Run(*batch, state)) {
    return false;
  }
  evaluator.KeepTrue(&batch->mutable_selection());
  return true;
}

void DescribeReads(base::Span<const ExprProgram> programs, StepColumns* out) {
  for (const ExprProgram& program : programs) {
    for (const ExprStep& step : program.steps) {
      if (step.op == ExprStep::Op::kColumn) {
        out->reads.push_back(step.a);
      }
    }
  }
}

void Compute::DescribeColumns(StepColumns* out) const {
  DescribeReads(programs_, out);
  out->added = static_cast<uint32_t>(programs_.size());
}

Compute::Compute(std::vector<ExprProgram> programs, const StringPool* pool)
    : programs_(std::move(programs)), pool_(pool) {}

OperatorState* Compute::MakeState(Context& context) const {
  auto state = context.NewState<ComputeState>();

  for (const ExprProgram& program : programs_) {
    state->evaluators.push_back(
        &state->NewForRun<ExprEvaluator>(program, context, pool_));
  }
  return state;
}

bool Compute::Process(RowBatch& batch, OperatorState& state) const {
  auto& s = state.Cast<ComputeState>();
  for (ExprEvaluator* evaluator : s.evaluators) {
    if (!evaluator->Run(batch, &s)) {
      return false;
    }
  }
  // Added only once all have run: each reads the batch as it came.
  for (ExprEvaluator* evaluator : s.evaluators) {
    const Register& result = evaluator->result();
    batch.AddColumn(ColumnView::Reference(evaluator->result_type(), result.data,
                                          result.validity, result.start),
                    result.buffer);
  }
  return true;
}

}  // namespace perfetto::trace_processor::core::exec
