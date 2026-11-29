// Independent batches allocate nothing on the hot path when the caller supplies a batch_workspace.
//
// Built as its own executable because it replaces the global operator new to count allocations.
// Contexts, inputs and the workspace are prepared first; then repeated process_batch calls over
// column regions (scope functions, ctx_save locals, bound inputs, a branch that leaves the columns)
// must not allocate. Without a workspace each call allocates its column storage once.
#include "devils_script/system.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

namespace {
std::atomic<size_t> allocations{0};
}

void* operator new(const std::size_t size) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
  throw std::bad_alloc();
}
void* operator new[](const std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace ds = devils_script;

namespace {
struct row { double a, b; };
struct row_ref {
  const row* r;
  bool valid() const { return r != nullptr; }
};
double get_a(row_ref s) { return s.r->a; }
double get_b(row_ref s) { return s.r->b; }
double opaque(double x) { return x * 3.0; }

int failures = 0;
void check(const bool ok, const char* what) {
  if (ok) return;
  std::printf("FAILED: %s\n", what);
  ++failures;
}

// Allocations made by `reps` calls of `run` after one warm-up call.
template <typename F>
size_t count_allocations(F&& run, const int reps) {
  run();
  const size_t before = allocations.load();
  for (int i = 0; i < reps; ++i) run();
  return allocations.load() - before;
}
} // namespace

int main() {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_batch_function<&get_a>("a");
  sys.register_batch_function<&get_b>("b");
  sys.register_function<&opaque>("opaque");

  ds::system::parse_context parse;
  parse.declare_saved<double>("px");
  ds::container script;
  sys.compile_text<double, row_ref>("hot path", R"ds({
    ctx_save = { d = a - ctx:saved:px, e = b * 0.5 }
    ctx_save = { l = sqrt(ctx:saved:d * ctx:saved:d + ctx:saved:e * ctx:saved:e) }
    value_or(ctx:saved:l > 3.0, opaque(ctx:saved:l), ctx:saved:l - 1.0)
  })ds", parse, script);
  size_t regions = 0;
  for (size_t pc = 0; pc < script.cmds.size(); ++pc) regions += script.has_batch_region(pc);
  check(regions != 0, "the script has column regions");

  constexpr size_t count = ds::script_container::max_independent_batch_size;
  std::vector<row> data(count);
  std::vector<double> px(count);
  for (size_t i = 0; i < count; ++i) { data[i] = {double(i) * 0.25, 1.0 - double(i) * 0.1}; px[i] = double(i % 5); }
  std::vector<ds::context> contexts(count);
  std::array<ds::context*, count> rows;
  for (size_t i = 0; i < count; ++i) {
    contexts[i].set_arg(0, row_ref{&data[i]});
    contexts[i].set_saved(script.find_saved("px"), px[i]);
    rows[i] = &contexts[i];
  }
  const std::array inputs{ds::batch_input::rows<double>(script.find_saved("px"), px)};

  ds::batch_workspace workspace;
  check(count_allocations([&] { script.process_batch(rows, ds::batch_order::independent, &workspace); }, 100) == 0,
        "independent batches with a workspace allocate nothing");
  check(count_allocations([&] { script.process_batch(rows, inputs, ds::batch_order::independent, &workspace); }, 100) == 0,
        "batches with bound inputs and a workspace allocate nothing");
  check(workspace.bytes() != 0, "the workspace holds the column storage");
  check(count_allocations([&] { script.process_batch(rows, ds::batch_order::independent); }, 100) == 100,
        "without a workspace each call allocates its column storage once");
  workspace.release();
  check(workspace.bytes() == 0, "release frees the storage");

  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("batch allocations: all checks passed\n");
  return 0;
}
