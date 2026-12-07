// Column regions over host functions, saved values and bound batch inputs.
//
// Every case compares process_batch(independent) with process() on the same inputs: results, saved
// slots, and the first error in input order with the rows before it.
#include <doctest/doctest.h>
#include "devils_script/system.h"

#include <array>
#include <bit>
#include <cmath>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace ds = devils_script;

namespace {
struct row_data {
  double a, b;
  int64_t i;
};
struct row_ref {
  const row_data* row;
  bool valid() const { return row != nullptr; }
};
double get_a(row_ref s) { return s.row->a; }
double get_b(row_ref s) { return s.row->b; }
int64_t get_i(row_ref s) { return s.row->i; }
double checked_sqrt(double x) {
  if (x < 0.0) throw std::runtime_error(std::format("negative {}", x));
  return std::sqrt(x);
}
double seven() { return 7.0; }
double sum6(double a, double b, double c, double d, double e, double f) { return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f; }
double opaque(double x) { return x * 3.0; }   // not opted in: ends a region

void register_math(ds::system& sys) {
  sys.init_basic_functions();
  sys.init_math();
  sys.register_batch_function<&get_a>("a");
  sys.register_batch_function<&get_b>("b");
  sys.register_batch_function<&get_i>("i");
  sys.register_batch_function<&checked_sqrt>("checked_sqrt");
  sys.register_batch_function<&seven>("seven");
  sys.register_batch_function<&sum6>("sum6");
  sys.register_function<&opaque>("opaque");
}

// A bare name compiled to a typed saved-slot read, the way hosts bind shape inputs.
void bind_saved(ds::system& sys, const std::string& name) {
  using command = ds::system::command_data;
  sys.register_function(command{
    .name = name, .expected_scope = ds::scope_type_name<void>(), .return_type = ds::utils::type_name<double>(),
    .argument_types = {}, .function_signature = "double()", .priority = 0, .arg_count = 0,
    .assoc = command::associativity::left, .type = command::ftype::function_t,
    .init = [key = "bound " + name](ds::system::emitter& e, const ds::system::command_block& call) {
      auto& program = *e.scr;
      auto slot = program.find_saved(key);
      if (slot == SIZE_MAX) {
        slot = program.saved.size();
        program.saved.push_back({e.sys->store_string(&program, key), ds::utils::type_name<double>()});
      }
      e.emit(ds::basicf::pushctxvalue, int64_t(slot));
      return call.size();
    },
    .description_kind = ds::container::description_node_kind::function });
}

size_t count_regions(const ds::script_container& script) {
  size_t n = 0;
  for (size_t i = 0; i < script.cmds.size(); ++i) n += script.has_batch_region(i);
  return n;
}

bool same_value(const double a, const double b) { return std::isnan(a) ? std::isnan(b) : std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b); }

std::optional<double> result_of(const ds::context& ctx) {
  if (!ctx.is_return<double>()) return std::nullopt;
  return ctx.get_return<double>();
}

struct outcome {
  std::vector<std::optional<double>> results;   // empty from the first failing row on
  std::string error;
};

// Fills each row, then runs it with process(); stops at the first error like a batch reports it.
template <typename Fill>
outcome run_scalar(const ds::script_container& script, std::vector<ds::context>& rows, Fill fill) {
  outcome out;
  for (size_t i = 0; i < rows.size(); ++i) {
    fill(rows[i], i);
    try {
      script.process(&rows[i]);
      out.results.push_back(rows[i].get_return<double>());
    } catch (const std::exception& e) {
      out.error = e.what();
      break;
    }
  }
  return out;
}

template <typename Fill, typename Run>
outcome run_batched(std::vector<ds::context>& rows, const size_t width, Fill fill, Run run) {
  outcome out;
  std::vector<ds::context*> ptrs;
  for (size_t i = 0; i < rows.size(); ++i) {
    fill(rows[i], i);
    ptrs.push_back(&rows[i]);
  }
  for (size_t start = 0; start < rows.size(); start += width) {
    const auto chunk = std::span(ptrs).subspan(start, std::min(width, rows.size() - start));
    try {
      run(chunk, start);
    } catch (const std::exception& e) {
      // Rows before the failing one completed; check_same reads only those.
      out.error = e.what();
      for (auto* row : chunk) out.results.push_back(result_of(*row));
      return out;
    }
    for (auto* row : chunk) out.results.push_back(result_of(*row));
  }
  return out;
}

// Batch and scalar agree on every row before the first failure and on the error itself.
void check_same(const outcome& scalar, const outcome& batch) {
  CHECK(batch.error == scalar.error);
  const size_t ok = scalar.results.size();
  REQUIRE(batch.results.size() >= ok);
  for (size_t i = 0; i < ok; ++i) {
    CAPTURE(i);
    REQUIRE(batch.results[i].has_value());
    CHECK(same_value(*batch.results[i], *scalar.results[i]));
  }
}

template <typename Fill>
void compare(const ds::script_container& script, const size_t rows, Fill fill) {
  for (const size_t width : {size_t(2), size_t(5), ds::script_container::max_independent_batch_size}) {
    CAPTURE(width);
    std::vector<ds::context> scalar_rows(rows, ds::context(script.max_stack + 4, script.max_saved + 4));
    std::vector<ds::context> batch_rows(rows, ds::context(script.max_stack + 4, script.max_saved + 4));
    const auto scalar = run_scalar(script, scalar_rows, fill);
    const auto batch = run_batched(batch_rows, width, fill, [&](std::span<ds::context* const> chunk, size_t) {
      script.process_batch(chunk, ds::batch_order::independent);
    });
    check_same(scalar, batch);
    if (scalar.error.empty()) {
      for (size_t r = 0; r < rows; ++r) {
        for (size_t slot = 0; slot < script.saved.size(); ++slot) {
          CAPTURE(r);
          CAPTURE(slot);
          REQUIRE(batch_rows[r].saved_type(int64_t(slot)) == scalar_rows[r].saved_type(int64_t(slot)));
          if (scalar_rows[r].saved_type(int64_t(slot)) == ds::utils::type_name<double>()) {
            CHECK(same_value(batch_rows[r].get_saved<double>(slot), scalar_rows[r].get_saved<double>(slot)));
          }
        }
      }
    }
  }
}
} // namespace

TEST_CASE("host functions that throw run as columns and fail like process()") {
  for (const bool safe : {true, false}) {
    CAPTURE(safe);
    ds::system sys;
    if (!safe) sys.toggle_safety();
    register_math(sys);
    const auto script = sys.parse<double, void>("throwing", "checked_sqrt(ctx:arg:x) * 2.0 + 1.0");
    REQUIRE(script.has_batch_region(0));
    const auto fill = [&](const std::vector<double>& xs) {
      return [&script, xs](ds::context& ctx, const size_t r) { ctx.clear(); ctx.set_arg(script.find_arg("x"), xs[r]); };
    };
    compare(script, 9, fill({0, 1, 4, 9, 16, 25, 36, 49, 64}));
    compare(script, 9, fill({0, 1, 4, -3, 16, -5, 36, 49, 64}));   // "negative -3"
    const auto guarded = sys.parse<double, void>("guarded", "value_or = { ctx:arg:x >= 0.0, checked_sqrt(ctx:arg:x) + 1.0, 0.0 }");
    compare(guarded, 6, [&](ds::context& ctx, const size_t r) { ctx.clear(); ctx.set_arg(guarded.find_arg("x"), r % 2 ? -double(r) : double(r)); });
  }
}

TEST_CASE("scope functions run as columns over the root and over the VM stack") {
  const row_data data[] = {{1, 2, 3}, {-4, 0.5, -1}, {0, -0.0, 7}, {9, 3, 2}, {2.5, 8, 0}, {6, -2, 5}};
  for (const bool safe : {true, false}) {
    for (const bool optimize : {true, false}) {
      CAPTURE(safe);
      CAPTURE(optimize);
      ds::system sys;
      if (!safe) sys.toggle_safety();
      if (!optimize) sys.toggle_optimizations();
      register_math(sys);
      const auto rooted = sys.parse<double, row_ref>("rooted", "a * 2.0 + b / 4.0 - ctx:arg:x + i");
      if (optimize) CHECK(count_regions(rooted) == 1);
      const auto fill = [&](const ds::script_container& script, std::optional<size_t> broken = std::nullopt) {
        return [&script, &data, broken](ds::context& ctx, const size_t r) {
          ctx.clear();
          ctx.set_arg(0, row_ref{broken == r ? nullptr : &data[r]});
          ctx.set_arg(script.find_arg("x"), double(r) * 0.5);
        };
      };
      compare(rooted, std::size(data), fill(rooted));
      compare(rooted, std::size(data), fill(rooted, 2));   // invalid handle at row 2

      // The region starts after an opaque call, so `a` and `b` read the root from the VM stack.
      const auto late = sys.parse<double, row_ref>("late", "opaque(ctx:arg:x) + a * b * 3.0");
      CHECK(count_regions(late) >= 1);
      CHECK_FALSE(late.has_batch_region(0));
      compare(late, std::size(data), fill(late));
      compare(late, std::size(data), fill(late, 4));

      // The region ends before the root's erase and pushes the root back under its value.
      const auto materialized = sys.parse<double, row_ref>("materialized", "opaque(a * 2.0 + b - ctx:arg:x)");
      if (optimize) CHECK(materialized.has_batch_region(0));
      compare(materialized, std::size(data), fill(materialized));
    }
  }
}

TEST_CASE("host functions with zero to six operands run as columns") {
  ds::system sys;
  register_math(sys);
  const auto script = sys.parse<double, void>("arity", "sum6(ctx:arg:x, seven, ctx:arg:x * 2.0, 1.0, ctx:arg:y, ctx:arg:x - ctx:arg:y)");
  CHECK(count_regions(script) == 1);
  compare(script, 7, [&](ds::context& ctx, const size_t r) {
    ctx.clear();
    ctx.set_arg(script.find_arg("x"), double(r) - 3.0);
    ctx.set_arg(script.find_arg("y"), 0.25 * double(r));
  });
}

TEST_CASE("ctx_save stays in columns and reaches the contexts") {
  ds::system sys;
  register_math(sys);
  const auto script = sys.parse<double, void>("locals", R"ds({
    ctx_save = { t = ctx:arg:x * 2.0, u = ctx:arg:y + 1.0 }
    ctx_save = { t = ctx:saved:t + ctx:saved:u }
    ctx_save = { w = ctx:saved:t * ctx:saved:t - ctx:saved:u, n = ctx:arg:k + 1 }
    ctx:saved:w / (ctx:saved:u + 0.5) + ctx:saved:n
  })ds");
  CHECK(count_regions(script) == 1);
  compare(script, 11, [&](ds::context& ctx, const size_t r) {
    ctx.clear();
    ctx.set_arg(script.find_arg("x"), double(r) - 5.0);
    ctx.set_arg(script.find_arg("y"), double(r % 3));
    ctx.set_arg(script.find_arg("k"), int64_t(r) * 1000);
  });

  // A save, then an opaque call: the region publishes the slot before the scalar code reads it.
  const auto split = sys.parse<double, void>("split", R"ds({
    ctx_save = { t = ctx:arg:x * 2.0 + 1.0 }
    opaque(ctx:saved:t) + ctx:saved:t * ctx:saved:t
  })ds");
  compare(split, 6, [&](ds::context& ctx, const size_t r) { ctx.clear(); ctx.set_arg(split.find_arg("x"), double(r)); });
}

TEST_CASE("long regions are bounded by live columns, not by length") {
  ds::system sys;
  register_math(sys);
  std::string flat = "ctx:arg:x";
  for (int i = 0; i < 60; ++i) flat += std::format(" + ctx:arg:x * {}.5", i);
  const auto wide = sys.parse<double, void>("flat", flat);
  CHECK(count_regions(wide) == 1);
  compare(wide, 5, [&](ds::context& ctx, const size_t r) { ctx.clear(); ctx.set_arg(wide.find_arg("x"), double(r) + 0.125); });

  // Right-nested sums keep every left operand alive: more than the column budget.
  std::string deep = "ctx:arg:x";
  for (int i = 0; i < 45; ++i) deep = std::format("ctx:arg:y * {}.0 + ({})", i, deep);
  const auto pressure = sys.parse<double, void>("deep", deep);
  CHECK(count_regions(pressure) >= 1);
  compare(pressure, 5, [&](ds::context& ctx, const size_t r) {
    ctx.clear();
    ctx.set_arg(pressure.find_arg("x"), double(r));
    ctx.set_arg(pressure.find_arg("y"), 1.0 / (double(r) + 1.0));
  });
}

TEST_CASE("bound batch inputs behave like values written with set_saved") {
  ds::system sys;
  register_math(sys);
  for (const auto* name : {"px", "py", "scale"}) bind_saved(sys, name);
  const auto script = sys.parse<double, void>("bound", R"ds({
    ctx_save = { d = px - py }
    ctx_save = { e = ctx:saved:d * scale }
    value_or = { ctx:saved:e > 1.0, opaque(ctx:saved:e) + px, ctx:saved:e * ctx:saved:d }
  })ds");
  REQUIRE(count_regions(script) >= 1);
  const size_t px = script.find_saved("bound px"), py = script.find_saved("bound py"), scale = script.find_saved("bound scale");
  const size_t d = script.find_saved("d");
  constexpr size_t rows = 70;
  std::vector<double> xs(rows), ys(rows), ds_(rows);
  for (size_t r = 0; r < rows; ++r) { xs[r] = double(r) * 0.1; ys[r] = 1.0 - double(r % 7) * 0.2; ds_[r] = -double(r); }
  const double common_scale = 1.5;

  const auto scalar_fill = [&](ds::context& ctx, const size_t r) {
    ctx.clear();
    ctx.set_saved(px, xs[r]);
    ctx.set_saved(py, ys[r]);
    ctx.set_saved(scale, common_scale);
    ctx.set_saved(d, ds_[r]);   // overwritten by the script: the bound value must not survive
  };
  const std::array inputs{
    ds::batch_input::rows<double>(px, xs), ds::batch_input::rows<double>(py, ys),
    ds::batch_input::common<double>(scale, common_scale), ds::batch_input::rows<double>(d, ds_),
  };
  for (const size_t width : {size_t(1), size_t(3), ds::script_container::max_independent_batch_size}) {
    CAPTURE(width);
    std::vector<ds::context> scalar_rows(rows), batch_rows(rows);
    const auto scalar = run_scalar(script, scalar_rows, scalar_fill);
    const auto batch = run_batched(batch_rows, width, [](ds::context& ctx, size_t) { ctx.clear(); },
      [&](std::span<ds::context* const> chunk, const size_t start) {
        std::vector<ds::batch_input> shifted(inputs.begin(), inputs.end());
        for (auto& in : shifted) {
          if (in.values != nullptr) { in.values = static_cast<const double*>(in.values) + start; in.count -= start; }
        }
        script.process_batch(chunk, shifted);
      });
    check_same(scalar, batch);
    for (size_t r = 0; r < rows; ++r) {
      CAPTURE(r);
      CHECK(batch_rows[r].get_saved<double>(d) == scalar_rows[r].get_saved<double>(d));
      CHECK(batch_rows[r].get_saved<double>(script.find_saved("e")) == scalar_rows[r].get_saved<double>(script.find_saved("e")));
    }
  }

  // A mistyped input fails where the scalar read would.
  std::vector<int64_t> ints(rows, 1);
  ds::context probe;
  probe.set_saved(px, int64_t(1));
  probe.set_saved(py, 0.0);
  probe.set_saved(scale, 1.0);
  std::string expected;
  try { script.process(&probe); } catch (const std::exception& e) { expected = e.what(); }
  REQUIRE_FALSE(expected.empty());
  std::array<ds::context, 2> pair;
  std::array<ds::context*, 2> pair_rows{&pair[0], &pair[1]};
  const std::array mistyped{ds::batch_input::rows<int64_t>(px, ints), ds::batch_input::common<double>(py, 0.0), ds::batch_input::common<double>(scale, 1.0)};
  CHECK_THROWS_WITH(script.process_batch(pair_rows, mistyped), expected.c_str());

  // Ordered batches and invalid bindings.
  for (auto& ctx : pair) ctx.clear();
  script.process_batch(pair_rows, inputs, ds::batch_order::ordered);
  CHECK(pair[1].get_saved<double>(px) == xs[1]);
  const std::array twice{ds::batch_input::common<double>(px, 1.0), ds::batch_input::common<double>(px, 2.0)};
  CHECK_THROWS_WITH(script.process_batch(pair_rows, twice), doctest::Contains("bound twice"));
  const std::array outside{ds::batch_input::common<double>(script.saved.size(), 1.0)};
  CHECK_THROWS_WITH(script.process_batch(pair_rows, outside), doctest::Contains("binds saved slot"));
  const std::array short_rows{ds::batch_input::rows<double>(px, std::span(xs).first(1))};
  CHECK_THROWS_WITH(script.process_batch(pair_rows, short_rows), doctest::Contains("has 1 values for 2 contexts"));
  const std::array empty_rows{ds::batch_input::rows<double>(px, std::span<const double>{})};
  CHECK_THROWS_WITH(script.process_batch(pair_rows, empty_rows), doctest::Contains("has 0 values for 2 contexts"));
  CHECK_THROWS_WITH(script.process_batch(pair_rows, empty_rows, ds::batch_order::ordered), doctest::Contains("has 0 values for 2 contexts"));
  CHECK_NOTHROW(script.process_batch(std::span<ds::context* const>{}, empty_rows));
}

namespace {
const ds::script_container* inner_script = nullptr;
ds::batch_workspace* shared_workspace = nullptr;
// Runs another batch from inside a column fold, on the same thread.
double nested_batch(double x) {
  std::array<ds::context, 3> rows;
  std::array<ds::context*, 3> ptrs{&rows[0], &rows[1], &rows[2]};
  for (size_t i = 0; i < rows.size(); ++i) rows[i].set_arg(inner_script->find_arg("v"), x + double(i));
  inner_script->process_batch(ptrs, ds::batch_order::independent, shared_workspace);
  return rows[0].get_return<double>() + rows[1].get_return<double>() + rows[2].get_return<double>();
}
} // namespace

TEST_CASE("a fold may run a nested batch on the same thread") {
  ds::system sys;
  register_math(sys);
  sys.register_batch_function<&nested_batch>("nested");
  std::string long_inner = "ctx:arg:v";
  for (int i = 0; i < 40; ++i) long_inner = std::format("ctx:arg:v * {}.0 + ({})", i, long_inner);   // more columns than the outer region
  const auto inner = sys.parse<double, void>("inner", long_inner);
  inner_script = &inner;
  const auto outer = sys.parse<double, void>("outer", "nested(ctx:arg:x * 2.0) + ctx:arg:x * ctx:arg:x");
  REQUIRE(outer.has_batch_region(0));
  compare(outer, 9, [&](ds::context& ctx, const size_t r) { ctx.clear(); ctx.set_arg(outer.find_arg("x"), double(r) * 0.5); });

  // The outer and the nested batch are given one workspace: the nested call, finding it in use, runs
  // with storage of its own.
  ds::batch_workspace workspace;
  shared_workspace = &workspace;
  std::array<ds::context, 9> batch, scalar;
  std::array<ds::context*, 9> rows;
  for (size_t r = 0; r < batch.size(); ++r) {
    batch[r].set_arg(outer.find_arg("x"), double(r) * 0.5);
    scalar[r].set_arg(outer.find_arg("x"), double(r) * 0.5);
    rows[r] = &batch[r];
  }
  outer.process_batch(rows, ds::batch_order::independent, &workspace);
  for (size_t r = 0; r < batch.size(); ++r) {
    outer.process(&scalar[r]);
    CHECK(batch[r].get_return<double>() == scalar[r].get_return<double>());
  }
  CHECK(workspace.bytes() != 0);
  shared_workspace = nullptr;
  inner_script = nullptr;
}

TEST_CASE("declared saved slots take batch inputs in whole and streamed parses") {
  ds::system sys;
  register_math(sys);
  const std::string source = "{\n ctx_save = { d = ctx:saved:px - ctx:saved:qx }\n sqrt(ctx:saved:d * ctx:saved:d + 1.0) * ctx:saved:k\n}";
  ds::system::parse_context whole_parse;
  whole_parse.declare_saved<double>("px");
  whole_parse.declare_saved<double>("qx");
  whole_parse.declare_saved<double>("k");
  ds::container whole;
  sys.compile_text<double, void>("whole", source, whole_parse, whole);

  ds::container streamed;
  {
    tavl::parser p;
    sys.configure_parser(p);
    ds::system::parse_context pc;
    pc.declare_saved<double>("px");
    pc.declare_saved<double>("qx");
    pc.declare_saved<double>("k");
    pc.init<double, void>(sys, streamed);
    size_t pos = 0;
    bool finished = false;
    for (;;) {
      const auto [ev, err] = sys.parse("streamed", p, pc, streamed);
      REQUIRE(err.no_error());
      if (ev.type == tavl::event_type::eof) break;
      if (ev.type == tavl::event_type::not_enought_data) {
        if (pos < source.size()) { p.flush(std::string_view(source).substr(pos, 5)); pos += 5; }
        else if (!finished) { p.finish(); finished = true; }
      }
    }
  }
  for (const auto* script : {&whole, &streamed}) {
    REQUIRE(script->has_batch_region(0));
    constexpr size_t rows = 9;
    std::vector<double> px(rows), qx(rows);
    for (size_t r = 0; r < rows; ++r) { px[r] = double(r); qx[r] = 0.5 * double(r) - 1.0; }
    const std::array inputs{ds::batch_input::rows<double>(script->find_saved("px"), px),
                            ds::batch_input::rows<double>(script->find_saved("qx"), qx),
                            ds::batch_input::common<double>(script->find_saved("k"), 2.0)};
    std::vector<ds::context> ctxs(rows);
    std::vector<ds::context*> ptrs;
    for (auto& c : ctxs) ptrs.push_back(&c);
    script->process_batch(ptrs, inputs);
    for (size_t r = 0; r < rows; ++r) {
      ds::context scalar;
      scalar.set_saved(script->find_saved("px"), px[r]);
      scalar.set_saved(script->find_saved("qx"), qx[r]);
      scalar.set_saved(script->find_saved("k"), 2.0);
      script->process(&scalar);
      CHECK(ctxs[r].get_return<double>() == scalar.get_return<double>());
    }
    // Without the inputs the read fails as for any unwritten slot.
    ds::context empty;
    CHECK_THROWS(script->process(&empty));
  }
}
