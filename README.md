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
| `DS_32BIT` | `OFF` | Use `int32_t` / `float` for script numbers instead of `int64_t` / `double`. This changes the public stack layout and propagates to consumers. |
| `DS_BATCH_SIZE` | `64` | Maximum number of rows in an independent batch. Sets the width of its `std::bitset` mask and the capacity of its temporary buffers. |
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
- Scoped calls with `:` and dotted scope paths, for example `country.leader:age`.
- Nullable scoped calls with `?=`, which skip invalid branches and return a typed default.
- Prefix, postfix, binary, and literal custom operators through `register_operator`.
- Arithmetic, comparison, boolean, trigonometric, and numeric builtins via `init_math()`.
- Block forms such as `value_or`, `select`, `sequence`, `switch` (a last case without `value` is the
  default), and weighted `random`.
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
  `context::random_stream`. Assign the stream from a stable input identity or domain key. Packet
  indices and worker IDs can change between runs. Iterator and list callbacks derive their own frame
  state. The four-key roll changes values generated by the previous three-key roll.
- Safe and unsafe opcode variants; `system::toggle_safety()` disables stack safety checks
  for lower overhead after scripts are trusted.
- Command peephole optimization enabled by default; `system::toggle_optimizations()` is available
  for diagnostics and before/after benchmarks.
- Copyable and movable compiled `container` objects, reusable across many `context` runs.

## Processing a batch

`script.process_batch(contexts)` completes each root context in the supplied order. Use this mode
for native calls or diagnostics that share observable state between inputs.

`script.process_batch(contexts, devils_script::batch_order::independent)` groups contexts waiting at
the same bytecode instruction. Supply up to `script_container::max_independent_batch_size` distinct
contexts with independent state, including the state used by their callbacks. Branches execute only
for contexts that take them. The compiler prepares column handlers for selected numeric operations,
comparisons and `chance` after resolving overloads and optimizing the bytecode. These handlers
gather the active operands into typed columns, compute a column of results and write them back to
the active contexts. For straight-line regions made of typed loads, constants, `chance` and
nonthrowing arithmetic, the executor keeps intermediate results in columns until the region ends.
It validates the active inputs before computing. The instruction scheduler handles malformed inputs
with the normal VM diagnostics. Native calls, control flow and fallible operations delimit these
regions. List callbacks and `execute` frames use their existing handlers. Both modes use the same
compiled container as `process()`.

On a script error, the operation completes earlier inputs and reports the exception from the first
failing input in the supplied order. In independent mode later contexts may already have made
progress. Discard results from the failing context onward. The caller owns context storage and can
reuse it across packets. The executor creates no workers.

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

During `describe()`, an `execute` node is inspected without running its sub-script. If its value
cannot be established safely, the description reports it as unavailable.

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

## Description and Introspection

Compiled containers can be traversed without normal execution through `container::describe`.
Description entries expose node name, kind, nesting level, scope, value state, and partially
evaluated values where available. This supports tooling such as UI descriptions, previews,
debug views, and editor introspection.

`container::make_table` remains available for the older node-view style traversal; tests keep
it aligned with `describe`.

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
  See [PROCESS_OPTIMIZATION.md](PROCESS_OPTIMIZATION.md) for results and limitations.

```sh
cmake --build build-release --target devils_script_benchs devils_script_execute_bench devils_script_process_bench
./build-release/devils_script_benchs
./build-release/devils_script_execute_bench
./build-release/devils_script_process_bench
```

## Type-safety notes

In-script typing is **nominal**, keyed on the C++ `type_name<T>()` of registered signatures. In
safe mode every call re-validates each argument and the scope against the expected type and throws
on a mismatch; unsafe mode skips those checks. The model cannot see *past* a C++ type: if many
script-domain types share one C++ type (e.g. a single `handle<entity>` with a runtime tag), the
engine treats them as one type and will not catch feeding the wrong entity to a function. Prefer a
distinct C++ type per script-domain type so safe mode can enforce the distinction.

## Current Gaps

See [AUDIT.md](AUDIT.md) for the 2026-09-07 correctness audit, fixes, validation results, and
measured optimization priorities.

- More real-world examples would help document intended patterns.
- Debugging/editor tooling is mostly exposed through primitives, not a finished tool.

## License

MIT
