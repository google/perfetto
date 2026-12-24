# Rules for src/trace_processor/core

Rules for changing the dataframe, executor, interpreter and utilities under
this directory. They come from code review of this code. Rules marked
**[checked]** are enforced by `tools/check_core_rules`, which presubmit runs on
every changed file under `exec/`; run it with no arguments to check all of
`exec/`. The other directories do not follow them all yet, but new code should.
The last section is for `perfetto_sql/pipesql/`, which uses this code.

## Memory and ownership

- Every type a run or scratch arena holds empties through
  `EndRun(uint64_t kept)`, and honours `kept`: give back memory above it, keep
  the rest. State that outlives a call is owned by an arena, never by a stray
  member.
- An operator never lends a pointer into its per-run state past that run.
- An operator never reaches into another operator's internals. Shared logic
  goes in a shared helper.
- Operator states hold no copy of `Context*`: use `OperatorState::context()`.
- Delete copy and move operations unless they are needed.
- Hot paths use `FlexVector`, `Slab`, `BitVector` and `base::FlatHashMapV2`.
  Anything sized once is a `Slab`.
- **[checked]** No `std::map`, `std::set`, `std::unordered_*`, `std::deque`,
  `std::list` or `base::FlatHashMap` (v1).
- Don't zero or reset bytes nobody reads; keep per-batch code lean.

## API shape

- **[checked]** A function that only reads a list takes `base::Span<const T>`,
  not a `const` reference to a `std::vector`, `FlexVector` or `Slab`. A
  function that keeps the list takes it by value.
- Out-params are pointers.
- No default arguments: each call says what it passes.
- No bare `bool` arguments: use an enum or tag, or name it at the call site
  with `/*name=*/`.
- `const` only when nothing is mutated, including through pointers.
- **[checked]** No `std::visit`: switch on `index()`. Avoid templates where a
  plain function does; binary size matters.
- **[checked]** `friend` only where the alternative makes an otherwise private
  API public. Each allowed friend is listed in the checker with its reason.
  `PipelineFormatter` may be a friend of any operator.

## Testing

- **[checked]** No test-only hooks: no `*ForTesting` methods, test-only
  virtuals or switches, or `FRIEND_TEST`.
- Tests use the public API. New behaviour gets a test; prefer fewer tests that
  each cover more.

## Style

- **[checked]** No `using` declarations or directives, including
  `using Base::Base;`: qualify names. Type aliases (`using X = Y;`) are fine.
  `dataframe/specs.h` re-exports core's types.
- Comments are one line, only where the why is not obvious from the code.
  Delete comments that stop being true.
- No duplicated code: refactor into a shared helper.
- **[checked]** `PERFETTO_DCHECK` has no side effects; it compiles away in
  release builds.
- Validate every length read from untrusted input before using it.

## Functions in PipeSQL

- **[checked]** No special cases by the name of a function in a query, such as
  `if (name == "SUM")`. Find the function in its registry, and put what
  differs between functions on its interface. Looking up a function the code
  itself chooses is fine.
