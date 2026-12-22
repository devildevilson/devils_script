# Changelog

All notable changes to this project are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [2.2.0] - 2026-12-23

### Added

- `describe()` covers the whole script. Skipped branches, blocks with a false `condition`, what follows
  a decided `AND`/`OR` and what follows an exception are evaluated too and marked by the new
  `description_entry::applies`.
- Iterator and list operation bodies are described for an unknown element: whatever does not depend on
  it has a value. This includes the bodies of effect iterators, which had none before.
- Branches of `random` have their probability in `description_entry::chance`.
- `description_entry` also has `result` (the outcome of a node that opens a scope), `type`, `reason`,
  `script`, `line`, `column` and `iteration`.
- `describe_options`: `reveal_random`, `iterations`, `find_container` and `execute_depth`.
- Variables of `ctx_save` / `ctx_set` and list operations (`filter`, `sum`, `default`, ...) have
  description nodes of their own.

### Changed

- `describe()` hides the outcome of `random` and `chance` unless `reveal_random` is set.
- `describe()` shows the value of `execute` instead of reporting everything after it as unavailable.
- In `describe()`, `value` of a node that opens a scope is always the object; the outcome is in `result`.
- `describe()` calls value functions in branches the script would skip. They must not change anything.
- `describe()` copies the context once instead of once per command.
- Removed `context::description_unavailable`, `container::description_cmd_index_offsets`,
  `container::description_cmd_index_nodes`, and `placeholder` and `effect` of `block_description`.
- The layouts of `container`, `context` and `block_description` changed: rebuild consumers when updating
  the library.
- Compile time grows linearly with script length and no longer doubles with every nested overloaded
  call. Overload candidates are compiled in place and rolled back instead of into copies of the
  container, and each decision is remembered. 3200 rows compile in 93 ms instead of 4.7 s, a `select`
  nested 14 deep in 0.6 ms instead of 370 ms. The compiled scripts are the same. The layout of
  `system::parse_context` changed: rebuild consumers when updating the library.

### Fixed

- Rows of a wrong type are compile errors. Inside a scope, `up = { score, "text" }` or a `sequence` with an
  object in a branch used to compile: safe mode threw at run time, unsafe mode added the raw bytes of
  the string or object to the sum.
- A block that takes its type from the first row (in `ctx_save`, `add_to` or the value of `switch`)
  converts the later rows to that type or rejects them. `{ condition = x, 5 }, score` is now an error,
  because the first row makes the block an integer: write `5.0`.
- `up = { custom_description = d, a, b }` in a numeric block counts all rows. Everything after the first
  one was dropped with a "dead code" warning.
- A block of a custom arithmetic type inside a scope uses the registered `ADD` instead of adding the
  values as numbers, and a term skipped by `?=` is left out of such a sum.
- `switch` has the type of its first case where any type is accepted, so its value can be saved, compared
  and put in a list.
- `true` works as the first term of a sum inside a scope, and as a conditional or `?=` term.
- `execute` rejects an in/out argument whose variable has another type. An integer variable passed to a
  `double` argument silently became a `double`, and the next read of it failed. Pass an expression
  (`a = ctx:saved:i + 0`) to pass it by value.
- `add_to` accepts an argument whose type the script never determines. It failed on every run.
- `describe()` finds values that one failing or skipped command used to make unavailable for the rest of
  the script, and no longer shows a leftover value on effect blocks.
- `describe()` drops the arguments of an effect it skips. They stayed on the stack, so every scope
  after `add_gold = 5` read the wrong slot: its values were unavailable, or silently belonged to
  another object.

## [2.1.2] - 2026-12-22

### Changed

- `batch_input` now stores whether a binding supplies one value per context, and `context` tracks
  the runtime element types of lists. Both public C++ layouts changed. Rebuild consumers when
  updating the library.
- Documented the `script_profile` lifetime contract. Keep profiled containers, including scripts
  called through `execute`, alive at the same address until the profile is cleared or destroyed.
  Clear the profile before recompiling a container in place.

### Fixed

- Column execution explicitly starts the lifetime of the typed array in each reused column slot.
- `to_int` checks the range of `script_int_t` before converting, including with `DS_32BIT=ON`.
- `batch_input::rows` rejects an empty span when the batch contains contexts. It previously treated
  a null data pointer as a shared zero.
- `random` rescales finite weights when their sum would overflow or is subnormal. It skips
  zero-weight branches when any weight is positive and rejects infinite weights.
- List operations check the element type after a conditional `map` and when a context is reused.
  `execute` transfers the type along with a bound list.
- List `average` switches to a running mean before its sum overflows.
- Failed `register_batch_function` and `register_batch_operator` calls preserve the execution mode
  of existing registrations.
- Typed function registration rejects incomplete argument name lists and empty or duplicate names.
- With `DS_32BIT=ON`, enum literals outside the script integer range are rejected, and the
  disassembler decodes floating-point constants at the configured width.
- `prng_normalize` uses `std::bit_cast<double>` to interpret the generated bits.
- The equality registry takes ownership of a new table before publishing it to readers.
- A false `condition` on an effect in a string block, such as `ctx_save`, skips that effect. It
  previously restarted the script and never finished.
- A named argument whose expression produces no value is a compile error. The compiler previously
  recursed without end.
- `ctx_save` and `ctx_set` reject an expression that produces no value. They previously stored an
  unrelated stack value, and unsafe mode could read outside the stack.
- Each untyped `ctx:arg` and `ctx:saved` block infers its scope type on its own, so a script can use
  arguments of different object types. A block that does not use its scope leaves the argument untyped.
- `==` and `!=` between two untyped values compare floats within the epsilon and strings by content,
  like `switch` and `is_in`. They previously compared the stored bytes.
- `describe()` excludes iterator and list callback commands from the caller's active profile.
- `dump_registered_functions()` reports the correct fixed arity for functions with two named arguments.
- The overload diagnostic test uses the compiler's spelling of the script integer type on GCC and Clang.

## [2.1.1] - 2026-12-07

### Added

- `script_profile` in `devils_script/profile.h` counts executions of bytecode commands by source
  position during scalar runs, including iterator and list callbacks and scripts called through
  `execute`. `report()` ranks source positions by the number of commands executed.
- `system::dump_registered_functions()` now reports scope, return type, named and optional
  arguments, iterator callback types, operator precedence and associativity, C++ signatures, and
  support for column execution. `dump_format::json` exports the registry for editors and
  documentation generators. Forms with custom parsing are marked as special.
- The `DS_IGNORE_FP_ENV` CMake option (default `ON`, GCC/Clang) builds the library with
  `-fno-math-errno -fno-trapping-math`, so `sqrt`, `floor`, `ceil`, `trunc`, `round`, `fract`, `max`
  and `min` can vectorize in column regions. Set `DS_IGNORE_FP_ENV=OFF` if the host relies on math
  `errno` or unmasks floating-point exceptions. The flags apply only to the library's own sources.

### Changed

- Functions registered with argument names accept named arguments in `f{...}` and `f = {...}`,
  and positional arguments in `f(...)` and `f = x`. Braced calls reject unknown or repeated
  names and positional entries.
- Return values are written directly into the context to avoid store-forwarding stalls. Measurements
  showed a saving of about 5 ns per `process()` call and a 15–25% speedup in independent batches.
- On little-endian systems, narrow values such as bools and `DS_32BIT` numbers are written in whole
  8-byte words so later copies of the stack slot can use store forwarding.

### Fixed

- When overload resolution fails, the compiler prioritizes errors in the script over type
  mismatches from other candidates. Argument type errors point to the offending argument.
- `condition` in a position where it cannot guard any code now produces a compile error. For
  example, `liege({ condition = ... }, add_gold(5))` previously let `add_gold` run regardless of
  the condition.

## [2.1.0] - 2026-11-29

A minor release about independent batches: host math, scope functions and `ctx_save` locals now run
as columns, and batch inputs can be bound without writing them into every context. Scripts compute
the same results as in 2.0.0.

### Added

- `system::register_batch_function<f>` and `system::register_batch_operator<f>`: opt-in for host
  functions in independent batches. The function takes up to six number, integer or bool operands,
  optionally after a scope handle (scope and member functions), and may throw; the host promises
  that it is pure (README, "Host functions in columns"). Overloads that replaced builtins used to
  keep every region from forming.
- `batch_input` and `process_batch(contexts, inputs)`: bind saved slots to one value per context or
  one shared value. Column regions read them in place; a context receives them only when it leaves
  column execution.
- `batch_workspace`: caller-owned column storage passed to `process_batch`; reused, it makes
  independent batches allocation-free. Without it a call allocates its storage for its own duration
  (no storage outlives a call).
- `parse_context::declare_saved<T>(name)`: saved slots that exist before the script runs, readable
  with `ctx:saved:name` (for batch inputs).
- All builtin numeric functions run as columns, including `exp`, the trigonometric functions,
  `fma`, `fract`, `mix`, `smoothstep`, `clamp` and `to_int`.

### Changed

- Column regions keep `ctx_save` locals in columns and are bounded by live values (32 columns), not
  by 16 instructions: a shape script with a dozen locals usually becomes one region. A region that
  ends before a rooted script's erase pushes the root back.
- A region publishes nothing until it has fully succeeded; a row whose input is malformed, whose scope
  handle is invalid or whose host function throws reruns on the scalar path with the usual error.

## [2.0.0] - 2026-11-29

A major release: several changes below alter what existing scripts do, and they are collected under
**Changed** — read that section before upgrading. Rolls of `chance` and `random` differ from 1.4.x.

### Upgrading from 1.4

Search your scripts and host code for these patterns; each one is described in **Changed** below.

- [ ] **`condition` on a scope call** — `liege = { condition = ..., ... }`: the condition now runs in
  the liege's scope, not the caller's. A condition that meant the caller must move out of the block
  (or use `prev`). If the scope can be missing, write `liege ?= { ... }`: with `=` an invalid handle
  is a runtime error as soon as the condition uses it.
- [ ] **Conditions that never ran** — a `condition` on the root block of an effect script or inside
  an iterator callback body used to be ignored and now guards its block.
- [ ] **`condition` in an effect block** — it skips only its own child now; effects after it run.
- [ ] **`switch` bodies** — they run in the enclosing scope: `this`, `prev` and the functions called
  there no longer refer to the switch value. Use the value expression itself where a body needs it.
- [ ] **`prev` near `ctx`** — `prev` skips `ctx`, `ctx:list` and `ctx:arg`; `prev` directly inside
  a top-level `ctx = { ... }` no longer compiles.
- [ ] **Seeded rolls** — `chance` and `random` give other values for the same seeds. Re-record any
  expected values in tests or replays, and set `context::random_stream` to a stable per-input key.
- [ ] **Recursive scripts (stub + re-parse)** — the stub must declare the same `ctx:arg` and
  `ctx:list` names with the same types as the real script; otherwise `execute` fails with "changed
  since this script was compiled". Recompile callers whenever a sub-script's signature changes.
- [ ] **`process()` called from a native function** on the context that is running a script now
  throws `std::logic_error`. Use `execute`, or a separate `context`.
- [ ] **Object handles in `==`, `switch`, `is_in`, `remove_from`** — a type with `operator==` is
  compared with it. Check that it means "same object"; a type that only reaches scripts through
  `ctx:arg` needs `register_equality<T>()`.
- [ ] **New compile errors** — a misspelt, unnamed or repeated iterator callback; extra arguments to
  `value_or`, `EQ`, `NEQ`; `condition` directly in a value callback (`value = { condition = X, ... }`:
  use `filter` or a nested `{ condition = X, ... }` block); an empty `select`/`random` used as a value;
  a value-producing `select` without an unconditional last block.
- [ ] **Streaming parse** — a streamed value script now returns what the whole text returns (the
  rows are combined), not the value of the last row.
- [ ] **Version checks** — `DEVILS_SCRIPT_VERSION_MAJOR` and `devils_script_version_major` are 2.

### Added

- `script_container::process_batch(contexts, order)`. `batch_order::ordered` runs the contexts one
  after another. `batch_order::independent` runs up to `max_independent_batch_size` distinct contexts
  side by side: straight-line regions of typed loads, constants, `chance` and non-throwing arithmetic
  are evaluated as columns across the contexts that reach them together (a rooted script that does
  not read its root included), everything else runs per context. On an error the earlier contexts
  complete and the first failing one (in input order) is reported. Arithmetic over arguments runs
  about 2.2–4.1× faster than a `process()` loop over 64 contexts, branches 1.1–1.3×; a script made of
  native calls runs at the same speed.
- `DS_BATCH_SIZE` CMake option (default 64, at most 1024; `DEVILS_SCRIPT_BATCH_SIZE`, propagated
  PUBLIC): the width of an independent batch.
- `context::random_stream`: a caller-chosen key mixed into every roll, so the same script and frame
  roll differently per input (e.g. per entity id) independently of how inputs are grouped.
- `script_container::has_batch_region(pc)`: whether a column region of the batch executor starts at a
  command.
- `examples/sdf_fields.cpp`: distance-field scripts from a terrain generator (capsule, yawed box,
  tilted rubble stone) evaluated over a row of points with `process_batch`; run by ctest.
- `devils_script_batch_bench`: a `process()` loop against `process_batch` (ordered, independent) over
  64 inputs for arithmetic, `chance`, branches and native calls.
- `devils_script::register_equality<T>()`: compare a type with its `operator==` in scripts (see
  *Changed*). Types in registered signatures are recorded automatically; this covers a type that
  reaches scripts only as a context argument.
- README sections *Streaming parse*, *Conditions and scopes*, and notes on `execute` argument order,
  sub-script signature, object equality and the lifetime of string values.

### Changed

- **`condition` is checked inside the scope a call opens.** In `liege = { condition = { age > 30 },
  ... }` the condition now sees the liege; it used to be evaluated in the enclosing scope. The order is:
  call, `?=` check, condition, body, leave the scope. A block checks its own condition, so conditions
  on the root block of an effect script and in iterator callback bodies, which were ignored, now work.
  A skipped value block counts as skipped for its parent: `ADD` adds nothing, `MUL` multiplies by one,
  `AND`/`OR` continue with true/false, string and object blocks move to the next child.
- **A child's condition in an effect block skips only that child.** It used to jump to the end of the
  enclosing block and skip every effect after it.
- **`switch` is a shorthand for `select`**: `switch = { value = X, { value = Y, ... } }` behaves like
  `select = { { condition = { X == Y }, ... } }`. Case values and bodies run in the enclosing scope; the
  switch value used to become the current scope, so functions of the current object could not be
  called in a body and `this`/`prev` pointed at the switch value.
- `prev` skips the service scopes of `ctx`, `ctx:list` and `ctx:arg`: inside `liege = { ctx = { ... } }`
  it is the scope before liege. `prev` directly inside a top-level `ctx = { ... }` is now an error.
- `?=` on a scope path guards every scope on it: `a.b:effect ?= x` does nothing when `a` or `b` is
  invalid (the effect used to run on an invalid handle).
- A string block whose children can all be skipped yields `""`; a string argument given a skipped `?=`
  call gets `""` instead of an invalid element.
- A value-producing `select` needs an unconditional last block whatever its type (only numbers and
  booleans were checked), and an empty `select` or `random` used as a value is a compile error.
- `trace` and `assert` may stand in any block, like `ctx_save`; in a value block they used to fail with
  an unrelated type error.
- `is_in` and `remove_from` compare like `==`: floating-point values within the epsilon (NaN never
  matches), strings by content. They compared raw bytes.
- The streaming parse ends with exactly the script a whole-text parse makes of the accepted rows: at
  end of input the accepted text is compiled once more as a whole. Rows are still checked and rejected
  one by one. Before, a streamed value script returned the value of its last row (`1\n2` gave 2, not 3).
- `chance`/`random` mix four keys (context state, call site, script state, `random_stream`) instead of
  three; seeded rolls differ from 1.4.x.
- Calling `process()` from a native function on the context that is running a script throws
  `std::logic_error`; nested runs go through `execute`.
- `execute` checks at run time that the callee still has the signature the caller was compiled
  against (names and types of its arguments and lists, return type) and fails with "changed since this
  script was compiled" otherwise. A recursive script written as stub + re-parse needs a stub with the
  same arguments and lists of the same types.
- Object values are compared with their type's `operator==` when it has one (`==`, `!=`, `EQ`, `NEQ`,
  `switch`, `is_in`, `remove_from`); other types are still compared by their bytes. Two handles that
  differ only in a field `operator==` ignores, or in padding, used to be unequal.
- A callback that returns a value (`value`, `filter`) cannot have its own `condition`: a compile error
  that points to a nested conditional block or to `filter`. It used to fail with "Could not find
  function 'condition'".
- An iterator rejects a misspelt, unnamed or repeated callback (`filtr = ...`, `{ iv }`); it used to
  drop it silently.
- `value_or` and `EQ`/`NEQ` reject extra arguments. `execute` names a repeated or unknown argument.
- `describe()` performs no effects (void functions, `on_effect` hooks, void iterators, `trace`) even
  inside the callbacks of a value-returning iterator, and runs on a clean frame with enough list slots
  and stack for the script, whatever state the context was left in.

### Fixed

- Heap use-after-free while compiling long scripts with scope paths: token text lived in one growing
  string under live views. Tokens are now stored individually with stable addresses.
- Heap use-after-free in list pipelines (`filter`, `map`, `sum`, ...) when a callback grew
  `ctx->lists` (an `execute` with lists on a copied context, recursion through `execute`).
- Reaching `max_execute_depth` corrupted the caller's lists and leaked a list slot.
- `?=` in an effect context left a stack slot behind (a "Stack overflow" or a call on a garbage handle).
- `on_effect` of a value-returning function saw `element_view` arguments already overwritten by the
  result.
- `filter` left the list half-filtered when its callback threw.
- A native iterator that caught a callback's exception left the VM stack corrupted.
- A rejected streamed row left its stack peak and PRNG draws behind for the rows after it.
- `node_view::traverse` on an empty container read out of bounds.
- A conditional term of `ADD`/`MUL` inside an iterator callback (`value = { { condition = X, iv },
  1.0 }`) was rejected as "'condition' ... is never evaluated": the fold recognised itself by the name
  of the enclosing block, which inside a callback is the callback's.
- Builds with GCC and `-fsanitize`: GCC does not fold `on_effect` pointer checks there, and rejected
  reflect's self-test `static_assert`s (now skipped with reflect's `NTEST` in that configuration). The
  32-bit test sub-build receives the parent's `CMAKE_CXX_FLAGS`, so it links against a sanitized tavl.
- Errors from expression normalization (`=` inside an expression, malformed scope paths, `()` groups)
  carry `@ line:column`.

### Removed

- Unused iterator templates `useriter_effect`, `useriter_condition`, `useriter_numeric` (and their
  `_unsafe` variants) and `compute_count_and_mul` from `template_functions.h`.

## [1.4.1] - 2026-11-17

### Fixed

- The operands of a binary operator are normalized left to right. Both were appended to the same output
  in one unsequenced expression, so their order depended on the compiler.

## [1.4.0] - 2026-10-20

### Added

- Hexadecimal, octal and binary integer literals: `0x1f`, `0o17`, `0b101`, with the prefix letter in
  either case.
- `switch` default case: a last case without `value`. A value-producing `switch` without one that
  matches nothing is a runtime error instead of leaving no value on the stack.
- Integer overloads of `max`, `min` and `abs`; integer `sequence`; `sum`/`min`/`max`/`average` over an
  integer list (through the registered integer -> floating-point conversion).
- `context::max_execute_depth` (128): nested `execute`, including recursion through the resolver, is a
  runtime error past it instead of overflowing the C++ stack. `container::max_args` bounds nested
  argument frames at parse time.
- `std::optional<T>` parameters work: an absent argument (positional or named) is passed as
  `std::nullopt`, a present one is converted to `T`.
- Floating-point literals with a signed exponent: `1e-3`, `1.5e+3` (tavl v1.1.2 no longer splits
  them at a registered `+`/`-`).

### Changed

- `tavl` dependency updated from v1.0.3 to v1.1.2. Every block, the root included, is parsed in tavl's
  data-driven mode (`set_default_block_modes`): a devils_script `{}` is a list of expressions, so
  tavl's row-naming rules no longer apply and the AST builder alone judges each row. Consumers no
  longer build tavl's tests and command-line tool.
- A number is not a truth value: every child of an `AND`/`OR`/`NAND`/`NOR` block must be a `bool`. The
  first child used to reach the short-circuit jump unconverted, later ones were silently converted.
- `random` rejects a negative or NaN weight at run time; such weights used to make every branch fail
  and leave no value.
- A variadic function (`T f(T, T)`) called by name needs at least two arguments: `max(1)` used to
  return 1 without calling `max`, `max()` crashed. A function without parameters rejects arguments
  (`age = 5` used to drop the 5). An operator operand, and a call argument, must be values.
- A top-level `process()` starts at the first command on an empty stack, so a context can be reused
  without `clear()`. `clear()` also resets the saved-value types, so a read before the write fails
  again instead of returning the previous run's value. A script with lists run on a context without
  `create_lists()` is an error up front instead of an out-of-bounds access.
- A named saved value or argument keeps one type: storing a different type is a parse error unless it
  converts implicitly. `ctx_set_as` now names an argument slot (it looked up the saved-value table).
- An empty effect script, or `{}` in an effect block, does nothing; in a value context it is an error.
  Synthetic block names (`__string_block`, ...) no longer turn into strings.
- An expression nests at most 256 levels deep (`max_expression_depth`).
- Overload resolution converts arguments as late as possible: an argument conversion costs more than a
  result conversion. An integer expression in a floating-point block is now computed in integers and
  converted once, as the README promises and as the constant folder already did (`-7` used to pick the
  double `unary_minus`, `2 % 0` the double `%`).
- `chance` and `random`: every parsed script draws its fixed state from the system's own sequence
  (`system::next_script_state`, restarted by `reseed`), named or not; every script used to draw the same
  state from the system seed, so different scripts rolled the same values. Each callback call (iterator
  or list-pipeline body) mixes its own index into the context's state, so every element rolls anew; a
  run repeated in the same frame (`prng_state`) rolls the same values. Seeded values differ from 1.3.1.
- `switch` compares floating-point values within the same epsilon as `==` (it compared bytes).
- Error positions. A run-time error points at the failing call: a node's commands emitted before its
  nested block used to carry the nested block's position. A compile error now leads with
  `@ line:column` of the innermost node it happened in and, when no overload fits, with the candidate
  failure that got furthest into the source; the full candidate list follows in parentheses.
- `disassemble` names type conversions (`convert long -> double`) through `container::conversions`;
  they used to print without a name or with the name of a neighbouring node.
- `describe()` stops at the first command that cannot run, and never runs a void iterator.
- An overload trial no longer copies the script's token storage (copying a parse context gives an empty
  token scratch); that copy grew with the square of a long expression's length.

### Fixed

- Syntax errors reported by `tavl` now reject the script instead of being dropped by the AST
  builder. Unterminated strings and block comments, invalid escapes, ill-formed UTF-8, forbidden
  control characters, mismatched brackets, empty rows (`(a,,b)`), a call operator without a value
  (`f =`) and out-of-range floats previously compiled; an unterminated string even lost its last
  character. `system::parse(name, text)` throws `Syntax error @ line:column: ...`; the streaming
  overload reports the same message through the error callback and returns the `tavl` error for the
  row, keeping the stream usable for the following rows.
- The AST builder checks expressions itself. A missing operand (`5 + 3 *`, `dbl = -`) used to become
  an empty-token leaf, which a string context accepted as `""`; a token after a complete expression
  (`dbl = 5.0 6.0`) was dropped together with the rest of its block; `= x` reached overload
  resolution. Each is now a syntax error with its position.
- An integer literal that does not fit `script_int_t` is a syntax error. It used to compile as an
  inexact double wherever a double was acceptable.
- Crashes and memory errors: an effect child left a placeholder in the parse-time stack model, shifting
  every later stack index (wrong values, SIGSEGV); a value-less child was folded as an operand; a list
  changed inside its own pipeline (heap-use-after-free); runtime type tags pointing into a destroyed
  container's string pool (heap-use-after-free); `remove_from` of an absent value erased `end()`;
  `clamp` with crossed bounds (now a script error); empty scripts, `max()`, a bare `AND` (unbounded
  recursion); unsafe void functions left their arguments on the stack; a streamed script with a root
  scope crashed on its second row, and a rejected streamed row left its commands in the container.
- Wrong results: an object block whose last child was skipped (condition, `?=`) left no value;
  a scoped call inside an `execute`d script read the caller's stack slot; `a.b = x`
  miscounted block sizes (swallowing the next row); `ctx:saved:x.next` dropped `next`; `select` /
  `switch` / `random` branches were not converted to the block's type; conditions inside numeric
  blocks did not compile; `execute` truncated a double into an integer argument; `value_or` converted
  after its branches merged; `?=` on a scope path did not guard the path; a skipped `?=` in an integer
  block produced a double; a `map` after `add_to` failed the earlier `add_to`; folded `!=` and folded
  integers in floating-point blocks disagreed with the unfolded code; `condition` in an argument block
  was silently ignored; `(1, 2) * 3` spliced the group into its parent; `max(NaN, 1)` depended on the
  argument order.
- Types: `const T*` and `const bool` values; an untyped scope (an undeclared argument) can call scoped
  functions; an explicit `HT = void` keeps the first parameter in the signature; a member-function
  iterator compiles; an enum script result is readable as the enum; `f(...)` / `f{...}` compile like
  `f = {...}` (scope paths, `=` rows inside braces); malformed scope paths (`a.`, `a:`) are rejected.

## [1.3.1] - 2026-09-08

### Fixed

- Overload probing is now diagnostic-free: rejected candidates neither call the user error callback
  nor emit warnings. A final resolution failure reports all candidate reasons, including incompatible
  return and expected types, exactly once.

## [1.3.0] - 2026-09-08

### Added

- `DS_32BIT` build option: script numbers can use `int32_t` and `float` instead of `int64_t` and
  `double`. The setting propagates to consumers because it changes the public stack layout.
- Peephole optimization of compiled commands, enabled by default and switchable with
  `system::toggle_optimizations()`. It removes unused context pushes, combines consecutive stack
  erases, removes jumps to the next instruction, and threads jump chains.
- Integer `%` and the explicit `to_int` conversion.
- Runtime, compile-fail, architecture, and 32-bit configuration checks registered with CTest.
- Build and public header versions derived from the nearest `vMAJOR.MINOR.PATCH` Git tag. Untagged
  commits carry their distance and hash in `DEVILS_SCRIPT_VERSION`.

### Changed

- Integer literals remain integers regardless of the surrounding block. Integer arithmetic is exact
  and wraps in two's-complement form; comparisons no longer lose precision through `double`.
- `/` always produces a floating-point result. An integer-returning script must convert it explicitly
  with `to_int`.
- Mixed integer/floating-point operations widen the integer operand. Floating-point values no longer
  narrow implicitly to reach an integer overload, and overload ties prefer the candidate whose return
  type already matches the expected type.
- Script stack values must be trivially copyable and no larger than 16 bytes. Typed byte reads use
  `bit_cast`, and `stack_element::rawget<T>()` returns a value like `get<T>()`.
- Allocating context constructors may throw. Non-x86 targets now default to `DS_ARCH=OFF`.
- Direct `ctx:arg:`, `ctx:saved:`, and `ctx:list:` reads produce a smaller command stream. Their
  namespace node may consequently have no value/scope in description output.

### Fixed

- Stack bounds checks and indexed tail erasure no longer access or discard the wrong slots.
- Parser storage remains alive while overload candidates are resolved.
- Implicit conversion cost and emitted conversion commands now use the same shortest path.
- Constant folding preserves registered overloads, exact constant types, `-0.0`, and the behavior of
  the equivalent non-folded script. Added `system::is_builtin_function()` for this distinction.
- `describe()` never runs effects inside `execute`; unavailable results are reported as such.
- Exceptions during nested execution restore the previous script and all frame registers.
- `%` reports division by zero and `INT_MIN % -1` as script errors instead of trapping.

## [1.2.1] - 2026-07-23

### Changed

- Expanded the custom arithmetic type documentation with registration and mixed-operator examples.

### Fixed

- Unary `+` and `-` now select integer overloads for `int64_t` operands.
- Iterator registration correctly infers whether a free function's first argument is a scope or a
  script callback, and void callbacks no longer create a phantom stack value.
- Iterator blocks accepting void callbacks can contain ordinary effect commands.

## [1.2.0] - 2026-06-27

### Added

- Registration for custom arithmetic value types, implicit conversion edges, and overloaded named
  functions and operators.
- Per-type arithmetic block reducers and priorities used by `parse<T>()` and nested blocks.
- A standalone `vec4` arithmetic example covering same-type and mixed scalar/vector expressions.

### Changed

- Function and operator overloads are resolved by scope, argument types, conversion cost, and
  priority.
- Conditional children in arithmetic blocks are skipped while preserving the `ADD`/`MUL` identity.

### Removed

- Legacy `DEVILS_SCRIPT_OUTER_NAMESPACE` / `DEVILS_SCRIPT_INNER_NAMESPACE` wrapping; the public API
  now consistently uses the `devils_script` namespace.

## [1.1.1] - 2026-06-24

### Changed
- Build flags no longer leak onto consumers: `devils_script_options` is now linked `PRIVATE` to the
  library (arch, warnings, RTTI, LTO, MSVC runtime stay internal); only the C++20 requirement and
  `tavl` propagate via `PUBLIC`.
- Replaced the hand-written `/MD` / `/MDd` flags with a guarded `CMAKE_MSVC_RUNTIME_LIBRARY` default
  (DLL runtime), so an embedding project can choose the static runtime instead.
- Release archives are now built fat so they link with or without consumer LTO: GCC
  `-ffat-lto-objects`, MSVC `/GL` at compile paired with `/LTCG` at archive and link time.

### Added
- `DS_ARCH` cache variable (`OFF` / `AVX` / `AVX2` / `NATIVE`, default `AVX`) selecting the ISA
  baseline for devils_script's own sources, mapped to the right GCC/Clang/MSVC flags. Applied
  PRIVATE — no ABI impact, consumers pick their own arch.

## [1.1.0] - 2026-06-24

### Added
- `execute` in/out scalar/object arguments: when a call site passes a bare `ctx:saved:x` /
  `ctx:arg:x` lvalue, the sub-script's final value is written back into the caller's slot (a computed
  expression stays by-value).
- `execute` in/out list bindings: a sub-script's `ctx:list:name` can be bound to the caller's
  same-named list (`execute = { sub, name }`); mutations land back in the caller. Sub-scripts may also
  use their own lists (a frame stacked above the caller's).
- Parse-time peak-usage estimation on `script_container`: `max_stack`, `max_saved`, and `max_lists`
  — each accounting for `execute` nesting — so callers can size contexts or bucket scripts by cost.
- `context(stack_capacity, saved_capacity)` constructor for explicitly sizing the operand and
  saved-value stacks (e.g. from `max_stack` / `max_saved`). The default constructor is unchanged.
- Parse-time upper-bound check (`parse_context::max_stack_limit` / `max_saved_limit`) rejecting a
  script that needs more stack/saved slots than allowed.
- Runtime type check on saved-value reads (`ctx:saved:x`): reading a slot that was never written or
  holds the wrong type now throws, matching the existing check on argument reads.
- Upfront context-size check in `process()`: a too-small context fails immediately with a clear
  message instead of overflowing mid-run.

### Changed
- Eliminated the three remaining per-script side tables (`subscripts`, `list_pipeline_ops`,
  `command_names`) by packing their data into opcode arguments, immediate-data instruction slots, and
  the VM stack — smaller compiled containers.
- Frame-local VM registers (`arg_base` / `saved_base` / `list_base`, alongside `frame_base`) so a
  sub-script's arguments, saved values, and lists never clobber the caller's.
- Moved all non-template `inline` definitions out of the public headers into translation units (new
  `context.cpp` / `common.cpp`); dropped the now-redundant `inline` keyword from template functions.
- Normalized the whole repository to LF line endings and added `.gitattributes` to keep it that way.
- Link-time optimization now passes a per-compiler value at both compile and link: GCC `-flto=auto`,
  Clang `-flto=thin`.

### Fixed
- Crash / heap corruption when a list-pipeline callback (`filter` / `map` / a reducer) executed a
  list-using sub-script: growing `ctx->lists` reallocated the vector and dangled the reference the
  pipeline held across the call. `create_lists` now reserves `max_lists`, so it never reallocates.
- Reject (at parse time) binding the list a pipeline is currently iterating to an executed
  sub-script, which would let the sub mutate the live list mid-iteration.

## [1.0.0]

Initial release: compiled script containers, a stack VM with safe/unsafe opcode variants, block
forms, iterators, context values/arguments/lists, script-in-script `execute`, description and
introspection, a deterministic PRNG, and benchmarks.
