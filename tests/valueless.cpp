// Expressions that produce no value in places that expect one, and values whose type is only known at run time.
#include <doctest/doctest.h>
#include "devils_script/system.h"

#include <limits>
#include <string>
#include <string_view>

namespace ds = devils_script;

namespace {

struct unit { int64_t id; bool valid() const { return id != 0; } };
struct city { int64_t id; bool valid() const { return id != 0; } };
double unit_score(unit u) { return double(u.id); }
double city_score(city c) { return double(c.id * 100); }
double constant() { return 2.5; }
bool yes() { return true; }
bool no() { return false; }
std::string_view word() { return "word"; }
std::string_view other_word() { return "other"; }
double signed_value(double a, bool positive) { return positive ? a : -a; }
double weigh(double a, std::string_view s) { return a + double(s.size()); }
bool both(bool a, bool b) { return a && b; }

struct config { bool safe; bool optimize; };
constexpr config configs[] = { { true, true }, { true, false }, { false, true }, { false, false } };

ds::system make(const config cfg) {
  ds::system sys;
  if (!cfg.safe) sys.toggle_safety();
  if (!cfg.optimize) sys.toggle_optimizations();
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&unit_score>("unit_score");
  sys.register_function<&city_score>("city_score");
  sys.register_function<&constant>("constant");
  sys.register_function<&yes>("yes");
  sys.register_function<&no>("no");
  sys.register_function<&word>("word");
  sys.register_function<&other_word>("other_word");
  sys.register_function<&signed_value>("signed_value", { "a", "positive" });
  sys.register_function<&weigh>("weigh", { "a", "s" });
  sys.register_function<&both>("both", { "a", "b" });
  return sys;
}

template <typename T>
T run(const ds::container& script, ds::context& ctx) {
  script.process(&ctx);
  CHECK(ctx.stack.size() == 0);
  return ctx.get_return<T>();
}

}

TEST_CASE("a skipped effect in a string block continues with the next child") {
  for (const auto& cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    const auto sys = make(cfg);
    for (const auto& [source, expected] : {
      std::pair{"{ ctx_save = { condition = no, a = 1.0 }, word }", "word"},
      std::pair{"{ ctx_save = { condition = yes, a = 1.0 }, word }", "word"},
      std::pair{"{ { condition = no, other_word }, ctx_save = { condition = no, a = 1.0 }, word }", "word"},
      std::pair{"{ ctx_save = { condition = no, a = 1.0 }, { condition = no, other_word } }", ""},
    }) {
      CAPTURE(source);
      const auto script = sys.parse<std::string_view, void>("s", source);
      // A branch to the first command would restart the script.
      for (const auto& cmd : script.cmds) {
        if (ds::find_basicf_by_fp(cmd.fp) == ds::basicf::condjump) REQUIRE(cmd.arg != 0);
      }
      ds::context ctx;
      CHECK(run<std::string_view>(script, ctx) == expected);
    }
  }
}

TEST_CASE("a named argument must produce a value") {
  for (const auto& cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    const auto sys = make(cfg);
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "signed_value{ a = 1.0, positive = { trace(\"x\") } }")),
                      doctest::Contains("Argument 'positive' of function 'signed_value' produces no value"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "weigh{ a = 1.0, s = { trace(\"x\") } }")),
                      doctest::Contains("Argument 's' of function 'weigh' produces no value"));
    CHECK_THROWS_WITH(((void)sys.parse<bool, void>("s", "both{ a = { trace(\"x\") }, b = yes }")),
                      doctest::Contains("Argument 'a' of function 'both' produces no value"));
    CHECK_THROWS_WITH(((void)sys.parse<bool, void>("s", "both{ a = yes, b = { trace(\"x\") } }")),
                      doctest::Contains("Argument 'b' of function 'both' produces no value"));
    // An effect next to the value is still allowed.
    const auto script = sys.parse<double, void>("s", "signed_value{ a = 1.0, positive = { trace(\"x\"), no } }");
    ds::context ctx;
    CHECK(run<double>(script, ctx) == -1.0);
  }
}

TEST_CASE("ctx_save and ctx_set reject an expression without a value") {
  for (const auto& cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    const auto sys = make(cfg);
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "{ 1.0, ctx_save = { a = trace(\"x\") }, 2.0 }")),
                      doctest::Contains("Saved value 'a' has no value"));
    CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "{ 1.0, ctx_set = { a = trace(\"x\") }, 2.0 }")),
                      doctest::Contains("Argument 'a' has no value"));
    CHECK_THROWS_WITH(((void)sys.parse<double, unit>("s", "{ ctx_save = { a = { ctx_save = { b = 1.0 } } }, 3.0 }")),
                      doctest::Contains("Saved value 'a' has no value"));
  }
}

TEST_CASE("untyped arguments take their type from their own block") {
  for (const auto& cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    const auto sys = make(cfg);

    SUBCASE("two scope types in one script") {
      const auto script = sys.parse<double, void>("s", "{ ctx:arg:u = { unit_score }, ctx:arg:c = { city_score } }");
      CHECK(script.args[script.find_arg("u")].type == ds::utils::type_name<unit>());
      CHECK(script.args[script.find_arg("c")].type == ds::utils::type_name<city>());
      ds::context ctx;
      ctx.set_arg(script.find_arg("u"), unit{ 1 });
      ctx.set_arg(script.find_arg("c"), city{ 2 });
      CHECK(run<double>(script, ctx) == 201.0);
    }

    SUBCASE("a block that ignores its scope leaves the argument untyped") {
      const auto script = sys.parse<double, void>("s", "{ ctx:arg:u = { unit_score }, ctx:arg:c = { constant } }");
      ds::context ctx;
      ctx.set_arg(script.find_arg("u"), unit{ 1 });
      ctx.set_arg(script.find_arg("c"), city{ 2 });
      CHECK(run<double>(script, ctx) == 3.5);
    }

    SUBCASE("one argument inside another") {
      const auto script = sys.parse<double, void>("s", "ctx:arg:u = { ctx:arg:c = { city_score }, unit_score }");
      ds::context ctx;
      ctx.set_arg(script.find_arg("u"), unit{ 1 });
      ctx.set_arg(script.find_arg("c"), city{ 2 });
      CHECK(run<double>(script, ctx) == 201.0);
    }

    SUBCASE("saved copies of untyped arguments") {
      const auto script = sys.parse<double, void>("s", R"({
        ctx_save = { a = ctx:arg:u, b = ctx:arg:c }
        ctx:saved:a = { unit_score }
        ctx:saved:b = { city_score }
      })");
      ds::context ctx;
      ctx.set_arg(script.find_arg("u"), unit{ 1 });
      ctx.set_arg(script.find_arg("c"), city{ 2 });
      CHECK(run<double>(script, ctx) == 201.0);
    }

    SUBCASE("two scope types in one block are still an error") {
      CHECK_THROWS_WITH(((void)sys.parse<double, void>("s", "ctx:arg:u = { unit_score, city_score }")),
                        doctest::Contains("different scopes"));
    }
  }
}

TEST_CASE("equality of untyped values compares contents") {
  // Separate buffers, so equal strings have different addresses.
  const std::string first = "abcdef", second = "abcdef", third = "abcxyz";
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  for (const auto& cfg : configs) {
    CAPTURE(cfg.safe);
    CAPTURE(cfg.optimize);
    const auto sys = make(cfg);
    const auto equal = sys.parse<bool, void>("eq", "ctx:arg:x == ctx:arg:y");
    const auto not_equal = sys.parse<bool, void>("ne", "ctx:arg:x != ctx:arg:y");
    const auto switched = sys.parse<bool, void>("sw", "switch = { value = ctx:arg:x, { value = ctx:arg:y, true }, { false } }");
    const auto check = [&](const auto x, const auto y, const bool expected) {
      for (const auto* script : { &equal, &not_equal, &switched }) {
        ds::context ctx;
        ctx.set_arg(script->find_arg("x"), x);
        ctx.set_arg(script->find_arg("y"), y);
        CHECK(run<bool>(*script, ctx) == (script == &not_equal ? !expected : expected));
      }
    };
    check(std::string_view(first), std::string_view(second), true);
    check(std::string_view(first), std::string_view(third), false);
    check(0.1 + 0.2, 0.3, true);
    check(0.0, -0.0, true);
    check(nan, nan, false);
    check(int64_t(7), int64_t(7), true);
    check(unit{ 7 }, unit{ 7 }, true);
    check(unit{ 7 }, city{ 7 }, false);
  }
}
