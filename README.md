# devils_script

`devils_script` is a C++20 embeddable script system inspired by Paradox-style game scripts.
It is designed for low-overhead calls into registered C++ functions, typed scope navigation,
iterator blocks, script-in-script calls, and description/introspection of compiled script
containers. Compiled scripts split into a runtime-minimal `script_container` and a
description-carrying `container`, so production builds can ship the stripped form to cut memory.

Dependencies:
- C++20 standard library
- [tavl](https://github.com/devildevilson/tavl) for parsing
- [doctest](https://github.com/doctest/doctest) for tests only

See `examples/` and `tests/` for complete usage examples.

## Building

```sh
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DDS_BUILD_TESTS=ON -DDS_BUILD_EXAMPLES=ON
cmake --build build-release --target devils_script_tests devils_script_benchs devils_script_execute_bench
./build-release/devils_script_tests
./build-release/devils_script_benchs
./build-release/devils_script_execute_bench
```

For a debug build, use `-DCMAKE_BUILD_TYPE=Debug` and a separate build directory.

### Build options

The library's own compile flags (ISA, warnings, RTTI, LTO, MSVC runtime) are applied **privately** and
do not leak onto a consumer that links `devils_script`. The C++20 requirement, `tavl`, the numeric
width, the batch size, and version definitions propagate through the library target.

| Option | Default | Meaning |
| --- | --- | --- |
| `DS_ARCH` | `AVX` on x86, `OFF` otherwise | ISA baseline for devils_script's own sources: `OFF`, `AVX`, `AVX2`, `NATIVE`. No SIMD intrinsics live in the headers, so this has no ABI impact and consumers pick their own arch. |
| `DS_IGNORE_FP_ENV` | `ON` | GCC/Clang: build devils_script's own sources with `-fno-math-errno -fno-trapping-math`. Results are bit-identical; math no longer sets `errno` and FP exception flags are not preserved, which lets more column operations vectorize (`sqrt`, `floor`/`ceil`/`trunc`/`round`, `max`/`min`). Turn it off if the host reads `errno` after math or unmasks FP exceptions. |
| `DS_32BIT` | `OFF` | Use `int32_t` / `float` for script numbers instead of `int64_t` / `double`. This changes the public stack layout and propagates to consumers. |
| `DS_BATCH_SIZE` | `64` | Maximum number of rows in an independent batch, 1 to 1024. Sets the width of its `std::bitset` mask and the capacity of its temporary buffers, which live on the C++ stack (about 8 KiB per 64 rows). |
| `DS_BUILD_TESTS` | `ON` | Build the doctest test suite. |
| `DS_BUILD_EXAMPLES` | `ON` | Build the examples. |
| `DS_VERSION_FALLBACK` | `0.0.0` | Version used only when the source is built outside a Git checkout. |

In release configs the static archive is built **fat** (GCC `-ffat-lto-objects`, MSVC `/GL` + `/LTCG`),
so it links into a consumer whether or not that consumer enables LTO. The MSVC C runtime defaults to the
DLL runtime via `CMAKE_MSVC_RUNTIME_LIBRARY`; set that variable to override (e.g. for the static runtime).

### Versioning

CMake reads the nearest reachable `vMAJOR.MINOR.PATCH` tag. At a tag, both `PROJECT_VERSION` and
`DS_VERSION` contain that release version. Later commits retain the numeric tag in `PROJECT_VERSION`
and get a descriptive SemVer string in `DS_VERSION`, for example `1.2.1-dev.2+g59cfa69`. A modified
tree adds `.dirty`. Reconfigure after creating a release tag.

The same values are available to C++ consumers that link the CMake target as
`devils_script_version`, `devils_script_version_major`, `devils_script_version_minor`, and
`devils_script_version_patch`, with corresponding `DEVILS_SCRIPT_VERSION*` macros. Source archives
without Git metadata can set `-DDS_VERSION_FALLBACK=1.3.0` when configuring.

## Basic Usage

Register C++ functions in a `devils_script::system`, parse a script into a `container`,
then execute that container with a `context`.

```cpp
int32_t func1(int32_t a, int32_t b) { return a + b; }

struct character {
  int32_t strength;
  character* liege;
};

template <typename T>
struct handle {
  T* ptr;
  std::size_t type;

  T& operator*() const { return *ptr; }
  bool valid() const { return ptr != nullptr; }
  // Used by `==`, `switch`, `is_in`: two handles to one character are equal whatever their `type`.
  bool operator==(const handle& other) const { return ptr == other.ptr; }
};

handle<character> liege(handle<character> cur) { return handle<character>{cur.ptr->liege, cur.type}; }
int32_t character_strength(handle<character> cur) { return cur.ptr->strength; }

devils_script::system sys;
sys.init_basic_functions();
sys.init_math();

sys.register_function<&func1>("func1");
sys.register_function<&liege>("liege");
sys.register_function<&character_strength>("strength");

// parse<RETURN_T, ROOT_T>(script_name, source); the name is used in error messages.
auto script = sys.parse<double, handle<character>>("my_script", "liege:strength + func1(1, 2)");

devils_script::context ctx;
ctx.set_arg(0, handle<character>{root, 0});
script.process(&ctx);
double result = ctx.get_return<double>();
```

### Streaming parse

Text that arrives in pieces (a console, a socket, a large file read in chunks) can be compiled row
by row with a `tavl::parser` and a `parse_context`:

```cpp
tavl::parser p;
sys.configure_parser(p);
devils_script::system::parse_context pc;
devils_script::container script;
pc.init<double, handle<character>>(sys, script);

p.flush(chunk);          // as text arrives; p.finish() after the last piece
for (;;) {
  auto [ev, err] = sys.parse("my_script", p, pc, script);
  if (!err.no_error()) { /* this row was rejected and reported; the rest goes on */ }
  if (ev.type == tavl::event_type::eof) break;
  if (ev.type == tavl::event_type::not_enought_data) { /* flush more, or finish() */ }
}
```

Each row is checked when it arrives; a bad row is reported through the error callback and left out.
At the end of the stream the accepted text is compiled once more as a whole, so the final `script`
is exactly what `sys.parse<double, handle<character>>("my_script", text)` makes of the accepted rows:
the same result, the same rolls, the same commands. Until then `script` is built row by row and is
only close to it — the root fold picks its overload per row (`1` then `2.5` is integer + double, not
one double sum), and a top-level `condition` row guards only the rows after it.

Scope types are expected to be at most 16 bytes and trivially copyable. The built-in validity
checks use common forms such as `valid()`, `is_valid()`, and `operator bool`; registration
can also provide a custom validity predicate.

`devils_script` intentionally ignores pointer constness when matching function signatures.

## Numbers

A script has two number types: an integer (`script_int_t`) and a floating-point value
(`script_float_t`). A literal written without a fraction or an exponent is an integer wherever it
appears - the surrounding block does not change how it is read, so `9007199254740992 ==
9007199254740993` is false rather than losing both operands to the same double. Integers can also be
written in hexadecimal, octal or binary: `0x1f`, `0o17`, `0b101` (the prefix letter in either case).
An integer literal has to fit `script_int_t`: `9223372036854775808` is a syntax error, not a double -
write `9223372036854775808.0` for that, and `-9223372036854775807 - 1` for the smallest `int64_t`.

Integer arithmetic is exact and wraps two's complement on overflow. `%` rejects division by zero as a
script error instead of trapping, and `x % -1` is 0 (so `INT_MIN % -1` cannot trap either). Mixing an integer with a floating-point value
converts the integer side; nothing converts the other way on its own, so `1.5 > 1` compares 1.5
against 1.0 rather than truncating.

`/` is the exception: it has no integer overload at all, so both operands convert and the result is
floating-point. That means an integer-returning script cannot end in a division by accident - going
back is explicit, with `to_int`:

```cpp
sys.parse<double, void>("script", "7 / 2");            // 3.5
sys.parse<int64_t, void>("script", "to_int = { 7 / 2 }");  // 3
sys.parse<int64_t, void>("script", "7 / 2");           // throws: `/` does not produce an integer
```

Both widths are a build-time choice. By default `script_int_t` is `int64_t` and `script_float_t` is
`double`; `-DDS_32BIT=ON` makes them `int32_t` and `float`. The setting changes the layout of stack
values, so it propagates to consumers - build the library and everything using it the same way.
Registered C++ signatures do not change: an `int64_t` getter or a `std::function<double(city*)>`
callback is mapped onto whichever width the build selected.

## Arithmetic Types

`init_math()` registers the default arithmetic model for the two number types. The parser keeps
them distinct, resolves overloaded functions by signature, and may use implicit conversions
only along edges registered in the `system`. The built-in default conversion is integer to
floating-point; custom value types do not get casts automatically.

To make a custom value participate in arithmetic:

1. Mark it as a script arithmetic value type with `is_script_arithmetic_type<T>`.
2. Register the arithmetic block reducer with `register_arithmetic_type<T>(block_name, priority)`.
3. Register explicit implicit conversions, for example `double -> vec4`.
4. Register the overloads the language may call: `ADD`/`MUL` block reducers, named functions, and
   symbolic operators such as `+`, `-`, `*`, `/`.

```cpp
struct vec4 {
  float x;
  float y;
  float z;
  float w;

  explicit vec4(double v) : x(float(v)), y(float(v)), z(float(v)), w(float(v)) {}
};

namespace devils_script {
template <>
struct is_script_arithmetic_type<::vec4> : std::true_type {};
}

vec4 vec_add(vec4 a, vec4 b);
vec4 vec_sub(vec4 a, vec4 b);
vec4 vec_mul(vec4 a, vec4 b);
vec4 vec_div(vec4 a, vec4 b);
vec4 vec_mul_scalar(vec4 a, double b);
vec4 scalar_mul_vec(double a, vec4 b);

devils_script::system sys;
sys.init_basic_functions();
sys.init_math();

sys.register_arithmetic_type<vec4>("ADD", 30);
sys.register_implicit_conversion<double, vec4>();

sys.register_function<&vec_add, void>("ADD");
sys.register_function<&vec_mul, void>("MUL");

const devils_script::system::operator_props mul_props{
  12,
  devils_script::system::command_data::math_ftype::binary,
  devils_script::system::command_data::associativity::left
};
const devils_script::system::operator_props add_props{
  11,
  devils_script::system::command_data::math_ftype::binary,
  devils_script::system::command_data::associativity::left
};

sys.register_operator<&vec_mul, void>("*", mul_props);
sys.register_operator<&vec_div, void>("/", mul_props);
sys.register_operator<&vec_add, void>("+", add_props);
sys.register_operator<&vec_sub, void>("-", add_props);
sys.register_operator<&vec_mul_scalar, void>("*", mul_props);
sys.register_operator<&scalar_mul_vec, void>("*", mul_props);

auto script = sys.parse<vec4, void>("script", "a + scalar_b * c");
```

`HT=void` is intentional for free functions whose first argument is a value such as `vec4`; otherwise
the registration logic may treat the first argument as a scope type. The resolver does not invent
commutativity: if both `vec4 * double` and `double * vec4` are valid, register both overloads.

`register_arithmetic_type<T>("ADD", priority)` does not create the `ADD` function. It tells
`parse<T>()` and arithmetic blocks which reducer name to use when a block of values must collapse
to `T`, so that function must also be registered. `MUL` is registered separately because explicit
`MUL = { ... }` blocks and `*` operators use their own overloads.

Conditional arithmetic children are skipped without changing the fold identity: `ADD` uses `0`,
`MUL` uses `1`. For a custom arithmetic type this means a conditional `MUL` with no active value
requires an implicit conversion from the numeric identity to that type, usually `double -> T`.

See [examples/arithmetic_types.cpp](examples/arithmetic_types.cpp) for a complete standalone example
with scalar/vector overloads and explicit conversion rules.

## Script Features

- Typed function registration with automatic scope inference.
- Calls as `f = x`, `f = { ... }`, `f{ ... }` and `f(...)`. A function registered with argument names
  takes them by name in braces, `f{ base = 1, bonus = 2 }`, and by position in parentheses or `f = x`,
  `f(1, 2)`; braces reject unknown, repeated and positional entries.
- Scoped calls with `:` and dotted scope paths, for example `country.leader:age`.
- Nullable scoped calls with `?=`, which skip invalid branches and return a typed default.
- Prefix, postfix, binary, and literal custom operators through `register_operator`.
- Arithmetic, comparison, boolean, trigonometric, and numeric builtins via `init_math()`.
- Block forms such as `value_or`, `select`, `sequence`, `switch` (a last case without `value` is the
  default), and weighted `random`. Random weights must be finite and non-negative.
- Iterator registration with named subblocks through `register_function_iter`.
- Context values through `ctx_save`, `ctx_save_as`, and `ctx:saved:name`.
- Script arguments through `ctx:arg:name`, `ctx_set`, and `ctx_set_as`.
- Context lists with add/filter/map/first/count/min/max style pipelines.
- Static string tokens, quoted strings, enum literal parsing, and typed literal checks.
- Script-in-script calls with `execute = { script_name, arg = value, ... }`, including in/out scalar
  arguments and in/out list bindings; sub-scripts are resolved by name through a user-installed
  resolver (see *Script-in-script calls* below).
- Debug helpers `assert` and `trace`; runtime errors report `script '<name>' @ line:column`, syntax
  and compile errors `@ line:column` of the node they happened in.
- `chance` and `random` mix the script seed, occurrence salt, `context::prng_state` and
  `context::random_stream`. Assign the stream from a stable input identity or domain key. Batch
  positions and worker IDs can change between runs. Iterator and list callbacks derive their own frame
  state. The four-key roll changes values generated by the previous three-key roll.
- Safe and unsafe opcode variants; `system::toggle_safety()` disables stack safety checks
  for lower overhead after scripts are trusted.
- Command peephole optimization enabled by default; `system::toggle_optimizations()` is available
  for diagnostics and before/after benchmarks.
- Copyable and movable compiled `container` objects, reusable across many `context` runs.

### Conditions and scopes

A block's `condition` guards that block, and it is checked from inside the block's scope. For a call
that opens a scope the order is:

1. call the scope function (`liege`);
2. with `?=`, stop here if the returned handle is invalid; with `=`, an invalid handle is a runtime
   error (`Scope handle '...' is invalid`) as soon as anything uses it;
3. evaluate `condition` in the new scope;
4. run the body if it is true;
5. leave the scope.

```
liege = { condition = { age > 30 }, add_gold = 10 }    # checks the liege's age
liege ?= { condition = { age > 30 }, add_gold = 10 }   # the same, and does nothing without a liege
{ condition = { age > 30 }, add_gold = 10 }             # an anonymous block: the current scope
```

Where the block is a value, a false condition skips it the way the enclosing fold expects: `ADD`
adds nothing, `MUL` multiplies by one, `AND` goes on with true, `OR` with false, and a string or
object block moves to its next child. In an effect block the remaining siblings still run. A block
that holds nothing but its `condition` is a compile error: `liege({ condition = ... }, add_gold(5))`
would guard an empty block and run `add_gold` regardless.

`switch` is a shorthand for `select`: `switch = { value = X, { value = Y, ... } }` behaves like
`select = { { condition = { X == Y }, ... } }`. Case values and bodies run in the enclosing scope; the
switch value is only compared, it does not become `this`.

A callback that returns a value (`value`, `filter` of an iterator) cannot carry its own `condition`:
it has to produce a value for every element. Put the condition on a nested block,
`value = { { condition = X, ... }, ... }`, to skip that part of the value, or use the iterator's
`filter` to skip the element.

`ctx`, `ctx:list` and `ctx:arg` open service scopes so that their functions resolve. `prev` skips
them: inside `liege = { ctx = { ... } }`, `prev` is the scope before liege.

## Processing a batch

`script.process_batch(contexts)` completes each root context in the supplied order. Use this mode
for native calls or diagnostics that share observable state between inputs.

`script.process_batch(contexts, devils_script::batch_order::independent)` runs contexts side by side
where that pays off. Supply up to `script_container::max_independent_batch_size` distinct contexts
with independent state, including the state used by their callbacks. After resolving overloads and
optimizing the bytecode, the compiler finds straight-line regions made of typed loads of `ctx:arg`
and `ctx:saved`, constants, `chance`, builtin math, host functions registered for batching (below)
and `ctx_save` of their results. Contexts that reach the start of such a region together run it as
columns: intermediate values and saved locals stay in typed columns until the region ends, then the
saved slots, the live stack values or the return value are written back. A region is bounded by the
values alive at once (32 columns), not by its length, so a whole shape script with a dozen locals is
usually one region. A rooted script takes the root's push and erase into the region; scope functions
read the root in place. Between regions each context runs on its own up to the next region start, so
native calls, control flow and lists cost what they cost in `process()`; branches execute only for
contexts that take them. A script without such a region is simply run context by context. Both modes
use the same compiled container as `process()`, and `script_container::has_batch_region(pc)` tells
whether a region starts at a command.

A region publishes nothing until all of it has succeeded. When an input is malformed, a scope handle
is invalid or a host function throws for some context, the region steps back and those contexts run
the same commands on the scalar path, which reports the error exactly as `process()` does.

### Host functions in columns

Builtin math is matched by its exact handler, so an operator or function the host registers, even
one replacing a builtin, stays on the scalar path until the host opts it in:

```cpp
sys.register_batch_operator<&det_add>("+", sum_props);   // or register_batch_operator(name, "like")
sys.register_batch_function<&det_sin>("sin");
sys.register_batch_function<&get<&shape_input::x>>("x"); // a scope function: reads its scope's data
```

The signature is checked at compile time: up to six operands that are numbers, integers or bools,
optionally after a scope handle (a scope function or a member function), and a number, integer or
bool result. Everything else is the host's promise, because a column calls the function for many
contexts in a row, possibly twice for a context that falls back to the scalar path, and never in the
order a `process()` loop would. Register a function for batching when:

- **its result depends only on its operands and on data reached through its scope handle**, and that
  data does not change during the batch;
- **it changes nothing observable**: no counters, logs, caches visible to scripts, random draws or
  writes through the scope; a call that runs twice or out of order must not matter;
- **it can throw, but deterministically**: the same operands throw the same error, so the scalar
  rerun reports it (`clamp` with reversed bounds, integer `%` by zero). Cheap checks are fine; the
  exception path is the slow path;
- **it is reentrant**: it may run another batch, but it must not touch the contexts of this one.

The opt-in belongs to the C++ function: every call of it this system compiles may run as a column,
under any name. Column and scalar results are bit-identical except for NaN: either path returns a
NaN, but which operand's NaN an operation propagates is unspecified.

### Batch inputs

Writing the same inputs into every context costs about as much as running a short script. Bind them
instead: `process_batch(contexts, inputs)` takes `batch_input`s that give a saved slot either one
value per context or one value for all of them:

```cpp
const std::array inputs{
  devils_script::batch_input::rows<double>(script.find_saved("x"), xs),     // xs[i] for contexts[i]
  devils_script::batch_input::common<double>(script.find_saved("radius"), r),
};
script.process_batch(rows, inputs);   // independent by default
```

The batch behaves as if each context had the values written with `set_saved` first. Column regions
read the spans in place; a context receives the values only when it leaves column execution or a
region writes one of the bound slots, so after the batch a bound slot of a context may still hold an
older value. The spans are borrowed for the call.

### Allocation-free batches

Column regions need scratch storage for their columns. Without help each independent call allocates
it while a region runs and frees it on return. Pass a `batch_workspace` to keep it between calls:

```cpp
devils_script::batch_workspace workspace;   // one per thread or per worker
for (auto& chunk : chunks) script.process_batch(chunk, inputs, devils_script::batch_order::independent, &workspace);
```

Once the workspace has grown to the widest region it runs, a batch allocates nothing (checked by
`devils_script_batch_allocations`). It keeps its size, reported by `bytes()`, until `release()` or its
destruction. A workspace serves one call at a time; a nested batch that gets the same workspace while
it is in use runs with storage of its own.

Measured on 64 contexts (Release, `devils_script_batch_bench`, against a `process()` loop): arithmetic
over arguments 2.8–3.7×, scope functions registered for batching 2.1–2.8× (plain native calls stay
at 1×), a script with `ctx_save` locals 3.7–4.4×, branches 0.9–1.2×. Binding five saved inputs with
`batch_input` instead of writing them with `set_saved` makes the whole call 2.7× faster.

On a script error, the operation completes earlier inputs and reports the exception from the first
failing input in the supplied order. In independent mode later contexts may already have made
progress. Discard results from the failing context onward. The caller owns context storage and can
reuse it across batches. The executor creates no workers.

### Example: distance fields over a grid

[examples/sdf_fields.cpp](examples/sdf_fields.cpp) runs three shape scripts taken from a terrain
generator (devils_engine, GN09 playground): a capsule, a yawed box and a tilted rubble stone. Each
script turns a sample point and the shape's parameters into a signed distance, and the generator
evaluates it over large grids of points with `process_batch(independent)`. The point and the
parameters are one record whose fields are registered as functions of the scope through one getter
template, so a script names them bare; intermediate values go through `ctx_save` / `ctx:saved:`.
The getters only read the record, so they are registered for batching and each shape compiles to a
single column region:

```cpp
struct shape_input { double x, y, z, a_x, a_y, a_z, b_x, b_y, b_z, radius; /* ... */ };
struct shape_ref { const shape_input* in; bool valid() const { return in != nullptr; } };

template <double shape_input::*field>
double get(shape_ref s) { return s.in->*field; }

sys.register_batch_function<&get<&shape_input::x>>("x");
sys.register_batch_function<&get<&shape_input::radius>>("radius");
// ... one line per field
```

```
{
 ctx_save = { dx = b_x-a_x, dy = b_y-a_y, dz = b_z-a_z, px = x-a_x, py = y-a_y, pz = z-a_z }
 ctx_save = { t = clamp((ctx:saved:px*ctx:saved:dx+ctx:saved:py*ctx:saved:dy+ctx:saved:pz*ctx:saved:dz)/max(ctx:saved:dx*ctx:saved:dx+ctx:saved:dy*ctx:saved:dy+ctx:saved:dz*ctx:saved:dz,1e-12),0,1) }
 ctx_save = { qx = ctx:saved:px-ctx:saved:t*ctx:saved:dx, qy = ctx:saved:py-ctx:saved:t*ctx:saved:dy, qz = ctx:saved:pz-ctx:saved:t*ctx:saved:dz }
 sqrt(ctx:saved:qx*ctx:saved:qx+ctx:saved:qy*ctx:saved:qy+ctx:saved:qz*ctx:saved:qz)-radius
}
```

The example checks the capsule against the same formula written in C++.

## Script-in-script calls

A script can invoke another, already-compiled script through `execute`. Sub-scripts are resolved
by name at parse time via a resolver installed on the `system`; the resolver hands back a
caller-owned `const script_container*` (its lifetime must outlive the caller).

```cpp
sys.set_script_resolver([&](std::string_view name) -> const devils_script::script_container* {
  auto it = registry.find(std::string(name));
  return it == registry.end() ? nullptr : it->second;
});

// addup is a separately compiled script: "ctx:arg:base + ctx:arg:bonus"
auto caller = sys.parse<double, void>("caller", "execute = { addup, base = 10, bonus = 5 }");
```

Named arguments are matched by name and type to the sub-script's declared `ctx:arg:` arguments
(with the usual numeric conversions). If the sub-script has a root scope it is fed implicitly from
the caller's current scope, type-checked against the caller. The return type is checked against the
caller's context. At runtime the call frame is just C++ locals plus a stack-base offset
(`context::frame_base`), so no stack copy is made and nesting composes.

A sub-script may use its own lists (their frame is stacked above the caller's) and may bind the
caller's lists in/out by name (`execute = { sub, mylist }`, matched to the sub's `ctx:list:mylist`).
A scalar/object argument is passed in/out — the sub's final value is written back into the caller's
slot — when the call site gives it a bare `ctx:saved:x` / `ctx:arg:x` lvalue; a computed expression
is by-value. A list-pipeline callback (`filter`/`map`/`sum`/…) may itself `execute` a list-using
sub-script, with one rule: it cannot bind the very list it is currently iterating (rejected at parse).

`describe()` shows the value of an `execute` node and performs none of the sub-script's effects. To
describe what is inside the sub-script as well, see `find_container` in
[Description and Introspection](#description-and-introspection).

Things that are easy to miss:

- **Arguments are evaluated in the sub-script's parameter order, not in the order the call lists
  them.** The sub-script's parameter order is the order its `ctx:arg:` names first appear in its
  source. With `sub` = `ctx:arg:a * 10 + ctx:arg:b`, the call `execute = { sub, b = f, a = g }` runs
  `g` before `f`. The result does not depend on it; side effects of native calls in the arguments do.
- **A caller is compiled against the sub-script's signature** — the names and types of its arguments
  and lists, in order, and its return type. Re-parsing a sub-script in place (the usual way to write
  a recursive script: parse a stub, install it, then parse the real body under the same name) is fine
  as long as the signature stays the same; otherwise the call fails at run time with "changed since
  this script was compiled", and the caller has to be recompiled. A recursive script's stub must
  therefore declare the same arguments and lists, with the same types, as the real one — a list the
  stub only clears has no element type yet and does not match a `double` list.
- Only `execute` runs a script inside a running one. Calling `process()` from a native function on
  the context that is already running a script throws; use another `context` for that.

## Memory model and deployment

A freshly parsed script is a `container`: it carries the executable command stream **and** a
parallel description tree for tooling. For deployment you can drop the description data:

- `container::strip_description()` returns a runtime-minimal `script_container` (commands, source
  locations, argument/saved/list metadata, the deduplicated `string_pool`, and the script name —
  enough to `process()` and to report `script '<name>' @ line:column` on error).
- `shrink_to_fit(...)` (free function over a `span` of containers or script_containers) compacts
  the backing storage.
- `system::reserve_from_hint(container*, block_count, token_bytes)` pre-reserves the command and
  string buffers before codegen — useful when parsing many small scripts.
- `script_container::max_stack` / `max_saved` / `max_lists` / `max_args` record the peak operand-stack,
  saved-value, list, and argument-frame depth a script needs (accounting for `execute` nesting). Size a
  `context(stack_capacity, saved_capacity)` from them — or bucket scripts into nesting classes — and
  `process()` rejects an undersized context up front instead of overflowing mid-run.

This split is why most runtime-facing signatures take `const script_container*`: the engine runs
the stripped form, while `container` is only needed where descriptions are produced or consumed.

**String values do not own their text.** A string a script produces from a literal or a name is a
`std::string_view` into the compiled container's `string_pool`; a string returned by a native function
points wherever that function's storage is. Such a view can end up in the return value, a saved slot,
an argument slot or a list, and it is valid only as long as the storage behind it: destroying or
re-parsing the container (assigning a new one to the same variable included) leaves every string that
came from its pool dangling. Copy a string result into a `std::string` before the container goes away,
and keep native string storage alive for as long as contexts may hold views of it.

## Description and Introspection

`container::describe` explains a script in a given context without performing it: what every node is
worth, which parts would run, and what the effects would be. It is meant for tooltips ("+20 gold, of
which 5 from ..."), previews and editors.

```cpp
script.describe(&ctx, [](const ds::container::description_entry& e) {
  // called for every node, parents before children
});
```

It visits the whole script, including the parts this run would skip. `e.applies` tells them apart:

| `applies` | meaning |
| --- | --- |
| `yes` | the script runs this node |
| `no` | it does not: an untaken `select` branch, a block with a false `condition`, the operands after a logic block is decided, everything after an exception |
| `unknown` | it depends on something the description does not know, such as a hidden roll |

`e.value` is the value of the node. A node that opens a scope (`liege = { gold }`) has the object in
`e.value` and the outcome of its block in `e.result`; for other nodes both are the same. `e.scope` is
the object the node works on. When there is no value, `e.reason` says why (`effect`, `per_element`,
`random`, `invalid_scope`, `failed`, `depends`, `no_value`) and `e.error` holds the message of an
exception. A failing node does not hide the others.

- **Effects** are not performed. Their arguments are evaluated and are the children of the effect node.
- **Iterators and list operations** have their own value, and their body is described once, for an
  element that is not known: what does not depend on the element has a value, the rest is
  `per_element`. For `every_vassal = { effect = { add_gold = 50, add_prestige = age } }` that gives 50
  for the gold and `per_element` for the age. An effect iterator is not called at all.
- **`random` and `chance`** keep their outcome to themselves. Each branch of `random` is described
  and has its probability in `e.chance`.
- **`make_table`** collects the values and scopes of the nodes that may run, indexed by node.

`describe_options` changes what is shown:

| option | effect |
| --- | --- |
| `reveal_random` | show the outcome the next `process()` on this context would roll |
| `iterations` | for debugging: after the general description, repeat the body of a value iterator or list operation for its first N elements, numbered in `e.iteration` |
| `find_container` | returns the `container` of a script called through `execute`; its nodes then appear under the `execute` node, with `e.script` naming the script they belong to |
| `execute_depth` | how many scripts deep to follow `find_container` |

`describe()` works on a copy of the context and leaves the original as it was. It does call value
functions and value iterators, also in branches that a real run would skip, so these must not change
anything. A skipped call whose scope or argument object is not valid is not made.

`system::dump_registered_functions()` lists every registered overload: scope, return type, arguments
with their names and optionality (`base: double, bonus: double?`), iterator callbacks with element and
result types (`value: (city*) -> double`), whether it folds a variadic block, whether a batch runs it in
columns, and the C++ signature. Builtin forms with their own syntax (`select`, `execute`, `AND`, ...)
and functions registered from a hand-built `command_data` are marked `form=special`. Pass
`dump_format::json` for the same data as JSON for editors and documentation generators.

### Execution counts

`script_profile` (`devils_script/profile.h`) runs a script and counts every command it executes, by
source position, including iterator and list callbacks and scripts called through `execute`:

```cpp
ds::script_profile profile;
for (auto* ctx : contexts) profile.process(script, ctx);   // instead of script.process(ctx)
std::cout << profile.report();
```

```
rewards: 1000 runs
     calls     commands   share  where
      1000       101000   10.1%  rewards @ 1:1
    100000       100000   10.0%  rewards @ 2:3
     50000        50000    5.0%  rewards @ 3:37
```

`calls` is how often a position was entered, `commands` how many commands ran there - the
interpreter's work on that line. The counts are exact; time is left to the caller around whole runs,
since one command costs less than reading a clock. The plain `process()` carries no profiling code;
`process_batch()` and `describe()` are not profiled.

Keep every profiled container, including scripts called through `execute`, alive at the same address
until the profile is destroyed or cleared. Call `profile.clear()` before recompiling a container in
place so the counts refer to the source that produced them.

## Benchmarks

Three standalone benchmark targets (no test framework):

- `devils_script_benchs` — parse, execution, unsafe execution, and description traversal on the
  scripted scenario shared with the tests. Description benchmarks compare the default context
  against one sized from `max_stack` / `max_saved` (`describe sized`). Pass `--script-function`
  to compare iterator callbacks using `script_function` instead of `std::function`.
- `devils_script_execute_bench` — script-in-script (`execute`) call overhead: inline-vs-execute
  baselines, rooted calls, nesting depth, fan-out, and a switch-heavy sub-script.
- `devils_script_process_bench` — execution/codegen microbenchmarks, hand-simplified equivalents,
  and two runtime-only opcode prototypes. Pass `--disassemble` to print the generated streams.
- `devils_script_batch_bench` — one script over 64 inputs: a `process()` loop against
  `process_batch` ordered and independent, in safe and unsafe mode, for arithmetic, `chance`,
  branches, native calls, batch-registered scope functions and `ctx_save` locals, then `set_saved`
  against `batch_input`. Batch results are checked against `process()` first. `--reps N` sets
  the runs per trial.

```sh
cmake --build build-release --target devils_script_benchs devils_script_execute_bench devils_script_process_bench devils_script_batch_bench
./build-release/devils_script_benchs
./build-release/devils_script_execute_bench
./build-release/devils_script_process_bench
./build-release/devils_script_batch_bench
```

`devils_script_batch_bench` on a Release build (microseconds per run of all 64 inputs, safe mode):

| scenario | `process()` loop | independent batch | speedup |
| --- | ---: | ---: | ---: |
| arithmetic on arguments | 4.67 | 1.35 | 3.48× |
| the same, rooted script | 5.54 | 1.49 | 3.72× |
| integer arithmetic | 3.12 | 1.10 | 2.84× |
| `chance` and arithmetic | 3.39 | 1.40 | 2.38× |
| branch (`value_or`) | 2.66 | 2.28 | 1.16× |
| `select` with `chance` | 3.10 | 2.86 | 1.07× |
| native calls | 4.56 | 4.60 | 0.99× |
| native calls and arithmetic | 5.02 | 4.17 | 1.20× |
| scope functions registered for batching | 4.46 | 1.61 | 2.76× |
| the same with arithmetic | 4.93 | 1.50 | 3.30× |
| `ctx_save` locals | 8.76 | 1.98 | 4.41× |

Five saved inputs written with `set_saved` before the batch: 4.65 µs; bound with `batch_input`:
1.73 µs (2.68×).

Unsafe mode makes the `process()` loop cheaper, so the gains shrink (2.8× on arithmetic over
arguments). The ordered batch costs the same as the loop. The three ways are timed in turn within
each trial, so a machine-wide slowdown changes the times but not the speedup; a row marked `noisy`
had trials more than 30% apart. On a hybrid CPU (performance and efficiency cores) pin the run to one
core: `taskset -c 0 ./build-release/devils_script_batch_bench`.

## Type-safety notes

In-script typing is **nominal**, keyed on the C++ `type_name<T>()` of registered signatures. In
safe mode every call re-validates each argument and the scope against the expected type and throws
on a mismatch; unsafe mode skips those checks. The model cannot see *past* a C++ type: if many
script-domain types share one C++ type (e.g. a single `handle<entity>` with a runtime tag), the
engine treats them as one type and will not catch feeding the wrong entity to a function. Prefer a
distinct C++ type per script-domain type so safe mode can enforce the distinction.

The VM tracks the element type of lists populated by scripts. A type-changing `map` updates that
type when it runs. A typed operation reports a mismatch when a branch skips the map or a list still
contains values of a different type from a previous run. Call `context::create_lists()` to start a
run with empty lists.

Values whose type is known only at run time, such as two `ctx:arg` reads, compare like typed ones when
their types match: floats within the epsilon, strings by content. Values of different types are unequal.

Object values are compared (`==`, `!=`, `switch`, `is_in`, `remove_from`) with the type's
`operator==` when it has one, and by their bytes otherwise — padding included, so a handle without
`operator==` should have none. Types in registered signatures (results, scopes, arguments, iterator
callback arguments) are picked up on registration; call `devils_script::register_equality<T>()` for a
type that reaches scripts only as a context argument.

```cpp
struct unit {
  uint32_t id;
  uint32_t generation;   // bumped on reuse; ignored by equality
  bool valid() const { return id != 0; }
  bool operator==(const unit& other) const { return id == other.id; }
};

unit target(unit u);       // a registered function: `unit` gets its operator== on registration
sys.register_function<&target>("target");

// Compares with unit::operator==, so handles of one unit with different generations match.
auto same = sys.parse<bool, unit>("same", "target == this");
auto pick = sys.parse<double, unit>("pick", "switch = { value = target, { value = this, 1.0 }, { 0.0 } }");

struct marker {                          // reaches scripts only through ctx:arg
  uint32_t id;
  bool operator==(const marker& other) const = default;
};
devils_script::register_equality<marker>();
```

## Current Gaps

- Debugging/editor tooling is mostly exposed through primitives, not a finished tool.

## License

MIT
