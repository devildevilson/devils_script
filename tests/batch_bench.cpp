// Standalone benchmark for the batch executor (no test framework).
//
// Every scenario runs one script over the same 64 inputs three ways: a plain loop of process(),
// process_batch(ordered), and process_batch(independent) with a reused batch_workspace. Independent batches evaluate column regions
// (straight-line typed loads, constants, chance and non-throwing arithmetic) across all inputs at once;
// everything else runs input by input, so scripts made of native calls or branches should come out
// level with the loop. Before timing, the batch results are checked against process().
//
// The three ways are timed in turn within each trial, and every column is the median over the trials;
// the speedup is the median of per-trial ratios. A slowdown that hits the whole machine for a while -
// the scheduler moving the process to an efficiency core, a frequency drop, another program - then
// hits all three ways of that trial alike instead of one column. A row whose trials disagree by more
// than 30% is marked `noisy`; on a hybrid CPU pin the run to one core (`taskset -c 0 ...`).
//
// Usage: devils_script_batch_bench [--reps N]   (N runs of the 64 inputs per way per trial)
#include "devils_script/system.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ds = devils_script;

namespace {

struct row { double a, b; int64_t k; };
struct row_ref {
  const row* r;
  bool valid() const { return r != nullptr; }
};
double get_a(row_ref s) { return s.r->a; }
double get_b(row_ref s) { return s.r->b; }
int64_t get_k(row_ref s) { return s.r->k; }
// The same getters as distinct functions: a batch opt-in covers every name of its C++ function.
double batch_a(row_ref s) { return s.r->a; }
double batch_b(row_ref s) { return s.r->b; }

struct scenario {
  const char* name;
  const char* source;
  bool integer;
  bool scoped;   // rooted at row_ref for the native functions; otherwise no root
};

// Each scenario reads `ctx:arg:x/y/n`, the native scope functions `a`, `b`, `k`, or both. `pa`, `pb`
// are getters registered with register_batch_function.
constexpr scenario scenarios[] = {
  { "arithmetic on arguments", "ctx:arg:x * 2.0 + ctx:arg:y / 3.0 - ctx:arg:x * ctx:arg:y + 1.5", false, false },
  { "arithmetic, rooted", "ctx:arg:x * 2.0 + ctx:arg:y / 3.0 - ctx:arg:x * ctx:arg:y + 1.5", false, true },
  { "integer arithmetic", "ctx:arg:n * 3 + ctx:arg:n * ctx:arg:n - 7", true, false },
  { "chance and arithmetic", "chance * ctx:arg:y + chance * 2.0 + ctx:arg:x", false, false },
  { "branch", "value_or = { ctx:arg:x > 0.5, ctx:arg:x * 2.0 + ctx:arg:y, chance + 10.0 }", false, false },
  { "select with chance", "select = { { condition = ctx:arg:x > 0.3, ctx:arg:x * ctx:arg:y }, { condition = chance < 0.5, 2.0 }, { ctx:arg:y + 1.0 } }", false, false },
  { "native calls", "a * 2.0 + b / 3.0 - a * b", false, true },
  { "native integer calls", "k * 3 + k * k - 7", true, true },
  { "native calls and arithmetic", "a + ctx:arg:x * 2.0 + ctx:arg:y * ctx:arg:x - 1.0", false, true },
  { "batch scope functions", "pa * 2.0 + pb / 3.0 - pa * pb", false, true },
  { "batch scope and arithmetic", "pa + ctx:arg:x * 2.0 + ctx:arg:y * ctx:arg:x - 1.0", false, true },
  { "locals (ctx_save)", "{\n ctx_save = { d = ctx:arg:x - 0.5, e = ctx:arg:y * 0.25 }\n"
    " ctx_save = { l = sqrt(ctx:saved:d * ctx:saved:d + ctx:saved:e * ctx:saved:e) }\n"
    " max(ctx:saved:l - 1.0, ctx:saved:d) * min(ctx:saved:e, 2.0)\n}", false, false },
};

ds::container compile(ds::system& sys, const scenario& sc) {
  if (sc.scoped) return sc.integer ? sys.parse<int64_t, row_ref>(sc.name, sc.source) : sys.parse<double, row_ref>(sc.name, sc.source);
  return sc.integer ? sys.parse<int64_t, void>(sc.name, sc.source) : sys.parse<double, void>(sc.name, sc.source);
}

constexpr int trials = 9;

template <typename F>
double time_us(F&& f, const int reps) {
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < reps; ++i) f();
  const auto t1 = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::micro>(t1 - t0).count() / reps;
}

double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

double spread(const std::vector<double>& v) {
  const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
  return *hi / *lo;
}

size_t region_count(const ds::script_container& c) {
  size_t n = 0;
  for (size_t i = 0; i < c.cmds.size(); ++i) n += c.has_batch_region(i);
  return n;
}

} // namespace

int main(int argc, char** argv) {
  int reps = 10000;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--reps") == 0 && i + 1 < argc) reps = std::max(1, std::atoi(argv[++i]));
  }
  constexpr size_t count = std::min<size_t>(64, ds::script_container::max_independent_batch_size);

  std::vector<row> data(count);
  for (size_t i = 0; i < count; ++i) data[i] = { double(i) * 0.1, 1.0 + double(i), int64_t(i) - 20 };

  std::printf("%zu inputs per run, median of %d trials x %d runs, microseconds per run of all inputs\n\n", count, trials, reps);
  std::printf("%-7s %-28s %7s %10s %10s %12s %8s\n", "mode", "scenario", "regions", "process()", "ordered", "independent", "speedup");

  int mismatches = 0;
  for (const bool safe : { true, false }) {
    ds::system sys;
    if (!safe) sys.toggle_safety();
    sys.init_basic_functions();
    sys.init_math();
    sys.register_function<&get_a>("a");
    sys.register_function<&get_b>("b");
    sys.register_function<&get_k>("k");
    sys.register_batch_function<&batch_a>("pa");
    sys.register_batch_function<&batch_b>("pb");

    for (const auto& sc : scenarios) {
      const ds::container script = compile(sys, sc);
      std::vector<ds::context> scalar(count), batch(count);
      std::vector<ds::context*> rows(count);
      const auto prepare = [&](ds::context& ctx, const size_t i) {
        if (sc.scoped) ctx.set_arg(0, row_ref{ &data[i] });
        if (const auto x = script.find_arg("x"); x < script.args.size()) ctx.set_arg(x, double(i) / double(count));
        if (const auto y = script.find_arg("y"); y < script.args.size()) ctx.set_arg(y, 1.0 + double(i));
        if (const auto n = script.find_arg("n"); n < script.args.size()) ctx.set_arg(n, int64_t(i) - 20);
        ctx.random_stream = i;
      };
      for (size_t i = 0; i < count; ++i) {
        prepare(scalar[i], i);
        prepare(batch[i], i);
        rows[i] = &batch[i];
      }

      for (auto& ctx : scalar) script.process(&ctx);
      script.process_batch(rows, ds::batch_order::independent);
      for (size_t i = 0; i < count; ++i) {
        const bool same = sc.integer ? scalar[i].get_return<int64_t>() == batch[i].get_return<int64_t>()
                                     : scalar[i].get_return<double>() == batch[i].get_return<double>();
        if (!same) {
          ++mismatches;
          std::printf("MISMATCH %s input %zu\n", sc.name, i);
          break;
        }
      }

      ds::batch_workspace workspace;
      std::vector<double> t_loop, t_ordered, t_independent, ratio;
      for (int trial = 0; trial < trials; ++trial) {
        t_loop.push_back(time_us([&] { for (auto& ctx : scalar) script.process(&ctx); }, reps));
        t_ordered.push_back(time_us([&] { script.process_batch(rows); }, reps));
        t_independent.push_back(time_us([&] { script.process_batch(rows, ds::batch_order::independent, &workspace); }, reps));
        ratio.push_back(t_loop.back() / t_independent.back());
      }
      const bool noisy = spread(t_loop) > 1.3 || spread(t_ordered) > 1.3 || spread(t_independent) > 1.3;
      std::printf("%-7s %-28s %7zu %10.2f %10.2f %12.2f %7.2fx%s\n", safe ? "safe" : "unsafe", sc.name, region_count(script),
                  median(t_loop), median(t_ordered), median(t_independent), median(ratio), noisy ? "  noisy" : "");
    }
  }

  // Saved inputs: writing them into every context, against binding them with batch_input.
  {
    ds::system sys;
    sys.init_basic_functions();
    sys.init_math();
    ds::system::parse_context parse;
    for (const auto* name : {"px", "py", "qx", "qy", "r"}) parse.declare_saved<double>(name);
    ds::container script;
    sys.compile_text<double, void>("inputs", "{\n ctx_save = { d = ctx:saved:px - ctx:saved:qx, e = ctx:saved:py - ctx:saved:qy }\n"
      " sqrt(ctx:saved:d * ctx:saved:d + ctx:saved:e * ctx:saved:e) - ctx:saved:r\n}", parse, script);
    const std::array<const char*, 5> names{"px", "py", "qx", "qy", "r"};
    std::vector<std::vector<double>> columns(names.size(), std::vector<double>(count));
    for (size_t k = 0; k < names.size(); ++k) for (size_t i = 0; i < count; ++i) columns[k][i] = double(i) * 0.25 + double(k);
    std::vector<ds::batch_input> inputs;
    for (size_t k = 0; k + 1 < names.size(); ++k) inputs.push_back(ds::batch_input::rows<double>(script.find_saved(names[k]), columns[k]));
    inputs.push_back(ds::batch_input::common<double>(script.find_saved("r"), 1.5));
    std::vector<ds::context> ctxs(count);
    std::vector<ds::context*> rows(count);
    for (size_t i = 0; i < count; ++i) rows[i] = &ctxs[i];
    const auto fill = [&] {
      for (size_t i = 0; i < count; ++i) {
        for (size_t k = 0; k + 1 < names.size(); ++k) ctxs[i].set_saved(script.find_saved(names[k]), columns[k][i]);
        ctxs[i].set_saved(script.find_saved("r"), 1.5);
      }
    };
    ds::batch_workspace workspace;
    std::vector<double> t_fill, t_bound, ratio;
    for (int trial = 0; trial < trials; ++trial) {
      t_fill.push_back(time_us([&] { fill(); script.process_batch(rows, ds::batch_order::independent, &workspace); }, reps));
      t_bound.push_back(time_us([&] { script.process_batch(rows, inputs, ds::batch_order::independent, &workspace); }, reps));
      ratio.push_back(t_fill.back() / t_bound.back());
    }
    std::printf("\nsaved inputs: set_saved + batch %.2f us, batch_input %.2f us, %.2fx\n", median(t_fill), median(t_bound), median(ratio));
  }
  return mismatches == 0 ? 0 : 1;
}
