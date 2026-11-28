#include <doctest/doctest.h>
#include <algorithm>
#include <span>
#include <unordered_map>
#include <string>
#include <vector>
#include "devils_script/system.h"

namespace ds = devils_script;

namespace {

template <typename T>
struct handle {
  T* ptr;
  size_t type;
  T& operator*() const { return *ptr; }
  bool valid() const { return ptr != nullptr; }
};

struct person {
  uint16_t age;
  int charisma;
  void add_charisma(int c) { charisma += c; }
};

static uint16_t person_age(handle<person> p) { return (*p).age; }
static handle<person> person_self(handle<person> p) { return p; }

// A distinct object type, used to test root-scope type mismatch between caller and sub-script.
struct city {
  int population;
};
static int city_pop(handle<city> c) { return (*c).population; }

// A registry of compiled sub-scripts wired into the system's script resolver.
struct registry {
  std::unordered_map<std::string, const ds::script_container*> table;
  void add(std::string name, const ds::container& c) { table.emplace(std::move(name), &c); }
  void install(ds::system& sys) {
    sys.set_script_resolver([this](std::string_view name) -> const ds::script_container* {
      const auto it = table.find(std::string(name));
      return it == table.end() ? nullptr : it->second;
    });
  }
};

}

TEST_CASE("packet execution preserves rolls, branches, list callbacks and nested scripts") {
  for (const bool optimized : {false, true}) {
    CAPTURE(optimized);
    ds::system sys;
    sys.init_basic_functions();
    sys.init_math();
    if (!optimized) sys.toggle_optimizations();
    const auto sub = sys.parse<double, void>("roll_list", R"ds({
      ctx_save = { first = chance }
      ctx:list:rolls = { add_to = ctx:saved:first, add_to = chance }
      ctx:list:rolls = { sum = { this + chance } }
    })ds");
    registry scripts;
    scripts.add("roll_list", sub);
    scripts.install(sys);
    const auto script = sys.parse<double, void>("choose", R"ds(random = {
      { weight = 1.0, execute = { roll_list } }
      { weight = 2.0, { 10.0, execute = { roll_list } } }
    })ds");
    size_t chance_kernels = 0;
    size_t weight_kernels = 0;
    for (size_t i = 0; i < script.cmds.size(); ++i) {
      switch (ds::find_basicf_by_fp(script.cmds[i].fp)) {
        case ds::basicf::chance: chance_kernels += script.has_packet_kernel(i); break;
        case ds::basicf::sumsetstack:
        case ds::basicf::mulsetstack:
        case ds::basicf::cmplesseqd2: weight_kernels += script.has_packet_kernel(i); break;
        default: break;
      }
    }
    CHECK(chance_kernels == 1);
    CHECK(weight_kernels == 4);
    constexpr auto count = ds::script_container::max_independent_batch_size;
    std::vector<ds::context> contexts(count);
    std::vector<ds::context*> rows(count);
    std::vector<double> expected(count);
    const auto prepare = [&](ds::context& ctx, const size_t i) {
      ctx.clear();
      ctx.create_lists(&script);
      ctx.prng_state = 17;
      ctx.random_stream = i;
    };
    for (size_t i = 0; i < count; ++i) {
      rows[i] = &contexts[i];
      prepare(contexts[i], i);
      script.process(rows[i]);
      expected[i] = contexts[i].get_return<double>();
      prepare(contexts[i], i);
    }
    if (count >= 64) {
      CHECK(std::any_of(expected.begin(), expected.end(), [](double v) { return v < 4.0; }));
      CHECK(std::any_of(expected.begin(), expected.end(), [](double v) { return v >= 10.0; }));
    }
    if (count >= 2) CHECK(expected[0] != expected[1]);
    script.process_batch(rows, ds::batch_order::independent);
    for (size_t i = 0; i < count; ++i) {
      CHECK(contexts[i].get_return<double>() == expected[i]);
      CHECK(contexts[i].current_script == nullptr);
      prepare(contexts[i], i);
    }
    std::reverse(rows.begin(), rows.end());
    const std::span reversed(rows);
    script.process_batch(reversed.first(count / 2), ds::batch_order::independent);
    script.process_batch(reversed.subspan(count / 2), ds::batch_order::independent);
    for (size_t i = 0; i < count; ++i) {
      CHECK(contexts[i].get_return<double>() == expected[i]);
    }
  }
}

TEST_CASE("execute: script-in-script calls") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&person_age>("age");
  sys.register_function<&person::add_charisma, handle<person>>("add_charisma");

  // Root-less sub-script: returns the sum of two named double arguments.
  const auto addup = sys.parse<double, void>("addup", "ctx:arg:base + ctx:arg:bonus");
  // Rooted sub-script: returns the person's age plus a named bonus.
  const auto agebonus = sys.parse<double, handle<person>>("agebonus", "age + ctx:arg:bonus");
  // Rooted effect sub-script: bumps the person's charisma by a named amount.
  const auto boost = sys.parse<void, handle<person>>("boost", "add_charisma = ctx:arg:amount");

  registry reg;
  reg.add("addup", addup);
  reg.add("agebonus", agebonus);
  reg.add("boost", boost);
  reg.install(sys);

  person p{ 40, 7 };
  handle<person> ph{ &p, 0 };

  SUBCASE("root-less call returns value") {
    const auto cont = sys.parse<double, void>("caller", "execute = { addup, base = 10, bonus = 5 }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(15.0));
  }

  SUBCASE("rooted call passes current scope implicitly") {
    const auto cont = sys.parse<double, handle<person>>("caller", "execute = { agebonus, bonus = 2 }");
    ds::context ctx;
    ctx.clear();
    ctx.set_arg(0, ph);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(42.0));
  }

  SUBCASE("rooted effect mutates through the sub-script") {
    const auto cont = sys.parse<void, handle<person>>("caller", "execute = { boost, amount = 3 }");
    ds::context ctx;
    ctx.clear();
    ctx.set_arg(0, ph);
    cont.process(&ctx);
    CHECK(p.charisma == 10);
  }

  SUBCASE("execute result composes in a block") {
    const auto cont = sys.parse<double, void>("caller", "{ 100, execute = { addup, base = 1, bonus = 2 } }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(103.0));
  }

  SUBCASE("two executes in one script keep frames isolated") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ execute = { addup, base = 1, bonus = 2 }, execute = { addup, base = 10, bonus = 20 } }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(33.0));
  }

  SUBCASE("nested execute stacks frame_base correctly") {
    // `nested` itself calls `addup`, so this exercises a sub-script running inside a sub-script
    // (two stacked frame_base offsets) without copying the parent stack.
    const auto nested = sys.parse<double, void>("nested", "execute = { addup, base = 100, bonus = ctx:arg:b }");
    registry reg2;
    reg2.add("addup", addup);
    reg2.add("nested", nested);
    reg2.install(sys);

    const auto cont = sys.parse<double, void>("caller", "execute = { nested, b = 5 }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(105.0));
  }

  SUBCASE("sub using switch resolves packed stack indices under frame_base") {
    // `switch` emits cmpeq2 (packed two stack indices). Running it as a sub-script verifies those
    // absolute indices are offset by frame_base instead of relying on a zero-based parent stack.
    const auto switched = sys.parse<double, void>(
      "switched", "{ switch = { value = 2, { value = 1, 10 }, { value = 2, ctx:arg:bump } } }");
    registry reg2;
    reg2.add("switched", switched);
    reg2.install(sys);

    const auto cont = sys.parse<double, void>("caller", "execute = { switched, bump = 20 }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(20.0));
  }
}

TEST_CASE("execute: sub-script saved values are frame-local") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Root-less sub that writes a ctx_save slot, then reads it back twice (returns 2*n).
  const auto savesub = sys.parse<double, void>(
    "savesub", "{ ctx_save = { number = ctx:arg:n + 0.0 }, ctx:saved:number + ctx:saved:number }");

  registry reg;
  reg.add("savesub", savesub);
  reg.install(sys);

  SUBCASE("sub using ctx_save runs correctly under saved_base") {
    const auto cont = sys.parse<double, void>("caller", "execute = { savesub, n = 3 }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(6.0));
  }

  SUBCASE("caller's saved value survives a sub that saves into the same logical slot") {
    // Caller's `keep` and the sub's `number` are both saved slot 0; the sub's saved frame must sit
    // ABOVE the caller's via saved_base, so reading ctx:saved:keep after the call still sees 100.
    const auto cont = sys.parse<double, void>(
      "caller", "{ ctx_save = { keep = 100 }, execute = { savesub, n = 3 }, ctx:saved:keep }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(106.0));  // 6 from the sub + 100 kept
  }

  SUBCASE("nested saves stack: caller -> sub -> sub each keep their own slot") {
    // `outer` saves its own slot then calls savesub, so three saved frames stack via saved_base.
    const auto outer = sys.parse<double, void>(
      "outer", "{ ctx_save = { mid = 50 }, execute = { savesub, n = ctx:arg:m + 0.0 }, ctx:saved:mid }");
    registry reg2;
    reg2.add("savesub", savesub);
    reg2.add("outer", outer);
    reg2.install(sys);

    const auto cont = sys.parse<double, void>(
      "caller", "{ ctx_save = { keep = 100 }, execute = { outer, m = 4 }, ctx:saved:keep }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    // outer = (2*4) + 50 = 58; caller = 58 + 100 = 158
    CHECK(ctx.get_return<double>() == doctest::Approx(158.0));
  }
}

TEST_CASE("execute: sub-script lists are frame-local scratch") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Root-less sub that builds a 2-element list from its args and returns its element count.
  const auto countsub = sys.parse<double, void>(
    "countsub",
    "{ ctx:list:nums = { add_to = ctx:arg:a + 0.0, add_to = ctx:arg:b + 0.0 }, ctx:list:nums = { count } }");

  registry reg;
  reg.add("countsub", countsub);
  reg.install(sys);

  SUBCASE("sub using a list internally runs (lists appended/shrunk per call)") {
    const auto cont = sys.parse<double, void>("caller", "execute = { countsub, a = 3.0, b = 4.0 }");
    ds::context ctx;
    ctx.clear();                 // caller has no lists and never calls create_lists
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(2.0));
  }

  SUBCASE("two list-using executes do not accumulate (scratch is dropped on return)") {
    const auto cont = sys.parse<double, void>(
      "caller", "{ execute = { countsub, a = 1.0, b = 2.0 }, execute = { countsub, a = 10.0, b = 20.0 } }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(4.0));  // 2 + 2; would be 6 if scratch carried over
  }

  SUBCASE("caller's own list is untouched by a sub that also uses a list") {
    // Caller's `mine` and the sub's `nums` are both list slot 0; list_base must place the sub's list
    // ABOVE the caller's, so `mine` still counts 1 (would total 6 if the sub appended into it).
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:mine = { add_to = 100.0 }, execute = { countsub, a = 3.0, b = 4.0 }, ctx:list:mine = { count } }");
    ds::context ctx;
    ctx.clear();
    ctx.create_lists(&cont);     // caller owns one list
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(3.0));  // 2 from the sub + 1 kept
  }
}

TEST_CASE("execute: in/out list binding (path B)") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Void sub that appends an arg-derived value to its `nums` list.
  const auto adder = sys.parse<void, void>("adder", "{ ctx:list:nums = { add_to = ctx:arg:v + 0.0 } }");
  // Sub that counts whatever its `nums` list holds.
  const auto counter = sys.parse<double, void>("counter", "ctx:list:nums = { count }");

  registry reg;
  reg.add("adder", adder);
  reg.add("counter", counter);
  reg.install(sys);

  SUBCASE("sub reads the caller's bound list contents (caller -> sub)") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:nums = { add_to = 5.0, add_to = 6.0 }, execute = { counter, nums } }");
    ds::context ctx;
    ctx.clear();
    ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(2.0));  // sub sees the caller's 2 elements
  }

  SUBCASE("sub mutations land in the caller's bound list (sub -> caller)") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:nums = { add_to = 1.0 }, execute = { adder, nums, v = 2.0 }, ctx:list:nums = { count } }");
    ds::context ctx;
    ctx.clear();
    ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(2.0));  // [1.0] + sub's 2.0 == 2 elements
  }

  SUBCASE("an unbound same-named list stays sub-local scratch (binding is opt-in)") {
    // `nums` is NOT listed in the execute, so the sub's `nums` is fresh scratch and the caller's list
    // is untouched: count stays 1, not 2.
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:nums = { add_to = 1.0 }, execute = { adder, v = 2.0 }, ctx:list:nums = { count } }");
    ds::context ctx;
    ctx.clear();
    ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(1.0));
  }

  SUBCASE("binding an unknown sub list parameter is a parse error") {
    CHECK_THROWS(sys.parse<double, void>("caller", "execute = { counter, nope }"));
  }
}

TEST_CASE("execute: in/out scalar arguments (write-back)") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Void sub that adds 10 to its `v` argument in place (via arg:set).
  const auto bump = sys.parse<void, void>("bump", "{ ctx_set = { v = ctx:arg:v + 10.0 } }");

  registry reg;
  reg.add("bump", bump);
  reg.install(sys);

  SUBCASE("a bare ctx:saved lvalue is in/out — the sub's change is written back") {
    const auto cont = sys.parse<double, void>(
      "caller", "{ ctx_save = { x = 5.0 }, execute = { bump, v = ctx:saved:x }, ctx:saved:x }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(15.0));  // 5 + 10 written back
  }

  SUBCASE("a computed expression is by-value — the caller's slot is untouched") {
    const auto cont = sys.parse<double, void>(
      "caller", "{ ctx_save = { x = 5.0 }, execute = { bump, v = ctx:saved:x + 0.0 }, ctx:saved:x }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(5.0));  // by-value: x stays 5
  }

  SUBCASE("a bare ctx:arg lvalue is in/out — written back into the caller's arg") {
    const auto cont = sys.parse<double, void>(
      "caller", "{ execute = { bump, v = ctx:arg:y }, ctx:arg:y }");
    ds::context ctx;
    ctx.clear();
    ctx.set_arg(cont.find_arg("y"), 7.0);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(17.0));  // 7 + 10 written back into arg y
  }

  SUBCASE("two in/out args write back independently") {
    const auto add = sys.parse<void, void>(
      "add2", "{ ctx_set = { a = ctx:arg:a + 1.0, b = ctx:arg:b + 100.0 } }");
    registry reg2;
    reg2.add("add2", add);
    reg2.install(sys);

    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx_save = { p = 1.0, q = 2.0 }, execute = { add2, a = ctx:saved:p, b = ctx:saved:q }, ctx:saved:p + ctx:saved:q }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(104.0));  // (1+1) + (2+100)
  }

  SUBCASE("in/out write-back survives nested execute") {
    // `outer` forwards its own in/out arg into bump, so the write-back chains two frames deep.
    const auto outer = sys.parse<void, void>("outer", "execute = { bump, v = ctx:arg:w }");
    registry reg2;
    reg2.add("bump", bump);
    reg2.add("outer", outer);
    reg2.install(sys);

    const auto cont = sys.parse<double, void>(
      "caller", "{ ctx_save = { x = 1.0 }, execute = { outer, w = ctx:saved:x }, ctx:saved:x }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(11.0));  // 1 + 10 chained back to the caller
  }
}

TEST_CASE("execute: no-scope, no-arg, and prev invariants") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&person_age>("age");
  sys.register_function<&person_self>("self");

  // A scope-less, argument-less sub-script: needs no environment at all.
  const auto const_script = sys.parse<double, void>("const_script", "5 + 5");
  // A rooted sub whose `prev` (inside a nested object scope) refers back to its OWN root scope.
  const auto prevsub = sys.parse<double, handle<person>>("prevsub", "self = { prev:age }");

  registry reg;
  reg.add("const_script", const_script);
  reg.add("prevsub", prevsub);
  reg.install(sys);

  person p{ 40, 7 };
  handle<person> ph{ &p, 0 };

  SUBCASE("no-arg root-less sub runs with no scope (braced form)") {
    const auto cont = sys.parse<double, void>("caller", "execute = { const_script }");
    ds::context ctx;
    ctx.clear();                 // bare context: no scope, no args
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(10.0));
  }

  SUBCASE("no-arg root-less sub runs with no scope (bare-name form)") {
    const auto cont = sys.parse<double, void>("caller", "execute = const_script");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(10.0));
  }

  SUBCASE("'this' in a scope-less script is a parse error") {
    CHECK_THROWS(sys.parse<double, void>("x", "this"));
  }

  SUBCASE("'prev' in a scope-less script is a parse error") {
    CHECK_THROWS(sys.parse<double, void>("x", "prev"));
  }

  SUBCASE("'prev' that exceeds the script's own scopes is a parse error (cannot reach a caller)") {
    // Only the root scope exists, so `prev` has nothing outer to walk to — it must fail at compile
    // time rather than ever reaching into a parent frame at runtime.
    CHECK_THROWS(sys.parse<double, handle<person>>("x", "prev:age"));
  }

  SUBCASE("sub-script 'prev' resolves its own frame under frame_base") {
    const auto cont = sys.parse<double, handle<person>>("caller", "execute = { prevsub }");
    ds::context ctx;
    ctx.clear();
    ctx.set_arg(0, ph);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(40.0));
  }
}

TEST_CASE("execute: heavy stack arithmetic under frame_base") {
  // `random` is the most stack-index-heavy builtin: it builds a running prefix-sum across slots
  // (sumsetstack), scales the roll into a slot (mulsetstack), compares (cmplesseqd2) and erases
  // temporaries high-index-first. Every one of those is an ABSOLUTE main-stack index, so running a
  // `random` sub-script proves they are rebased by frame_base instead of assuming a zero-based stack.
  // We make selection deterministic by putting all weight on the first branch (cumulative weight is
  // 1 there, so roll*total <= 1 always picks it) — no dependence on prng_state.
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&person_age>("age");

  // Root-less weighted random: always returns its first branch's value (a named arg).
  const auto randweighted = sys.parse<double, void>(
    "randweighted", "{ random = { { weight = 1, ctx:arg:hi }, { weight = 0, 999.0 } } }");
  // Rooted weighted random: always returns the person's age (read through the implicit root scope).
  // `age + 0.0` promotes the uint16 result to double so both branches share one type.
  const auto randrooted = sys.parse<double, handle<person>>(
    "randrooted", "{ random = { { weight = 1, age + 0.0 }, { weight = 0, 999.0 } } }");

  registry reg;
  reg.add("randweighted", randweighted);
  reg.add("randrooted", randrooted);
  reg.install(sys);

  person p{ 40, 7 };
  handle<person> ph{ &p, 0 };

  SUBCASE("random sub-script resolves prefix-sum/scale/compare/erase indices under frame_base") {
    // The leading 1000 sits on the parent stack, so the sub runs at frame_base = 1: every random
    // stack op must add that offset or it would read/clobber the parent's 1000.
    const auto cont = sys.parse<double, void>("caller", "{ 1000, execute = { randweighted, hi = 7 } }");
    ds::context ctx;
    ctx.clear();
    ctx.prng_state = 125;     // irrelevant to the outcome; set only to prove determinism
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(1007.0));
  }

  SUBCASE("rooted random sub-script reads root via pushthis under frame_base") {
    // frame_base here is 2 (the 1000, plus the implicitly-pushed root copy) — exercises pushthis and
    // the packed random ops stacked on the same offset.
    const auto cont = sys.parse<double, handle<person>>("caller", "{ 1000, execute = { randrooted } }");
    ds::context ctx;
    ctx.clear();
    ctx.set_arg(0, ph);
    ctx.prng_state = 555;
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(1040.0));
  }

  SUBCASE("random sub-script result matches the same script run at top level") {
    // Differential check: identical body at frame_base 0 vs frame_base 1 must agree for any roll.
    const auto direct = sys.parse<double, void>(
      "direct", "{ random = { { weight = 1, 3 }, { weight = 2, 6 }, { weight = 3, 9 } } }");
    registry reg2;
    reg2.add("direct", direct);
    reg2.install(sys);
    const auto cont = sys.parse<double, void>("caller", "{ 0, execute = { direct } }");

    ds::context base;
    base.clear();
    base.prng_state = 7777;
    direct.process(&base);

    ds::context off;
    off.clear();
    off.prng_state = 7777;
    cont.process(&off);

    REQUIRE(base.is_return<double>());
    REQUIRE(off.is_return<double>());
    CHECK(off.get_return<double>() == doctest::Approx(base.get_return<double>()));
  }
}

TEST_CASE("execute: parse-time errors") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&person_age>("age");
  sys.register_function<&city_pop>("city_pop");

  const auto addup = sys.parse<double, void>("addup", "ctx:arg:base + ctx:arg:bonus");
  const auto agebonus = sys.parse<double, handle<person>>("agebonus", "age + ctx:arg:bonus");
  // A sub-script rooted on a DIFFERENT object type than the caller will provide.
  const auto citypop = sys.parse<double, handle<city>>("citypop", "city_pop");

  registry reg;
  reg.add("addup", addup);
  reg.add("agebonus", agebonus);
  reg.add("citypop", citypop);
  reg.install(sys);

  SUBCASE("unknown script") {
    CHECK_THROWS(sys.parse<double, void>("caller", "execute = { nope, x = 1 }"));
  }
  SUBCASE("missing argument") {
    CHECK_THROWS(sys.parse<double, void>("caller", "execute = { addup, base = 1 }"));
  }
  SUBCASE("unknown (extra) argument") {
    CHECK_THROWS(sys.parse<double, void>("caller", "execute = { addup, base = 1, bonus = 2, extra = 3 }"));
  }
  SUBCASE("rooted sub-script without an active scope") {
    CHECK_THROWS(sys.parse<double, void>("caller", "execute = { agebonus, bonus = 1 }"));
  }

  // --- argument-type checking: a sub-script that does not receive the right types must reject ---
  SUBCASE("non-convertible argument type (string given for a string-vs-double clash)") {
    // addup's args are doubles; a string literal is not numerically convertible -> parse error.
    CHECK_THROWS(sys.parse<double, void>("caller", "execute = { addup, base = \"oops\", bonus = 5 }"));
  }
  SUBCASE("numeric arguments still convert (int literal feeds a double arg)") {
    // The complement of the above: bool/int/double DO convert, so this must compile and run.
    const auto cont = sys.parse<double, void>("caller", "execute = { addup, base = 1, bonus = 2 }");
    ds::context ctx;
    ctx.clear();
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(3.0));
  }

  // --- root-scope matching: the sub's required root type must match what the caller provides ---
  SUBCASE("root scope type mismatch between caller and sub-script") {
    // Caller's current scope is handle<person>, but `citypop` is rooted on handle<city>.
    CHECK_THROWS(sys.parse<double, handle<person>>("caller", "execute = { citypop }"));
  }
  SUBCASE("matching root scope type compiles") {
    CHECK_NOTHROW(sys.parse<double, handle<city>>("caller", "execute = { citypop }"));
  }

  // --- return-value matching: the sub's return type must satisfy the caller's context ---
  SUBCASE("value-returning sub used in an effect (void) context") {
    CHECK_THROWS(sys.parse<void, void>("caller", "execute = { addup, base = 1, bonus = 2 }"));
  }
  SUBCASE("return type incompatible with the caller's expected object type") {
    // addup returns double; the caller's script must yield handle<person> -> incompatible.
    CHECK_THROWS(sys.parse<handle<person>, void>("caller", "execute = { addup, base = 1, bonus = 2 }"));
  }
}


// max_stack / max_saved: parse-time peak resource usage, accounting for `execute` nesting (the VM
// stack and the saved-value frame are reused, so a sub-script's frame stacks on top of the caller's).
TEST_CASE("execute: parse-time stack/saved usage") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Leaf sub-scripts with no nested execute: usage is fully local.
  const auto addup = sys.parse<double, void>("addup", "ctx:arg:base + ctx:arg:bonus");
  // 1 own saved slot, no nested execute -> max_saved == 1.
  const auto savesub = sys.parse<double, void>(
    "savesub", "{ ctx_save = { number = ctx:arg:n + 0.0 }, ctx:saved:number + ctx:saved:number }");

  registry reg;
  reg.add("addup", addup);
  reg.add("savesub", savesub);
  reg.install(sys);

  SUBCASE("leaf script has zero saved usage") {
    CHECK(addup.max_saved == 0);
    CHECK(addup.max_stack > 0);
  }

  SUBCASE("leaf script counts its own saved slots") {
    CHECK(savesub.saved.size() == 1);
    CHECK(savesub.max_saved == 1);
  }

  SUBCASE("a caller's stack peak covers the sub-script stacked above its frame") {
    // At the execute site the sub runs above the caller's frame, so the caller's peak is at least
    // the sub's own peak (and at least the argument-pushing depth).
    const auto caller = sys.parse<double, void>("caller", "execute = { addup, base = 10, bonus = 5 }");
    CHECK(caller.max_stack >= addup.max_stack);
  }

  SUBCASE("saved frame accumulates with nesting depth") {
    reg.install(sys);
    // outer: 1 own saved slot + executes savesub (1) -> 2.
    const auto outer = sys.parse<double, void>(
      "outer", "{ ctx_save = { mid = 50 }, execute = { savesub, n = ctx:arg:m + 0.0 }, ctx:saved:mid }");
    reg.add("outer", outer);
    reg.install(sys);
    CHECK(outer.max_saved == 2);

    // top: 1 own saved slot + executes outer (2) -> 3.
    const auto top = sys.parse<double, void>(
      "top", "{ ctx_save = { keep = 100 }, execute = { outer, m = 4 }, ctx:saved:keep }");
    CHECK(top.max_saved == 3);
  }

  SUBCASE("a script exceeding the saved-value limit is rejected at parse time") {
    // 17 saved slots > context::local_vars_size (16, the default max_saved_limit).
    CHECK_THROWS(sys.parse<double, void>(
      "toomany",
      "{ ctx_save = { a=0.0,b=0.0,c=0.0,d=0.0,e=0.0,f=0.0,g=0.0,h=0.0,i=0.0,"
      "j=0.0,k=0.0,l=0.0,m=0.0,n=0.0,o=0.0,p=0.0,q=0.0 }, ctx:saved:a }"));
  }
}

// List-pipeline callbacks that call execute: the heavily-mixed case (stack + args + lists). Before the
// max_lists reserve, a callback running a list-using sub grew ctx->lists and reallocated it, dangling
// the `list&` the running pipeline holds — crashing map/filter write-back. And binding the very list
// being iterated is rejected at parse so a sub can't mutate it mid-iteration.
TEST_CASE("execute: inside list-pipeline callbacks") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Sub that builds its OWN 2-element scratch list and returns its count (== 2). Uses a list, so
  // executing it grows ctx->lists.
  const auto countsub = sys.parse<double, void>(
    "countsub", "{ ctx:list:nums = { add_to = ctx:arg:a + 0.0, add_to = ctx:arg:b + 0.0 }, ctx:list:nums = { count } }");
  // Bool sub that also allocates a list (frame growth) and returns a > 0.5.
  const auto bigsub = sys.parse<bool, void>(
    "bigsub", "{ ctx:list:t = { add_to = ctx:arg:a + 0.0 }, ctx:arg:a + 0.0 > 0.5 }");
  // Counts a bound (in/out) list `nums`.
  const auto counter = sys.parse<double, void>("counter", "ctx:list:nums = { count }");

  registry reg;
  reg.add("countsub", countsub);
  reg.add("bigsub", bigsub);
  reg.add("counter", counter);
  reg.install(sys);

  SUBCASE("max_lists accounts for a list-using sub stacked above the caller's lists") {
    CHECK(countsub.max_lists == 1);
    const auto cont = sys.parse<double, void>(
      "caller", "{ ctx:list:xs = { add_to = 1.0 }, ctx:list:xs = { sum = { execute = { countsub, a = 1.0, b = 2.0 } } } }");
    CHECK(cont.max_lists == 2);  // 1 own list (xs) + countsub's 1
  }

  SUBCASE("map callback runs a list-using sub (no realloc crash)") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:xs = { add_to = 1.0, add_to = 2.0, add_to = 3.0 }, "
      "ctx:list:xs = { map = { execute = { countsub, a = 1.0, b = 2.0 } } }, ctx:list:xs = { sum = this } }");
    ds::context ctx; ctx.clear(); ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(6.0));  // 3 elements each mapped to 2
  }

  SUBCASE("filter callback runs a list-using sub (write-back stays valid)") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:xs = { add_to = 1.0, add_to = 2.0, add_to = 3.0 }, "
      "ctx:list:xs = { filter = { execute = { bigsub, a = 2.0 } } }, ctx:list:xs = { count } }");
    ds::context ctx; ctx.clear(); ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(3.0));  // predicate true for all -> keep all 3
  }

  SUBCASE("reducer callback runs a list-using sub") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:xs = { add_to = 1.0, add_to = 2.0, add_to = 3.0 }, "
      "ctx:list:xs = { sum = { execute = { countsub, a = 1.0, b = 2.0 } } } }");
    ds::context ctx; ctx.clear(); ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(6.0));  // 3 elements summing 2 each
  }

  SUBCASE("a callback may read another list (comparing two lists)") {
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:ys = { add_to = 7.0, add_to = 8.0 }, ctx:list:xs = { add_to = 1.0, add_to = 2.0, add_to = 3.0 }, "
      "ctx:list:xs = { sum = { ctx:list:ys = { count } } } }");
    ds::context ctx; ctx.clear(); ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(6.0));  // each of 3 xs adds ys.count (2)
  }

  SUBCASE("binding the list currently being iterated is a parse error") {
    CHECK_THROWS(sys.parse<double, void>(
      "caller",
      "{ ctx:list:nums = { add_to = 1.0, add_to = 2.0 }, ctx:list:nums = { sum = { execute = { counter, nums } } } }"));
  }

  SUBCASE("binding a DIFFERENT list inside a callback is allowed") {
    // The callback iterates xs but binds the caller's `nums` (the sub's list parameter) — a distinct
    // list from the one being iterated, so there is no conflict.
    const auto cont = sys.parse<double, void>(
      "caller",
      "{ ctx:list:nums = { add_to = 5.0, add_to = 6.0 }, ctx:list:xs = { add_to = 1.0, add_to = 2.0 }, "
      "ctx:list:xs = { sum = { execute = { counter, nums } } } }");
    ds::context ctx; ctx.clear(); ctx.create_lists(&cont);
    cont.process(&ctx);
    REQUIRE(ctx.is_return<double>());
    CHECK(ctx.get_return<double>() == doctest::Approx(4.0));  // 2 xs elements each add nums.count (2)
  }
}
