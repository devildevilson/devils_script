#include <doctest/doctest.h>
#include "devils_script/system.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

namespace ds = devils_script;

namespace {
struct scope { int64_t id; bool valid() const { return id != 0; } };
using arguments = std::array<int64_t, 4>; // scope id (zero for a free function), then a, b, c
struct observations {
  std::vector<arguments> calls, effects;
  std::vector<std::string_view> names;
  std::vector<int64_t> results;
} observed;

int64_t ordered(int64_t a, int64_t b, int64_t c) {
  observed.calls.push_back({ 0, a, b, c });
  return 10000 * a + 100 * b + c;
}
int64_t scoped_ordered(scope s, int64_t a, int64_t b, int64_t c) {
  observed.calls.push_back({ s.id, a, b, c });
  return 1000000 * s.id + 10000 * a + 100 * b + c;
}
void consume(int64_t a, int64_t b, int64_t c) { (void)ordered(a, b, c); }
void scoped_consume(scope s, int64_t a, int64_t b, int64_t c) { (void)scoped_ordered(s, a, b, c); }

using free_args = std::tuple<int64_t, int64_t, int64_t>;
using scoped_args = std::tuple<scope, int64_t, int64_t, int64_t>;
void on_consume(void* ptr, const std::string_view& name, const free_args& args) {
  auto& out = *static_cast<observations*>(ptr);
  out.effects.push_back({ 0, std::get<0>(args), std::get<1>(args), std::get<2>(args) });
  out.names.push_back(name);
}
void on_ordered(void* ptr, const std::string_view& name, const int64_t& ret, const free_args& args) {
  on_consume(ptr, name, args);
  static_cast<observations*>(ptr)->results.push_back(ret);
}
void on_scoped_consume(void* ptr, const std::string_view& name, const scoped_args& args) {
  auto& out = *static_cast<observations*>(ptr);
  out.effects.push_back({ std::get<0>(args).id, std::get<1>(args), std::get<2>(args), std::get<3>(args) });
  out.names.push_back(name);
}
void on_scoped_ordered(void* ptr, const std::string_view& name, const int64_t& ret, const scoped_args& args) {
  on_scoped_consume(ptr, name, args);
  static_cast<observations*>(ptr)->results.push_back(ret);
}

// Test the runtime call contract independently of parsing/optimization. A sentinel and a scope in
// an outer frame expose double consumption as well as swapped arguments. Distinct values are
// essential: sum(a, b) would hide f(pop(), pop()) on compilers choosing the wrong evaluation order.
template <typename Scope>
void check_call(ds::function_t thunk, bool has_result, bool has_effect) {
  observed = {};
  ds::context ctx;
  ds::script_container scr;
  ctx.userptr = &observed;
  ctx.frame_base = 1;
  ctx.stack.push(INT64_C(-987));
  constexpr bool scoped = !std::is_void_v<Scope>;
  if constexpr (scoped) ctx.stack.push(scope{ 7 });
  const size_t prefix_size = ctx.stack.size();
  for (const int64_t value : { 11, 22, 33 }) ctx.stack.push(value);
  if (has_effect) ctx.stack.push(std::string_view("ordered_call"));

  CHECK(thunk(0, &ctx, &scr) == (has_result ? -2 : -3));
  const std::vector<arguments> expected{ { scoped ? 7 : 0, 11, 22, 33 } };
  CHECK(observed.calls == expected);
  REQUIRE(ctx.stack.size() == prefix_size + size_t(has_result));
  if (has_result) CHECK(ctx.stack.safe_pop<int64_t>() == (scoped ? 7112233 : 112233));
  CHECK(ctx.stack.safe_get<int64_t>(0) == -987);
  if constexpr (scoped) CHECK(ctx.stack.safe_get<scope>(1).id == 7);
  if (has_effect) {
    CHECK(observed.effects == expected);
    CHECK(observed.names == std::vector<std::string_view>{ "ordered_call" });
    if (has_result) CHECK(observed.results == std::vector<int64_t>{ scoped ? 7112233 : 112233 });
    else CHECK(observed.results.empty());
  } else {
    CHECK(observed.effects.empty());
    CHECK(observed.names.empty());
  }
}

template <auto Function, typename Scope, ds::on_effect_t<decltype(Function), Scope> Effect>
void check_user_calls(bool has_result) {
  const ds::function_t thunks[] = {
    &ds::userfunc<Function, Scope, &ds::is_valid<Scope>>,
    &ds::userfunc_unsafe<Function, Scope, &ds::is_valid<Scope>>,
    &ds::userfunc<Function, Scope, &ds::is_valid<Scope>, Effect>,
    &ds::userfunc_unsafe<Function, Scope, &ds::is_valid<Scope>, Effect>,
  };
  for (size_t i = 0; i < std::size(thunks); ++i) {
    CAPTURE(i);
    check_call<Scope>(thunks[i], has_result, i >= 2);
  }
}

int64_t mark(int64_t value) {
  observed.results.push_back(value);
  return value;
}
int64_t id(scope s) { return s.id; }
double fail(int64_t value) { throw std::runtime_error(std::to_string(value)); }
bool mixed(int64_t first, std::string_view second, double third) {
  return first == 11 && second == "middle" && third == 3.25;
}

struct numeric_row {
  double a, b;
  int64_t i, j;
};
struct numeric_scope {
  const numeric_row* row;
  bool valid() const { return row != nullptr; }
};
double left(numeric_scope s) { return s.row->a; }
double right(numeric_scope s) { return s.row->b; }
int64_t left_int(numeric_scope s) { return s.row->i; }
int64_t right_int(numeric_scope s) { return s.row->j; }
double custom_add(double a, double b) noexcept { return a + b + 50.0; }
double twice(double value) { return value * 2.0; }
// Caller math opted into batching. `batch_add` differs from the builtin so a wrong fold shows.
double batch_add(double a, double b) noexcept { return a + b + 100.0; }
int64_t batch_addi(int64_t a, int64_t b) noexcept { return int64_t(uint64_t(a) + uint64_t(b) + 7); }
double batch_lerp(double a, double b, double t) noexcept { return a + (b - a) * t; }
bool batch_less(double a, double b) noexcept { return a < b; }
double plain_scale(double a) noexcept { return a * 3.0; }

void register_numeric_scope(ds::system& sys) {
  sys.register_function<&left>("a");
  sys.register_function<&right>("b");
  sys.register_function<&left_int>("i");
  sys.register_function<&right_int>("j");
}

void process_independent_batches(const ds::script_container& script, const std::span<ds::context* const> rows) {
  constexpr auto width = ds::script_container::max_independent_batch_size;
  for (size_t start = 0; start < rows.size(); start += width) {
    script.process_batch(rows.subspan(start, std::min(width, rows.size() - start)), ds::batch_order::independent);
  }
}
} // namespace

TEST_CASE("independent batch masks cover every configured lane") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  const auto script = sys.parse<double, void>("mask width", "value_or = { ctx:arg:take, ctx:arg:a * 2.0 + ctx:arg:b, 7.0 }");
  constexpr auto width = ds::script_container::max_independent_batch_size;
  std::vector<ds::context> contexts(width);
  std::vector<ds::context*> rows;
  rows.reserve(width + 1);
  for (size_t i = 0; i < width; ++i) {
    auto& ctx = contexts[i];
    const bool take = i % 2 == 0;
    ctx.set_arg(script.find_arg("take"), take);
    if (take) {
      ctx.set_arg(script.find_arg("a"), double(i));
      ctx.set_arg(script.find_arg("b"), 0.5);
    }
    rows.push_back(&ctx);
  }
  script.process_batch(rows, ds::batch_order::independent);
  for (size_t i = 0; i < width; ++i) {
    CAPTURE(i);
    CHECK(contexts[i].get_return<double>() == (i % 2 == 0 ? double(i) * 2.0 + 0.5 : 7.0));
  }
  rows.push_back(rows.front());
  CHECK_THROWS_WITH(script.process_batch(rows, ds::batch_order::independent), doctest::Contains("limit is"));
}

TEST_CASE("batch regions retain intermediate columns across bytecode instructions") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&twice>("host_twice");
  auto script = sys.parse<double, void>("columns", "ctx:arg:a * 2.0 + ctx:arg:b").strip_description();
  REQUIRE(script.has_batch_region(0));
  const auto host = sys.parse<double, void>("host boundary", "host_twice(ctx:arg:a * 2.0 + ctx:arg:b)");
  REQUIRE(host.has_batch_region(0));
  ds::context a, b;
  const std::array rows{&a, &b};
  for (const auto* program : {static_cast<const ds::script_container*>(&script), static_cast<const ds::script_container*>(&host)}) {
    a.set_arg(program->find_arg("a"), 3.0);
    a.set_arg(program->find_arg("b"), 7.0);
    b.set_arg(program->find_arg("a"), -4.0);
    b.set_arg(program->find_arg("b"), 2.0);
    process_independent_batches(*program, rows);
    for (auto* row : rows) {
      const auto actual = row->get_return<double>();
      program->process(row);
      CHECK(row->get_return<double>() == actual);
      CHECK(row->stack.size() == 0);
    }
  }
  for (auto& cmd : script.cmds) {
    if (ds::find_basicf_by_fp(cmd.fp) == ds::basicf::pushvalue) cmd.arg = ds::pack_float(5.0);
  }
  CHECK_FALSE(script.has_batch_region(0));
  process_independent_batches(script, rows);
  CHECK(a.get_return<double>() == 22.0);
  CHECK(b.get_return<double>() == -18.0);
}

TEST_CASE("a rooted script that never reads its root is one batch region") {
  for (const bool safe : {true, false}) {
    for (const bool optimize : {true, false}) {
      CAPTURE(safe);
      CAPTURE(optimize);
      ds::system sys;
      if (!safe) sys.toggle_safety();
      if (!optimize) sys.toggle_optimizations();
      sys.init_basic_functions();
      sys.init_math();
      register_numeric_scope(sys);
      const auto script = sys.parse<double, numeric_scope>("rooted", "ctx:arg:x * 2.0 + ctx:arg:y / 4.0 - 1.0");
      CHECK(script.has_batch_region(0) == optimize);   // unoptimized, each ctx:arg read sits in a context push
      const numeric_row data[] = {{1, 2, 0, 0}, {3, 4, 0, 0}, {5, 6, 0, 0}};
      std::array<ds::context, 3> batch, scalar;
      const auto prepare = [&](ds::context& ctx, const size_t i) {
        ctx.set_arg(0, numeric_scope{&data[i]});
        ctx.set_arg(script.find_arg("x"), double(i) + 0.5);
        ctx.set_arg(script.find_arg("y"), double(i) * 3.0);
      };
      for (size_t i = 0; i < batch.size(); ++i) { prepare(batch[i], i); prepare(scalar[i], i); }
      const std::array rows{&batch[0], &batch[1], &batch[2]};
      process_independent_batches(script, rows);
      for (size_t i = 0; i < batch.size(); ++i) {
        CAPTURE(i);
        scalar[i].clear();
        prepare(scalar[i], i);
        script.process(&scalar[i]);
        CHECK(batch[i].get_return<double>() == scalar[i].get_return<double>());
        CHECK(batch[i].stack.size() == 0);
      }

      // A row whose root has the wrong type takes the scalar path and fails like process() does.
      for (size_t i = 0; i < batch.size(); ++i) { batch[i].clear(); prepare(batch[i], i); }
      batch[1].set_arg(0, 7.0);
      std::string expected;
      try { ds::context probe; probe.set_arg(0, 7.0); probe.set_arg(script.find_arg("x"), 1.0); probe.set_arg(script.find_arg("y"), 1.0); script.process(&probe); }
      catch (const std::exception& e) { expected = e.what(); }
      if (safe) {
        REQUIRE_FALSE(expected.empty());
        CHECK_THROWS_WITH(process_independent_batches(script, rows), expected.c_str());
        CHECK(batch[0].get_return<double>() == scalar[0].get_return<double>());
      }
    }
  }
  // The root is read: the region cannot take pushroot in, and the result still matches.
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  register_numeric_scope(sys);
  const auto reads = sys.parse<double, numeric_scope>("reads root", "a + ctx:arg:x * 2.0 + ctx:arg:x");
  CHECK_FALSE(reads.has_batch_region(0));
  const numeric_row data[] = {{1, 2, 0, 0}, {3, 4, 0, 0}};
  ds::context first, second;
  first.set_arg(0, numeric_scope{&data[0]});
  first.set_arg(reads.find_arg("x"), 1.0);
  second.set_arg(0, numeric_scope{&data[1]});
  second.set_arg(reads.find_arg("x"), 2.0);
  const std::array rows{&first, &second};
  process_independent_batches(reads, rows);
  CHECK(first.get_return<double>() == 4.0);
  CHECK(second.get_return<double>() == 9.0);
}

TEST_CASE("batch regions access only active rows and preserve scalar diagnostics") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  const auto script = sys.parse<double, void>("branches", R"ds(value_or = {
    ctx:arg:gate > 0.0,
    ctx:arg:a * 2.0 + ctx:arg:b,
    chance + 10.0
  })ds");
  size_t blocks = 0;
  for (size_t i = 0; i < script.cmds.size(); ++i) blocks += script.has_batch_region(i);
  REQUIRE(blocks >= 3);
  std::array<ds::context, 4> frames;
  const std::array rows{&frames[0], &frames[1], &frames[2], &frames[3]};
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i]->random_stream = i;
    const bool taken = i % 2 == 0;
    rows[i]->set_arg(script.find_arg("gate"), taken ? 1.0 : -1.0);
    if (taken) {
      rows[i]->set_arg(script.find_arg("a"), double(i));
      rows[i]->set_arg(script.find_arg("b"), 7.0);
    }
  }
  process_independent_batches(script, rows);
  for (auto* row : rows) {
    const auto actual = row->get_return<double>();
    script.process(row);
    CHECK(row->get_return<double>() == actual);
  }

  rows[2]->set_arg(script.find_arg("b"), false);
  auto scalar = *rows[2];
  std::string message;
  try {
    script.process(&scalar);
  } catch (const std::runtime_error& error) {
    message = error.what();
  }
  REQUIRE_FALSE(message.empty());
  CHECK_THROWS_WITH(process_independent_batches(script, rows), message.c_str());
  CHECK(rows[0]->get_return<double>() == 7.0);
  CHECK(rows[1]->get_return<double>() >= 10.0);
  CHECK(rows[2]->current_index == scalar.current_index);
  REQUIRE(rows[2]->stack.size() == scalar.stack.size());
  CHECK(rows[2]->stack.safe_get<double>() == scalar.stack.safe_get<double>());
}

TEST_CASE("batch regions carry ctx_save writes through columns") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  const auto script = sys.parse<double, void>("saved values", R"ds({
    ctx_save = { count = ctx:arg:k + 1 }
    (ctx:saved:count + 1) * 2.0 + ctx:arg:b
  })ds");
  size_t blocks = 0;
  for (size_t i = 0; i < script.cmds.size(); ++i) blocks += script.has_batch_region(i);
  REQUIRE(blocks == 1);   // the write and the read of `count` stay in one region
  ds::context first, second;
  const std::array rows{&first, &second};
  first.set_arg(script.find_arg("k"), int64_t(3));
  second.set_arg(script.find_arg("k"), int64_t(-5));
  for (auto* ctx : rows) ctx->set_arg(script.find_arg("b"), 0.5);
  process_independent_batches(script, rows);
  CHECK(first.get_return<double>() == 10.5);
  CHECK(second.get_return<double>() == -5.5);
  CHECK(first.get_saved<int64_t>(script.find_saved("count")) == 4);
  CHECK(second.get_saved<int64_t>(script.find_saved("count")) == -4);
}

TEST_CASE("typed batch kernels match resolved scalar arithmetic and comparison") {
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  const auto inf = std::numeric_limits<double>::infinity();
  const numeric_row data[] = {
    {1e16, 1.0, 9007199254740992, 9007199254740993}, {-7.0, 4.0, -7, 4},
    {-0.0, 0.0, 1, 0}, {0.0, -0.0, 0, 1}, {nan, 1.0, 2, 1}, {1.0, nan, 1, 2},
    {inf, inf, 1, 1}, {-inf, inf, INT64_MIN, -1}, {1.0, 1.0 + 5e-7, INT64_MAX, 1},
  };
  std::array<ds::context, std::size(data)> frames;
  std::array<ds::context*, std::size(data)> rows;
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i] = &frames[i];
    rows[i]->set_arg(0, numeric_scope{&data[i]});
  }
  for (const bool safe : {false, true}) {
    for (const bool optimize : {false, true}) {
      CAPTURE(safe);
      CAPTURE(optimize);
      ds::system sys;
      if (!safe) sys.toggle_safety();
      if (!optimize) sys.toggle_optimizations();
      sys.init_basic_functions();
      sys.init_math();
      register_numeric_scope(sys);
      for (const auto formula : {"a * 2.0 + b / 3.0 % 5.0", "min(a, b)", "a * b", "value_or = { i < j, a * 2.0 + b, a - b }"}) {
        CAPTURE(std::string_view(formula));
        const auto script = sys.parse<double, numeric_scope>("arithmetic", formula).strip_description();
        process_independent_batches(script, rows);
        for (size_t i = 0; i < rows.size(); ++i) {
          CAPTURE(i);
          const double actual = rows[i]->get_return<double>();
          script.process(rows[i]);
          const double expected = rows[i]->get_return<double>();
          if (std::isnan(expected)) {
            CHECK(std::isnan(actual));
          } else {
            CHECK(std::bit_cast<uint64_t>(actual) == std::bit_cast<uint64_t>(expected));
          }
        }
      }
      for (const auto formula : {"i == j", "i != j", "a == b", "a != b", "i < j and a >= b", "i + j < i - j"}) {
        CAPTURE(std::string_view(formula));
        const auto script = sys.parse<bool, numeric_scope>("comparison", formula);
        process_independent_batches(script, rows);
        for (auto* row : rows) {
          const bool actual = row->get_return<bool>();
          script.process(row);
          CHECK(actual == row->get_return<bool>());
        }
      }
    }
  }
}

TEST_CASE("batch arithmetic faults respect branch masks and input order") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  register_numeric_scope(sys);
  const auto script = sys.parse<int64_t, numeric_scope>("remainder", "value_or = { i > 0, i % j, 42 }");
  const numeric_row data[] = {{0, 0, 7, 3}, {0, 0, 0, 0}, {0, 0, 7, 0}, {0, 0, 8, 3}};
  std::array<ds::context, std::size(data)> frames;
  std::array<ds::context*, std::size(data)> rows;
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i] = &frames[i];
    rows[i]->set_arg(0, numeric_scope{&data[i]});
  }
  CHECK_THROWS_WITH(process_independent_batches(script, rows), "Integer remainder by zero");
  CHECK(rows[0]->get_return<int64_t>() == 1);
  CHECK(rows[1]->get_return<int64_t>() == 42);
  for (auto* row : rows) {
    CHECK(row->current_script == nullptr);
  }
  const std::array prefix{rows[1], rows[0], rows[3]};
  process_independent_batches(script, prefix);
  CHECK(rows[3]->get_return<int64_t>() == 2);
}

TEST_CASE("batch planning respects operators registered by the caller") {
  ds::system sys;
  sys.init_basic_functions();
  sys.register_operator<&custom_add>("+", {11, ds::system::command_data::math_ftype::binary,
                                                ds::system::command_data::associativity::left});
  register_numeric_scope(sys);
  const auto script = sys.parse<double, numeric_scope>("custom add", "a + b");
  const numeric_row data[] = {{2, 3, 0, 0}, {3, 4, 0, 0}};
  ds::context first, second;
  first.set_arg(0, numeric_scope{&data[0]});
  second.set_arg(0, numeric_scope{&data[1]});
  const std::array rows{&first, &second};
  process_independent_batches(script, rows);
  CHECK(first.get_return<double>() == 55.0);
  CHECK(second.get_return<double>() == 57.0);

  // Typed loads would make this a column region; the caller's `+` must not become the builtin fold.
  const auto loads = sys.parse<double, void>("custom add on arguments", "ctx:arg:x + ctx:arg:y");
  ds::context third, fourth;
  third.set_arg(loads.find_arg("x"), 2.0);
  third.set_arg(loads.find_arg("y"), 3.0);
  fourth.set_arg(loads.find_arg("x"), 3.0);
  fourth.set_arg(loads.find_arg("y"), 4.0);
  const std::array arg_rows{&third, &fourth};
  process_independent_batches(loads, arg_rows);
  CHECK(third.get_return<double>() == 55.0);
  CHECK(fourth.get_return<double>() == 57.0);
}

namespace {
void register_batch_math(ds::system& sys) {
  constexpr ds::system::operator_props sum{11, ds::system::command_data::math_ftype::binary, ds::system::command_data::associativity::left};
  constexpr ds::system::operator_props compare{8, ds::system::command_data::math_ftype::binary, ds::system::command_data::associativity::left};
  sys.register_batch_operator<&batch_addi>("+", sum);
  sys.register_batch_operator<&batch_add>("+", sum);
  sys.register_batch_operator<&batch_less>("<", compare);
  sys.register_batch_function<&batch_lerp>("lerp");
  sys.register_function<&batch_add>("plain_add");   // same f: the opt-in covers this name too
  sys.register_function<&plain_scale>("scale");     // noexcept, but not opted in
}

// Streams `src` in small chunks through the row-by-row parser.
template <typename R>
ds::container stream_compile(const ds::system& sys, const std::string_view src, const size_t chunk) {
  tavl::parser p;
  sys.configure_parser(p);
  ds::system::parse_context pc;
  ds::container c;
  pc.init<R, void>(sys, c);
  size_t pos = 0;
  bool finished = false;
  for (;;) {
    const auto [ev, err] = sys.parse("streamed", p, pc, c);
    REQUIRE(err.no_error());
    if (ev.type == tavl::event_type::eof) break;
    if (ev.type == tavl::event_type::not_enought_data) {
      if (pos < src.size()) { p.flush(src.substr(pos, chunk)); pos += chunk; }
      else if (!finished) { p.finish(); finished = true; }
    }
  }
  return c;
}

size_t count_regions(const ds::script_container& script) {
  size_t n = 0;
  for (size_t i = 0; i < script.cmds.size(); ++i) n += script.has_batch_region(i);
  return n;
}

// Bit-identical, except that a NaN matches any NaN: which operand's NaN an IEEE operation returns
// is unspecified, and the compiler may commute operands differently in the column loop.
template <typename T>
bool same_bits(const T a, const T b) {
  if constexpr (std::is_floating_point_v<T>) {
    using bits = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    return std::isnan(a) ? std::isnan(b) : std::bit_cast<bits>(a) == std::bit_cast<bits>(b);
  } else return a == b;
}

// Runs `script` over `rows` inputs with process() and with independent batches split at `width`.
template <typename R, typename Fill>
void check_batch_matches_scalar(const ds::script_container& script, const size_t rows, const size_t width, Fill fill) {
  std::vector<ds::context> scalar(rows), batch(rows);
  std::vector<ds::context*> ptrs;
  for (size_t i = 0; i < rows; ++i) {
    fill(scalar[i], i);
    fill(batch[i], i);
    script.process(&scalar[i]);
    ptrs.push_back(&batch[i]);
  }
  for (size_t start = 0; start < rows; start += width) {
    script.process_batch(std::span(ptrs).subspan(start, std::min(width, rows - start)), ds::batch_order::independent);
  }
  for (size_t i = 0; i < rows; ++i) {
    CAPTURE(i);
    CHECK(same_bits(batch[i].get_return<R>(), scalar[i].get_return<R>()));
    CHECK(batch[i].stack.size() == 0);
  }
}
} // namespace

TEST_CASE("failed batch registrations preserve the scalar execution mode") {
  ds::system sys;
  sys.init_basic_functions();
  constexpr ds::system::operator_props props{11, ds::system::command_data::math_ftype::binary, ds::system::command_data::associativity::left};
  sys.register_function<&plain_scale>("scale");
  sys.register_operator<&batch_add>("+", props);

  CHECK_THROWS_WITH(sys.register_batch_function<&plain_scale>("scale"), doctest::Contains("already registered"));
  CHECK_THROWS_WITH(sys.register_batch_operator<&batch_add>("+", props), doctest::Contains("already registered"));
  CHECK(count_regions(sys.parse<double, void>("scale", "scale(ctx:arg:x)")) == 0);
  CHECK(count_regions(sys.parse<double, void>("add", "ctx:arg:x + 1.0")) == 0);

  sys.register_batch_function<&plain_scale>("batch_scale");
  CHECK(count_regions(sys.parse<double, void>("scale", "scale(ctx:arg:x)")) == 1);
}

TEST_CASE("caller math registered for batching forms column regions") {
  for (const bool safe : {true, false}) {
    CAPTURE(safe);
    ds::system sys;
    if (!safe) sys.toggle_safety();
    sys.init_basic_functions();
    register_batch_math(sys);

    const std::string_view source = "lerp(ctx:arg:x + ctx:arg:y, plain_add(ctx:arg:y, 1.0), ctx:arg:t)";
    const auto parsed = sys.parse<double, void>("batched", source);
    const auto streamed = stream_compile<double>(sys, source, 3);
    for (const auto* script : {static_cast<const ds::script_container*>(&parsed), static_cast<const ds::script_container*>(&streamed)}) {
      REQUIRE(script->has_batch_region(0));
      CHECK(count_regions(*script) == 1);
      const auto fill = [&](ds::context& ctx, const size_t i) {
        ctx.set_arg(script->find_arg("x"), double(i) * 0.25);
        ctx.set_arg(script->find_arg("y"), -double(i));
        ctx.set_arg(script->find_arg("t"), 0.5);
      };
      check_batch_matches_scalar<double>(*script, 5, 64, fill);
      ds::context probe;
      fill(probe, 2);
      script->process(&probe);
      // (0.5 + -2 + 100) .. (-2 + 1 + 100), halfway
      CHECK(probe.get_return<double>() == 98.5 + (99.0 - 98.5) * 0.5);
    }

    // A noexcept function without the opt-in stays on the scalar path.
    const auto plain = sys.parse<double, void>("plain", "scale(ctx:arg:x) + ctx:arg:y");
    CHECK(count_regions(plain) == 0);
    const auto integer = sys.parse<int64_t, void>("integer", "ctx:arg:i + ctx:arg:j + 1");
    CHECK(integer.has_batch_region(0));
    const auto predicate = sys.parse<bool, void>("predicate", "ctx:arg:x + 1.0 < ctx:arg:y");
    CHECK(predicate.has_batch_region(0));
  }
}

TEST_CASE("batched caller math matches process() at numeric edges and in branches") {
  constexpr double inf = std::numeric_limits<double>::infinity();
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  constexpr int64_t imax = std::numeric_limits<int64_t>::max();
  constexpr int64_t imin = std::numeric_limits<int64_t>::min();
  const std::array<double, 10> reals{0.0, -0.0, 1.0, -1.5, inf, -inf, nan, -nan, std::numeric_limits<double>::denorm_min(), std::numeric_limits<double>::max()};
  const std::array<int64_t, 6> ints{0, 1, -1, imax, imin, imax - 3};
  for (const bool safe : {true, false}) {
    CAPTURE(safe);
    ds::system sys;
    if (!safe) sys.toggle_safety();
    sys.init_basic_functions();
    register_batch_math(sys);
    sys.register_function<&fail>("fail");

    const auto real = sys.parse<double, void>("reals", "lerp(ctx:arg:x + ctx:arg:y, ctx:arg:y + ctx:arg:x, ctx:arg:x)");
    const auto integer = sys.parse<int64_t, void>("ints", "ctx:arg:i + ctx:arg:j + ctx:arg:i");
    const auto mixed = sys.parse<double, void>("branches", "value_or = { ctx:arg:x < ctx:arg:y, lerp(ctx:arg:x, ctx:arg:y, 0.25) + 1.0, scale(ctx:arg:y + 2.0) }");
    REQUIRE(real.has_batch_region(0));
    REQUIRE(integer.has_batch_region(0));
    REQUIRE(count_regions(mixed) >= 1);
    for (const size_t width : {size_t(1), size_t(3), size_t(7), ds::script_container::max_independent_batch_size}) {
      CAPTURE(width);
      const size_t rows = reals.size() * reals.size();
      check_batch_matches_scalar<double>(real, rows, width, [&](ds::context& ctx, const size_t i) {
        ctx.set_arg(real.find_arg("x"), reals[i % reals.size()]);
        ctx.set_arg(real.find_arg("y"), reals[i / reals.size()]);
      });
      check_batch_matches_scalar<double>(mixed, rows, width, [&](ds::context& ctx, const size_t i) {
        ctx.set_arg(mixed.find_arg("x"), reals[i % reals.size()]);
        ctx.set_arg(mixed.find_arg("y"), reals[i / reals.size()]);
      });
      check_batch_matches_scalar<int64_t>(integer, ints.size() * ints.size(), width, [&](ds::context& ctx, const size_t i) {
        ctx.set_arg(integer.find_arg("i"), ints[i % ints.size()]);
        ctx.set_arg(integer.find_arg("j"), ints[i / ints.size()]);
      });
    }

    // Errors: a skipped branch never fails; the first failing row in input order is reported.
    const auto guarded = sys.parse<double, void>("guarded", "value_or = { ctx:arg:x < 0.0, fail = ctx:arg:k, lerp(ctx:arg:x, 2.0, 0.5) + 1.0 }");
    std::array<ds::context, 6> contexts;
    std::array<ds::context*, 6> ptrs;
    const auto fill = [&](const std::array<double, 6>& xs) {
      for (size_t i = 0; i < contexts.size(); ++i) {
        contexts[i].clear();
        contexts[i].set_arg(guarded.find_arg("x"), xs[i]);
        contexts[i].set_arg(guarded.find_arg("k"), int64_t(i));
        ptrs[i] = &contexts[i];
      }
    };
    fill({1.0, 2.0, 3.0, 4.0, 5.0, 6.0});
    guarded.process_batch(ptrs, ds::batch_order::independent);
    for (size_t i = 0; i < contexts.size(); ++i) CHECK(contexts[i].get_return<double>() == (double(i + 1) + 2.0) * 0.5 + 100.0 + 1.0);
    fill({1.0, 2.0, -3.0, 4.0, -5.0, 6.0});
    CHECK_THROWS_WITH(guarded.process_batch(ptrs, ds::batch_order::independent), "2");
    CHECK(contexts[0].get_return<double>() == 1.5 + 100.0 + 1.0);
    CHECK(contexts[1].get_return<double>() == 2.0 + 100.0 + 1.0);
  }
}

TEST_CASE("batch scheduling skips inactive commands and reports the first failing input") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&id>("id");
  sys.register_function<&fail>("fail");
  const auto script = sys.parse<double, scope>("batch errors", R"ds(select = {
    { condition = id == 3, fail = 30 }
    { condition = id == 2, fail = 20 }
    { 1.0 }
  })ds");
  std::array<ds::context, 3> contexts;
  const std::array rows{&contexts[0], &contexts[1], &contexts[2]};
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i]->set_arg(0, scope{int64_t(i + 1)});
  }
  CHECK_THROWS_WITH(process_independent_batches(script, rows), "20");
  CHECK(contexts[0].get_return<double>() == 1.0);
  for (auto* ctx : rows) {
    CHECK(ctx->current_script == nullptr);
  }
  CHECK_THROWS_WITH(script.process_batch(rows), "20");
  const std::array duplicate{rows[0], rows[0]};
  CHECK_THROWS_AS(script.process_batch(duplicate, ds::batch_order::independent), std::invalid_argument);
}

TEST_CASE("ordered batches preserve observable native call order") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&id>("id");
  sys.register_function<&mark>("mark");
  const auto script = sys.parse<double, scope>("batch calls", "{ mark = id * 10, mark = id * 10 + 1 }");
  ds::context first, second;
  first.set_arg(0, scope{1});
  second.set_arg(0, scope{2});
  const std::array rows{&first, &second};
  observed = {};
  script.process_batch(rows);
  CHECK(observed.results == std::vector<int64_t>{10, 11, 20, 21});
}

TEST_CASE("sequencing: runtime calls preserve argument positions and the outer stack") {
  SUBCASE("free value function") { check_user_calls<&ordered, void, &on_ordered>(true); }
  SUBCASE("scoped value function") { check_user_calls<&scoped_ordered, scope, &on_scoped_ordered>(true); }
  SUBCASE("free void function") { check_user_calls<&consume, void, &on_consume>(false); }
  SUBCASE("scoped void function") { check_user_calls<&scoped_consume, scope, &on_scoped_consume>(false); }
  SUBCASE("free math function") {
    check_call<void>(&ds::mathfunc<&ordered>, true, false);
    check_call<void>(&ds::mathfunc_unsafe<&ordered>, true, false);
  }
  SUBCASE("scoped math function") {
    check_call<scope>(&ds::mathfunc<&scoped_ordered, scope, &ds::is_valid<scope>>, true, false);
    check_call<scope>(&ds::mathfunc_unsafe<&scoped_ordered, scope, &ds::is_valid<scope>>, true, false);
  }
}

TEST_CASE("sequencing: nested script arguments execute once in source order") {
  for (const bool safe : { true, false }) {
    for (const bool optimize : { true, false }) {
      CAPTURE(safe);
      CAPTURE(optimize);
      ds::system sys;
      if (!safe) sys.toggle_safety();
      if (!optimize) sys.toggle_optimizations();
      sys.init_basic_functions();
      sys.init_math();
      sys.register_function<&ordered>("ordered");
      sys.register_function<&mark>("mark");
      sys.register_function<&mixed>("mixed");

      observed = {};
      const auto script = sys.parse<int64_t, void>("s", "ordered(mark(4), ordered(mark(1), mark(2), mark(3)), mark(5))");
      CHECK(observed.calls.empty());
      CHECK(observed.results.empty());
      ds::context ctx;
      script.process(&ctx);
      CHECK(observed.results == std::vector<int64_t>{ 4, 1, 2, 3, 5 });
      CHECK(observed.calls == std::vector<arguments>{ { 0, 1, 2, 3 }, { 0, 4, 10203, 5 } });
      CHECK(ctx.get_return<int64_t>() == 1060305);
      CHECK(ctx.stack.size() == 0);

      const auto typed = sys.parse<bool, void>("s", "mixed(mark(11), 'middle', 3.25)");
      typed.process(&ctx);
      CHECK(ctx.get_return<bool>());
      CHECK(ctx.stack.size() == 0);
    }
  }
}
