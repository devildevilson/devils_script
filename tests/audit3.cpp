// Regressions found by the 2026-11-28 audit; test names carry its item numbers.
#include <doctest/doctest.h>
#include "devils_script/system.h"

#include <functional>
#include <map>
#include <stdexcept>
#include <string>

namespace ds = devils_script;

namespace {

struct object_ref { int64_t id; bool valid() const { return id != 0; } };
object_ref liege(object_ref c) { return { c.id + 10 }; }
object_ref null_ref(object_ref) { return { 0 }; }
int64_t oid(object_ref c) { return c.id; }

std::string g_log;
void tick() { g_log += "t"; }
void add_v(object_ref c, double v) { g_log += "a" + std::to_string(c.id) + ":" + std::to_string(int64_t(v)) + ";"; }
bool nf() { g_log += "f"; return false; }
bool nb() { g_log += "b"; return true; }

struct item { int64_t id; bool valid() const { return id != 0; } };
double iv(item it) { return 0.5 * double(it.id); }
int64_t ii(item it) { return it.id; }
void each_item_do(const std::function<void(item)>& value) { for (int64_t i = 1; i <= 3; ++i) value(item{ i }); }
double each_item(const std::function<bool(item)>& filter, const std::function<double(item)>& value) {
  double s = 0;
  for (int64_t i = 1; i <= 3; ++i) {
    if (filter && !filter(item{ i })) continue;
    s += value(item{ i });
  }
  return s;
}

struct config { bool safe; bool optimize; };
constexpr config configs[] = { { true, true }, { true, false }, { false, true }, { false, false } };

std::map<std::string, ds::container, std::less<>> g_scripts;

ds::system make(const config cfg) {
  ds::system sys;
  if (!cfg.safe) sys.toggle_safety();
  if (!cfg.optimize) sys.toggle_optimizations();
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&liege>("liege");
  sys.register_function<&null_ref>("null_ref");
  sys.register_function<&oid>("oid");
  sys.register_function<&tick>("tick");
  sys.register_function<&add_v>("add_v");
  sys.register_function<&nf>("nf");
  sys.register_function<&nb>("nb");
  sys.register_function<&iv>("iv");
  sys.register_function<&ii>("ii");
  sys.register_function_iter<&each_item_do>("each_item_do", { "value" });
  sys.register_function_iter<&each_item>("each_item", { "filter", "value" });
  sys.set_script_resolver([](std::string_view n) -> const ds::script_container* {
    const auto it = g_scripts.find(n);
    return it == g_scripts.end() ? nullptr : &it->second;
  });
  return sys;
}

// Runs a void script rooted at object_ref{1} on a context sized exactly to the script's peaks.
std::string run_effects(const ds::container& c) {
  ds::context ctx(c.max_stack, c.max_saved);
  ctx.create_lists(&c);
  ctx.set_arg(0, object_ref{ 1 });
  g_log.clear();
  c.process(&ctx);
  CHECK(ctx.stack.size() == 0);
  return g_log;
}

} // namespace

TEST_CASE("audit3 #1: scope-path tokens stay readable while later paths are split") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    for (const std::string row : { "liege:tick", "liege.liege.liege.liege:tick" }) {
      std::string src;
      for (int i = 0; i < 400; ++i) src += row + "\n";
      const auto c = sys.parse<void, object_ref>("long", src);
      CHECK(run_effects(c) == std::string(400, 't'));
    }
  }
}

TEST_CASE("audit3 #2: list callbacks survive ctx->lists growing under them") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    // Recursion through execute inside a sum callback: every level enters a list frame, which no
    // create_lists reserve can bound.
    // The stub has the final script's signature - argument n and list xs, both double - so the
    // recursive call compiled against it stays valid once the script is re-parsed in place.
    g_scripts["self"] = sys.parse<double, void>("self", "{ ctx:list:xs = { add_to = 0.0 }, ctx:arg:n + 0.0 }");
    g_scripts["self"] = sys.parse<double, void>("self",
      "{ ctx:list:xs = { add_to = 1.0, add_to = 2.0 }, "
      "  ctx:list:xs = { sum = { select = { { condition = ctx:arg:n > 0.5, execute = { self, n = ctx:arg:n - 1.0 } }, { this } } } } }");
    const auto& self = g_scripts["self"];
    ds::context ctx;
    ctx.create_lists(&self);
    ctx.set_arg(0, 3.0);
    self.process(&ctx);
    CHECK(ctx.get_return<double>() == 24.0);  // 2 * (2 * (2 * 3))
    CHECK(ctx.lists.size() == 1);

    // A copied context does not keep the create_lists reserve.
    g_scripts["countsub"] = sys.parse<double, void>("countsub",
      "{ ctx:list:nums = { add_to = ctx:arg:a + 0.0, add_to = ctx:arg:b + 0.0 }, ctx:list:nums = { count } }");
    const auto caller = sys.parse<double, void>("caller",
      "{ ctx:list:xs = { add_to = 1.0, add_to = 2.0, add_to = 3.0 }, ctx:list:xs = { sum = { execute = { countsub, a = this, b = this } } } }");
    ds::context original;
    original.create_lists(&caller);
    ds::context copy = original;
    caller.process(&copy);
    CHECK(copy.get_return<double>() == 6.0);
    g_scripts.clear();
  }
}

TEST_CASE("audit3 #2b: execute rejects a callee whose shape changed after the caller was compiled") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    g_scripts["sub"] = sys.parse<double, void>("sub", "ctx:arg:n + 0.0");
    const auto caller = sys.parse<double, void>("caller", "{ ctx:list:mine = { add_to = 5.0 }, 1.0, execute = { sub, n = 2.0 } }");
    ds::context ctx;
    ctx.create_lists(&caller);
    caller.process(&ctx);
    CHECK(ctx.get_return<double>() == 3.0);

    for (const auto* body : { "{ ctx:list:xs = { add_to = 1.0 }, ctx:arg:n + 0.0 }", "ctx:arg:n + ctx:arg:m", "{ tick }" }) {
      CAPTURE(std::string_view(body));
      if (std::string_view(body) == "{ tick }") g_scripts["sub"] = sys.parse<void, void>("sub", body);
      else g_scripts["sub"] = sys.parse<double, void>("sub", body);
      ctx.clear();
      ctx.create_lists(&caller);
      CHECK_THROWS_WITH(caller.process(&ctx), doctest::Contains("changed since this script was compiled"));
      CHECK(ctx.lists.size() == 1);
      CHECK(ctx.lists[0].size() == 1);
      CHECK(ctx.list_base == 0);
      CHECK(ctx.execute_depth == 0);
    }
    // Same counts and result type, but the argument is renamed or retyped: n = 2.0 would land in the
    // wrong slot or be read as the wrong type.
    for (const auto* body : { "ctx:arg:k + 0.0", "select = { { condition = ctx:arg:n, 1.0 }, 2.0 }" }) {
      CAPTURE(std::string_view(body));
      g_scripts["sub"] = sys.parse<double, void>("sub", body);
      ctx.clear();
      ctx.create_lists(&caller);
      CHECK_THROWS_WITH(caller.process(&ctx), doctest::Contains("names or types of its arguments"));
      CHECK(ctx.lists.size() == 1);
      CHECK(ctx.execute_depth == 0);
    }
    g_scripts["sub"] = sys.parse<double, void>("sub", "ctx:arg:n * 2.0");   // same signature: accepted
    ctx.clear();
    ctx.create_lists(&caller);
    caller.process(&ctx);
    CHECK(ctx.get_return<double>() == 5.0);
    g_scripts.clear();
  }
}

TEST_CASE("audit3 #3: hitting the execute depth limit leaves the caller's lists intact") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    g_scripts["self"] = sys.parse<void, void>("self", "ctx:list:xs = { add_to = 1.0 }");
    g_scripts["self"] = sys.parse<void, void>("self", "{ ctx:list:xs = { add_to = 1.0 }, execute = { self, xs } }");
    const auto& self = g_scripts["self"];
    ds::context ctx;
    ctx.create_lists(&self);
    for (int run = 0; run < 2; ++run) {
      ctx.lists[0].clear();
      CHECK_THROWS_WITH(self.process(&ctx), doctest::Contains("nests deeper"));
      CHECK(ctx.lists.size() == 1);
      CHECK(ctx.lists[0].size() == ds::context::max_execute_depth + 1);
      CHECK(ctx.list_base == 0);
      CHECK(ctx.execute_depth == 0);
    }
    g_scripts.clear();
  }
}

namespace {
bool keep(double v) {
  if (v == 4.0) throw std::runtime_error("keep 4");
  return v != 2.0;
}
}

TEST_CASE("audit3 #15: filter leaves the list unchanged when its callback throws") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function<&keep, void>("keep");
    const auto s = sys.parse<void, void>("s",
      "{ ctx:list:xs = { add_to = 1.0, add_to = 2.0, add_to = 3.0, add_to = 4.0 }, ctx:list:xs = { filter = keep(this) } }");
    ds::context ctx;
    ctx.create_lists(&s);
    CHECK_THROWS_WITH(s.process(&ctx), doctest::Contains("keep 4"));
    REQUIRE(ctx.lists[0].size() == 4);
    for (size_t i = 0; i < 4; ++i) CHECK(ctx.lists[0][i].get<double>() == double(i + 1));
  }
}

TEST_CASE("audit3 #4: a child's condition in an effect block skips only that child") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    const auto run = [&](const std::string_view src) { return run_effects(sys.parse<void, object_ref>("s", src)); };
    CHECK(run("{ add_v = 1, liege = { condition = nf, add_v = 2 }, add_v = 3 }") == "a1:1;fa1:3;");
    CHECK(run("{ add_v = 1, liege = { condition = nb, add_v = 2 }, add_v = 3 }") == "a1:1;ba11:2;a1:3;");
    CHECK(run("{ tick, { condition = nf, tick }, tick }") == "tft");
    CHECK(run("{ { condition = nf, tick }, { condition = nb, tick }, { condition = nf, tick } }") == "fbtf");
    CHECK(run("each_item_do = { value = { tick, { condition = nf, tick }, tick } }") == "tfttfttft");
    CHECK(run("select = { { condition = nb, tick, { condition = nf, tick }, tick } }") == "btft");
  }
}

TEST_CASE("audit3 #5: a skipped ?= call in an effect context leaves nothing on the stack") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    const auto run = [&](const std::string_view src) { return run_effects(sys.parse<void, object_ref>("s", src)); };
    CHECK(run("{ null_ref ?= { tick }, liege = { add_v = 3 } }") == "a11:3;");
    CHECK(run("{ liege = { null_ref ?= { tick } }, liege = { add_v = 3 } }") == "a11:3;");
    CHECK(run("{ liege ?= { tick }, add_v = 1 }") == "ta1:1;");
    CHECK(run("{ null_ref ?= { tick }, null_ref ?= { tick }, null_ref ?= { tick }, add_v = 4 }") == "a1:4;");
    // A value context still gets its default.
    const auto value = sys.parse<double, object_ref>("v", "{ 2.0, null_ref ?= { 5.0 } }");
    ds::context ctx;
    ctx.set_arg(0, object_ref{ 1 });
    value.process(&ctx);
    CHECK(ctx.get_return<double>() == 2.0);
  }
}

namespace {
double scale(const ds::element_view& v) { return v.get<double>() * 10.0; }
double seen_arg = 0.0;
void on_scale(void*, const std::string_view&, const double&, const std::tuple<ds::element_view>& args) { seen_arg = std::get<0>(args).get<double>(); }
}

TEST_CASE("audit3 #6: on_effect sees the arguments, not the result written over them") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function<&scale, &on_scale>("scale");
    const auto s = sys.parse<double, void>("s", "scale = 5.0");
    ds::context ctx;
    seen_arg = 0.0;
    s.process(&ctx);
    CHECK(ctx.get_return<double>() == 50.0);
    CHECK(seen_arg == 5.0);
  }
}

namespace {
int64_t each_count(const std::function<void(item)>& value) { for (int64_t i = 1; i <= 3; ++i) value(item{ i }); return 3; }
int64_t boom_int(const int64_t) { throw std::runtime_error("boom"); }
double plus_one(const double v) { return v + 1.0; }
int on_plus_one_calls = 0;
void on_plus_one(void*, const std::string_view&, const double&, const std::tuple<double>&) { ++on_plus_one_calls; }
std::vector<std::string> traces;
}

TEST_CASE("audit3 #7: describe() runs on a clean frame and performs no effects") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function_iter<&each_count>("each_count", { "value" });
    sys.register_function<&boom_int, void>("boom_int");
    sys.register_function<&plus_one, &on_plus_one>("plus_one");
    const auto quiet = [](const ds::container::description_entry&) {};

    // (a) A context never prepared for the script's lists.
    const auto lists = sys.parse<double, void>("lists", "{ ctx:list:xs = { add_to = 1.0 }, ctx:list:xs = { count } }");
    ds::context bare;
    CHECK_NOTHROW(lists.describe(&bare, quiet));

    // (b) A context left mid-run by an exception, holding stale stack slots.
    const auto failing = sys.parse<int64_t, void>("failing", "{ 5, boom_int(7) }");
    const auto scoped = sys.parse<int64_t, object_ref>("scoped", "oid");
    ds::context stale;
    CHECK_THROWS(failing.process(&stale));
    stale.set_arg(0, object_ref{ 42 });
    int64_t described = 0;
    scoped.describe(&stale, [&](const ds::container::description_entry& e) {
      if (e.name == "oid" && e.state == ds::container::description_value_state::value) described = e.value.get<int64_t>();
    });
    CHECK(described == 42);

    // (c) Effects reached through a value-returning iterator, on_effect of a value function, trace.
    g_log.clear();
    const auto iter = sys.parse<int64_t, void>("iter", "each_count = { value = { tick } }");
    ds::context ctx;
    iter.describe(&ctx, quiet);
    CHECK(g_log.empty());
    on_plus_one_calls = 0;
    const auto hooked = sys.parse<double, void>("hooked", "plus_one = 1.0");
    hooked.describe(&ctx, quiet);
    CHECK(on_plus_one_calls == 0);
    const auto traced = sys.parse<void, void>("traced", "{ trace = msg, tick }");
    traces.clear();
    ctx.trace = [](const std::string& m) { traces.push_back(m); };
    traced.describe(&ctx, quiet);
    CHECK(traces.empty());
    // A real run still performs all of them.
    iter.process(&ctx);
    CHECK(g_log == "ttt");
    hooked.process(&ctx);
    CHECK(on_plus_one_calls == 1);
    traced.process(&ctx);
    CHECK(traces.size() == 1);
    CHECK(g_log == "tttt");
  }
}

TEST_CASE("audit3 #8: a value-producing select or random needs a value on every path") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "{ 100, select = { } }")), doctest::Contains("at least one block"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "1 + random{ }")), doctest::Contains("at least one weighted block"));
    // Untyped (any) value: every block but the last needs a condition, the last must not have one.
    CHECK_THROWS(((void)sys.parse<void, void>("s", "ctx_save = { a = select = { { condition = nb, 1.0 } } }")));
    // Effects need no value.
    CHECK_NOTHROW(((void)sys.parse<void, void>("s", "{ select = { }, random = { } }")));
    CHECK_NOTHROW(((void)sys.parse<void, void>("s", "select = { { condition = nb, tick } }")));
  }
}

TEST_CASE("audit3 #9: iterator callbacks must be named, known and unique") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "each_item = { value = iv, filtr = { ii > 1 } }")), doctest::Contains("no callback 'filtr'"));
    CHECK_THROWS_WITH(((void)sys.parse<void, void>("s", "each_item_do = { valeu = { tick } }")), doctest::Contains("no callback 'valeu'"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "each_item = { iv }")), doctest::Contains("no callback 'iv'"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "each_item = { value = iv, value = ii }")), doctest::Contains("more than once"));
    const auto ok = sys.parse<double, void>("s", "each_item = { filter = { ii > 1 }, value = iv }");
    ds::context ctx;
    ok.process(&ctx);
    CHECK(ctx.get_return<double>() == 2.5);
    CHECK_NOTHROW(((void)sys.parse<void, void>("s", "{ each_item_do = { condition = nb, value = { tick } } }")));
  }
}

TEST_CASE("audit3 #17: is_in / remove_from compare like ==") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    const auto check = [&](const std::string_view src) {
      const auto s = sys.parse<bool, void>("s", src);
      ds::context ctx;
      ctx.create_lists(&s);
      s.process(&ctx);
      return ctx.get_return<bool>();
    };
    CHECK(check("{ ctx:list:xs = { add_to = 0.0 }, ctx:list:xs = { is_in = -0.0 } }"));
    CHECK(check("{ ctx:list:xs = { add_to = 0.3 }, ctx:list:xs = { is_in = 0.1 + 0.2 } }"));
    CHECK_FALSE(check("{ ctx:list:xs = { add_to = 0.0 / 0.0 }, ctx:list:xs = { is_in = 0.0 / 0.0 } }"));
    CHECK_FALSE(check("{ ctx:list:xs = { add_to = 0.3 }, ctx:list:xs = { is_in = 0.31 } }"));
    CHECK(check("{ ctx:list:xs = { add_to = 7 }, ctx:list:xs = { is_in = 7 } }"));
    CHECK(check("{ ctx:list:xs = { add_to = 0.3, remove_from = 0.1 + 0.2 }, ctx:list:xs = { empty } }"));
  }
}

namespace {
// A handle whose second field is a cache: equal handles may differ in it. Without operator== the bytes
// decided, so `ent_a == ent_b` was false.
struct ent { int32_t id; int32_t cache; bool valid() const { return id != 0; } bool operator==(const ent& o) const { return id == o.id; } };
ent ent_a() { return { 1, 7 }; }
ent ent_b() { return { 1, 9 }; }
ent ent_c() { return { 2, 7 }; }
// No operator==: compared by bytes.
struct raw_ent { int32_t id; int32_t cache; bool valid() const { return id != 0; } };
raw_ent raw_a() { return { 1, 7 }; }
raw_ent raw_b() { return { 1, 9 }; }
}

TEST_CASE("audit3 Q7: a value callback cannot carry its own condition") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "each_item = { value = { condition = nb, iv } }")),
                      doctest::Contains("use 'filter' to skip elements"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "each_item = { filter = { condition = nb, true }, value = { iv } }")),
                      doctest::Contains("move the condition into a nested block"));
    const auto ok = sys.parse<double, void>("s", "each_item = { value = { { condition = nb, iv }, 1.0 } }");
    ds::context ctx;
    g_log.clear();
    ok.process(&ctx);
    CHECK(ctx.get_return<double>() == 6.0);
    CHECK(g_log == "bbb");
  }
}

TEST_CASE("audit3 Q6: object equality uses operator== when the type has one") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function<&ent_a>("ent_a");
    sys.register_function<&ent_b>("ent_b");
    sys.register_function<&ent_c>("ent_c");
    sys.register_function<&raw_a>("raw_a");
    sys.register_function<&raw_b>("raw_b");
    const auto check = [&](const std::string_view src) {
      const auto s = sys.parse<bool, void>("s", src);
      ds::context ctx;
      ctx.create_lists(&s);
      s.process(&ctx);
      return ctx.get_return<bool>();
    };
    CHECK(check("ent_a == ent_b"));
    CHECK_FALSE(check("ent_a == ent_c"));
    CHECK_FALSE(check("ent_a != ent_b"));
    CHECK(check("EQ = { ent_a, ent_b }"));
    CHECK_FALSE(check("raw_a == raw_b"));
    CHECK(check("raw_a == raw_a"));
    CHECK(check("{ ctx:list:es = { add_to = ent_a }, ctx:list:es = { is_in = ent_b } }"));
    CHECK_FALSE(check("{ ctx:list:es = { add_to = ent_a }, ctx:list:es = { is_in = ent_c } }"));
    CHECK(check("{ ctx:list:es = { add_to = ent_a, remove_from = ent_b }, ctx:list:es = { empty } }"));
    CHECK_FALSE(check("{ ctx:list:es = { add_to = raw_a }, ctx:list:es = { is_in = raw_b } }"));

    const auto sw = sys.parse<double, void>("sw", "switch = { value = ent_a, { value = ent_c, 1.0 }, { value = ent_b, 2.0 }, { 3.0 } }");
    ds::context ctx;
    sw.process(&ctx);
    CHECK(ctx.get_return<double>() == 2.0);
  }
}

namespace {
ds::context* reentry_ctx = nullptr;
const ds::container* reentry_inner = nullptr;
double reenter() { reentry_inner->process(reentry_ctx); return 1.0; }
}

TEST_CASE("audit3 #10: process() rejects a context that is already running a script") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function<&reenter>("reenter");
    const auto inner = sys.parse<double, void>("inner", "{ 1.0, 1.0 }");
    const auto outer = sys.parse<double, void>("outer", "{ 1.0, 2.0, reenter, 4.0 }");
    ds::context ctx;
    reentry_ctx = &ctx;
    reentry_inner = &inner;
    CHECK_THROWS_WITH(outer.process(&ctx), doctest::Contains("already running script 'outer'"));
    CHECK(ctx.current_script == nullptr);
    // The context is usable again; a second context works from inside a script.
    inner.process(&ctx);
    CHECK(ctx.get_return<double>() == 2.0);
    // execute still enters nested frames.
    g_scripts["inner"] = sys.parse<double, void>("inner", "{ 1.0, 1.0 }");
    const auto caller = sys.parse<double, void>("caller", "{ 1.0, execute = { inner } }");
    caller.process(&ctx);
    CHECK(ctx.get_return<double>() == 3.0);
    g_scripts.clear();
  }
}

TEST_CASE("audit3 contract: ctx, ctx:list and ctx:arg scopes do not count for prev") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    const auto value = [&](const std::string_view src) {
      const auto s = sys.parse<int64_t, object_ref>("s", src);
      ds::context ctx;
      ctx.create_lists(&s);
      ctx.set_arg(0, object_ref{ 1 });
      s.process(&ctx);
      return ctx.get_return<int64_t>();
    };
    CHECK(value("liege = { prev:oid }") == 1);
    CHECK(value("liege = { ctx = { prev:oid } }") == 1);
    CHECK(value("liege.liege = { ctx = { prev:oid } }") == 11);
    CHECK(value("liege = { ctx = { outer:oid } }") == 11);
    CHECK(value("liege = { liege = { prev = { prev:oid } } }") == 1);
    CHECK_THROWS_WITH(((void)sys.parse<int64_t, object_ref>("s", "ctx = { prev:oid }")), doctest::Contains("no previous scope"));
  }
}

TEST_CASE("audit3 #11: a rejected streamed row leaves no resource peak behind") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    ds::system::options opts;
    opts.error = [](const std::string&) {};
    opts.warning = [](const std::string&) {};
    ds::system sys(opts);
    if (!cfg.safe) sys.toggle_safety();
    if (!cfg.optimize) sys.toggle_optimizations();
    sys.init_basic_functions();
    sys.init_math();
    sys.register_function<&liege>("liege");
    sys.register_function<&add_v>("add_v");
    for (const std::string first : { "liege = { liege = { liege = { liege = { add_v = 1 } } } }", "liege = { liege = { liege = { liege = { bogus } } } }" }) {
      tavl::parser p;
      sys.configure_parser(p);
      ds::system::parse_context pc;
      ds::container c;
      pc.init<void, object_ref>(sys, c);
      pc.max_stack_limit = 4;
      p.flush(first + "\nadd_v = 2\nadd_v = 3\n");
      p.finish();
      std::vector<bool> rejected;
      for (;;) {
        const auto [ev, err] = sys.parse("s", p, pc, c);
        if (ev.type == tavl::event_type::row_end || ev.type == tavl::event_type::eof) rejected.push_back(!err.no_error());
        if (ev.type == tavl::event_type::eof) break;
      }
      REQUIRE(rejected.size() >= 3);
      CHECK(rejected[0]);
      CHECK_FALSE(rejected[1]);
      CHECK_FALSE(rejected[2]);
      CHECK(c.max_stack <= 4);
      CHECK(run_effects(c) == "a1:2;a1:3;");
    }
  }
}

namespace {
int64_t item_id_or_throw(item i) { if (i.id == 2) throw std::runtime_error("bad item"); return i.id; }
int64_t sum_items_skipping(const std::function<int64_t(item)>& value) {
  int64_t s = 0;
  for (int64_t i = 1; i <= 3; ++i) {
    try { s += value(item{ i }); } catch (const std::exception&) {}   // a host iterator skipping faulty items
  }
  return s;
}
int64_t sum_items_skipping_fn(const ds::script_function<int64_t(item)>& value) {
  int64_t s = 0;
  for (int64_t i = 1; i <= 3; ++i) {
    try { s += value(item{ i }); } catch (const std::exception&) {}
  }
  return s;
}
}

TEST_CASE("audit3 #16: a callback that throws leaves the stack as it was before the call") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function<&item_id_or_throw>("item_id_or_throw");
    sys.register_function_iter<&sum_items_skipping>("sum_items", { "value" });
    sys.register_function_iter<&sum_items_skipping_fn>("sum_items_fn", { "value" });
    for (const auto* src : { "{ 100, sum_items = { value = { item_id_or_throw * 10 } } }",
                             "{ 100, sum_items_fn = { value = { item_id_or_throw * 10 } } }" }) {
      CAPTURE(std::string_view(src));
      const auto s = sys.parse<int64_t, void>("s", src);
      ds::context ctx;
      s.process(&ctx);
      CHECK(ctx.get_return<int64_t>() == 140);
      CHECK(ctx.stack.size() == 0);
    }
  }
}

namespace {
int64_t slen(std::string_view s) { return int64_t(s.size()); }
std::string_view name_of(object_ref c) { return c.id == 1 ? "one" : "other"; }
}

TEST_CASE("audit3 #14: ?= guards every scope of a path and a skipped string becomes empty") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function<&slen, void>("slen");
    sys.register_function<&name_of>("name_of");
    const auto run = [&](const std::string_view src) { return run_effects(sys.parse<void, object_ref>("s", src)); };
    CHECK(run("{ null_ref:add_v ?= 5, add_v = 1 }") == "a1:1;");
    CHECK(run("{ null_ref.liege:add_v ?= 5, add_v = 1 }") == "a1:1;");
    CHECK(run("{ liege:add_v ?= 5, add_v = 1 }") == "a11:5;a1:1;");
    CHECK(run("{ liege.liege:add_v ?= 5 }") == "a21:5;");

    const auto value = [&](const std::string_view src) {
      const auto s = sys.parse<int64_t, object_ref>("s", src);
      ds::context ctx;
      ctx.set_arg(0, object_ref{ 1 });
      s.process(&ctx);
      return ctx.get_return<int64_t>();
    };
    CHECK(value("{ 100, slen = { null_ref ?= { name_of } } }") == 100);
    CHECK(value("{ 100, slen = { liege ?= { name_of } } }") == 105);

    const auto str = sys.parse<std::string_view, object_ref>("s", "{ null_ref ?= { name_of } }");
    ds::context ctx;
    ctx.set_arg(0, object_ref{ 1 });
    str.process(&ctx);
    REQUIRE(ctx.is_return<std::string_view>());
    CHECK(ctx.get_return<std::string_view>().empty());
  }
}

TEST_CASE("audit3 #13: switch runs case values and bodies in the enclosing scope, like select") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    const auto run = [&](const std::string_view src) { return run_effects(sys.parse<void, object_ref>("s", src)); };
    CHECK(run("switch = { value = 1, { value = 1, add_v = 2 } }") == "a1:2;");
    CHECK(run("liege = { switch = { value = oid, { value = 1, add_v = 1 }, { value = 11, add_v = 2 } } }") == "a11:2;");
    // Comparing objects: case values are evaluated from the current object, not from the switch value.
    CHECK(run("liege = { switch = { value = this, { value = prev, add_v = 1 }, { value = liege, add_v = 2 }, { add_v = 3 } } }") == "a11:3;");
    CHECK(run("switch = { value = liege, { value = liege, add_v = 7 }, { add_v = 8 } }") == "a1:7;");

    const auto value = [&](const std::string_view src) {
      const auto s = sys.parse<int64_t, object_ref>("s", src);
      ds::context ctx;
      ctx.set_arg(0, object_ref{ 1 });
      s.process(&ctx);
      return ctx.get_return<int64_t>();
    };
    CHECK(value("switch = { value = 1, { value = 1, oid } }") == 1);
    CHECK(value("switch = { value = 1, { value = 1, this:oid } }") == 1);
    CHECK(value("liege = { switch = { value = 2, { value = 2, prev:oid } } }") == 1);
    // The same as the select it stands for.
    CHECK(value("liege = { switch = { value = oid, { value = 11, prev:oid * 100 }, { 0 } } }") ==
          value("liege = { select = { { condition = { oid == 11 }, prev:oid * 100 }, { 0 } } }"));
  }
}

namespace {
void each_child(object_ref r, const std::function<void(object_ref)>& value) { for (int64_t i = 1; i <= 2; ++i) value(object_ref{ r.id * 10 + i }); }
}

TEST_CASE("audit3 contract 1: a call's condition is checked inside the scope it opens") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);
    sys.register_function_iter<&each_child>("each_child", { "value" });
    // Root is 1, liege 11, liege.liege 21.
    const auto run = [&](const std::string_view src) { return run_effects(sys.parse<void, object_ref>("s", src)); };
    CHECK(run("liege = { condition = { oid > 5 }, add_v = 1 }") == "a11:1;");
    CHECK(run("liege = { condition = { oid == 1 }, add_v = 1 }") == "");
    CHECK(run("{ add_v = 1, liege = { condition = { oid == 11 }, add_v = 2 }, add_v = 3 }") == "a1:1;a11:2;a1:3;");
    CHECK(run("liege.liege = { condition = { oid > 25 }, add_v = 2 }") == "");
    CHECK(run("liege.liege = { condition = { oid > 15 }, add_v = 2 }") == "a21:2;");
    CHECK(run("this = { condition = { oid > 5 }, add_v = 2 }") == "");
    // `?=` first: an invalid scope skips the call before its condition is looked at.
    CHECK(run("{ null_ref ?= { condition = { oid > 0 }, add_v = 1 }, add_v = 2 }") == "a1:2;");
    CHECK(run("liege ?= { condition = { oid > 5 }, add_v = 2 }") == "a11:2;");
    // Iterator callback bodies and the root block check their own condition (both were ignored).
    CHECK(run("each_child = { value = { condition = { oid == 12 }, add_v = 3 } }") == "a12:3;");
    CHECK(run("{ condition = nf, tick }") == "f");
    CHECK(run("{ condition = nb, tick }") == "bt");

    const auto value = [&](const std::string_view src) {
      const auto s = sys.parse<int64_t, object_ref>("s", src);
      ds::context ctx;
      ctx.set_arg(0, object_ref{ 1 });
      s.process(&ctx);
      return ctx.get_return<int64_t>();
    };
    CHECK(value("{ 100, liege = { condition = { oid > 5 }, oid } }") == 111);
    CHECK(value("{ 100, liege = { condition = { oid > 50 }, oid } }") == 100);
    CHECK(value("MUL = { 3, liege = { condition = { oid > 5 }, oid } }") == 33);
    CHECK(value("MUL = { 3, liege = { condition = { oid > 50 }, oid } }") == 3);
    const auto truth = [&](const std::string_view src) {
      const auto s = sys.parse<bool, object_ref>("s", src);
      ds::context ctx;
      ctx.set_arg(0, object_ref{ 1 });
      s.process(&ctx);
      return ctx.get_return<bool>();
    };
    CHECK(truth("AND = { true, liege = { condition = { oid > 50 }, false } }"));
    CHECK_FALSE(truth("OR = { false, liege = { condition = { oid > 50 }, true } }"));
    CHECK(truth("OR = { false, liege = { condition = { oid > 5 }, true } }"));
    // The root of a numeric script is an ADD too: a skipped term adds nothing.
    CHECK(value("liege = { condition = { oid > 50 }, oid }") == 0);
    CHECK(value("liege = { condition = { oid > 5 }, oid }") == 11);
  }
}

namespace {
// Streams `src` in chunks of `chunk` bytes; returns the container and the number of rejected rows.
template <typename R>
std::pair<ds::container, size_t> stream_parse(const ds::system& sys, const std::string& src, const size_t chunk) {
  tavl::parser p;
  sys.configure_parser(p);
  ds::system::parse_context pc;
  ds::container c;
  pc.init<R, object_ref>(sys, c);
  size_t pos = 0, rejected = 0;
  bool finished = false;
  for (;;) {
    const auto [ev, err] = sys.parse("s", p, pc, c);
    if (!err.no_error()) rejected += 1;
    if (ev.type == tavl::event_type::eof) break;
    if (ev.type == tavl::event_type::not_enought_data) {
      if (pos < src.size()) { p.flush(std::string_view(src).substr(pos, chunk)); pos += chunk; }
      else if (!finished) { p.finish(); finished = true; }
    }
  }
  return { std::move(c), rejected };
}

template <typename R>
std::string run_streamed_or_whole(const ds::container& c) {
  ds::context ctx;
  ctx.create_lists(&c);
  ctx.set_arg(0, object_ref{ 1 });
  g_log.clear();
  c.process(&ctx);
  std::string out = g_log;
  if constexpr (!std::is_void_v<R>) out += " -> " + std::to_string(ctx.get_return<R>());
  return out;
}

template <typename R>
void check_stream_matches_whole(ds::system& sys, const std::string& streamed, const std::string& whole, const size_t expected_rejected) {
  for (const size_t chunk : { size_t(1), size_t(3), size_t(1000) }) {
    CAPTURE(streamed);
    CAPTURE(chunk);
    sys.reseed(sys.get_seed());
    const auto [s, rejected] = stream_parse<R>(sys, streamed, chunk);
    sys.reseed(sys.get_seed());
    const auto w = sys.parse<R, object_ref>("s", whole);
    CHECK(rejected == expected_rejected);
    CHECK(ds::disassemble(s) == ds::disassemble(w));
    CHECK(run_streamed_or_whole<R>(s) == run_streamed_or_whole<R>(w));
  }
}
}

TEST_CASE("audit3 #12: a streamed script is the script its accepted text would be") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    ds::system::options opts;
    opts.error = [](const std::string&) {};
    opts.warning = [](const std::string&) {};
    ds::system sys(opts);
    if (!cfg.safe) sys.toggle_safety();
    if (!cfg.optimize) sys.toggle_optimizations();
    sys.init_basic_functions();
    sys.init_math();
    sys.register_function<&liege>("liege");
    sys.register_function<&oid>("oid");
    sys.register_function<&add_v>("add_v");
    sys.register_function<&tick>("tick");
    sys.register_function<&nf>("nf");
    sys.register_function<&nb>("nb");

    check_stream_matches_whole<double>(sys, "1\n2\n", "1\n2\n", 0);
    check_stream_matches_whole<double>(sys, "1\n2.5\n3", "1\n2.5\n3", 0);
    check_stream_matches_whole<int64_t>(sys, "9223372036854775807\n1", "9223372036854775807\n1", 0);
    check_stream_matches_whole<double>(sys, "oid\nliege:oid, chance", "oid\nliege:oid, chance", 0);
    check_stream_matches_whole<bool>(sys, "false\ntrue", "false\ntrue", 0);
    check_stream_matches_whole<bool>(sys, "nf\nnb", "nf\nnb", 0);
    check_stream_matches_whole<void>(sys, "tick\ncondition = nf\nadd_v = 2", "tick\ncondition = nf\nadd_v = 2", 0);
    // Rejected rows drop out; the rest compiles as if they had never been there.
    check_stream_matches_whole<double>(sys, "1\nbogus\n2", "1\n\n2", 1);
    check_stream_matches_whole<int64_t>(sys, "1, 2.5, 3", "1,    3", 1);
    check_stream_matches_whole<void>(sys, "add_v = 1\nadd_v = \nadd_v = 3", "add_v = 1\n\nadd_v = 3", 1);
  }
}

TEST_CASE("audit3 P3: node_view on an empty container, extra arguments, execute argument errors, positions, debug helpers in value blocks") {
  for (const auto cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    auto sys = make(cfg);

    // #19
    const ds::container empty;
    ds::node_view view;
    CHECK(view.traverse(&empty, [](auto&&...) { return true; }));

    // #20
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "value_or = { nb, 1.0, 2.0, 3.0 }")), doctest::Contains("Too many arguments for function 'value_or'"));
    CHECK_THROWS_WITH(((void)sys.parse<bool, void>("s", "EQ = { 1, 1, 1 }")), doctest::Contains("Too many arguments for function 'EQ'"));
    CHECK_NOTHROW(((void)sys.parse<double, void>("s", "value_or = { nb, 1.0, 2.0 }")));

    // #21
    g_scripts["sub"] = sys.parse<double, void>("sub", "ctx:arg:a + 0.0");
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "execute = { sub, a = 1, a = 3 }")), doctest::Contains("'a' of 'sub' is given more than once"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "execute = { sub, a = 1, b = 3 }")), doctest::Contains("has no argument 'b'"));
    g_scripts.clear();

    // #22
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "{\n  1 + (select = { })\n}")), doctest::Contains("@ 2:"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "1 + (2, 3)")), doctest::Contains("@ 1:"));

    // #26: trace and assert are allowed in a value block, like ctx_save.
    const auto traced = sys.parse<double, void>("s", "{ trace = msg, 1.0, assert = { true, msg }, 2.0 }");
    ds::context ctx;
    traces.clear();
    ctx.trace = [](const std::string& m) { traces.push_back(m); };
    traced.process(&ctx);
    CHECK(ctx.get_return<double>() == 3.0);
    CHECK(traces.size() == 1);
  }
}

TEST_CASE("audit3 #22: normalization errors carry a position") {
  auto sys = make(configs[0]);
  CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "{\n  1 + select = { }\n}")), doctest::Contains("@ 2:"));
  CHECK_THROWS_WITH(((void)sys.parse<void, object_ref>("s", "{\n  tick\n  liege..liege:tick\n}")), doctest::Contains("@ 3:"));
}
