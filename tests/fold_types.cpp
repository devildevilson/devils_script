#include "test_helpers.h"

// Every row of a block has to fit the block's type. A row that does not is a compile error; it must
// never reach the interpreter, which trusts the compiler in unsafe mode.

namespace {

struct npc { int64_t id; bool valid() const { return id != 0; } };
double wealth(npc n) { return double(n.id) * 10.0; }
int64_t age(npc n) { return n.id; }
bool odd(npc n) { return n.id % 2 != 0; }
npc next(npc n) { return { n.id + 1 }; }
npc none(npc) { return { 0 }; }
std::string_view title(npc) { return "title"; }
double each_npc(npc n, const std::function<double(npc)>& value) { return value(n); }

struct pair_value {
  double x, y;
  pair_value(double x, double y) : x(x), y(y) {}
  explicit pair_value(double v) : x(v), y(v) {}
};
pair_value pair_add(pair_value a, pair_value b) { return { a.x + b.x, a.y + b.y }; }
pair_value pair_mul(pair_value a, pair_value b) { return { a.x * b.x, a.y * b.y }; }
pair_value make_pair_value(double x) { return { x, 1.0 }; }
double pair_sum(pair_value v) { return v.x + v.y; }

}  // namespace

namespace devils_script {
template <> struct is_script_arithmetic_type<::pair_value> : std::true_type {};
}

namespace {

std::unique_ptr<ds::system> make_system(const bool safe) {
  ds::system::options options;
  options.safety = safe ? ds::system::safety::safe : ds::system::safety::unsafe;
  auto sys = std::make_unique<ds::system>(options);
  sys->init_basic_functions();
  sys->init_math();
  sys->register_function<&wealth>("wealth");
  sys->register_function<&age>("age");
  sys->register_function<&odd>("odd");
  sys->register_function<&next>("next");
  sys->register_function<&none>("none");
  sys->register_function<&title>("title");
  sys->register_function_iter<&each_npc>("each_npc", { "value" });
  sys->register_arithmetic_type<pair_value>("ADD", 30);
  sys->register_implicit_conversion<double, pair_value>();
  sys->register_function<&pair_add, void>("ADD");
  sys->register_function<&pair_mul, void>("MUL");
  sys->register_function<&make_pair_value, void>("make_pair");
  sys->register_function<&pair_sum, void>("pair_sum");
  return sys;
}

template <typename RT>
RT run(const bool safe, const std::string& text, const int64_t id) {
  const auto sys = make_system(safe);
  const auto script = sys->parse<RT, npc>("script", text);
  ds::context ctx;
  ctx.create_lists(&script);
  ctx.set_arg(0, npc{ id });
  script.process(&ctx);
  CHECK(ctx.stack.size() == 0);
  return ctx.get_return<RT>();
}

}  // namespace

TEST_CASE("fold types: a row of a wrong type is a compile error") {
  for (const bool safe : { true, false }) for (const std::string text : {
    "{ next{ wealth, \"text\" } }",
    "{ next{ \"text\", wealth } }",
    "{ next{ wealth, next } }",
    "{ next{ next, wealth } }",
    "{ next{ wealth, next{ condition = odd, \"text\" } } }",
    "{ next{ wealth, { condition = odd, \"text\" } } }",
    "{ next{ { condition = odd, wealth }, next } }",
    "{ next ?= { wealth, \"text\" } }",
    "sequence = { { condition = odd, next }, { condition = odd, age } }",
    "sequence = { { condition = odd, wealth }, { condition = odd, \"text\" } }",
    "each_npc = { value = next{ wealth, \"text\" } }",
    "value_or = { odd, next{ wealth, \"text\" }, 1.0 }",
    "random = { { weight = next{ wealth, \"text\" }, 1.0 }, { weight = 1, 2.0 } }",
    // Blocks that take their type from the first row.
    "{ ctx_save = { x = next{ { condition = odd, wealth }, next } }, 1.0 }",
    "{ ctx_save = { x = next{ { condition = odd, age }, wealth } }, 1.0 }",
    "{ ctx_save = { x = next{ none ?= { wealth }, \"text\" } }, 1.0 }",
    "switch = { value = next{ { condition = odd, wealth }, \"text\" }, { value = 1.0, 1.0 }, { 2.0 } }",
    "{ ctx:list:l = { add_to = next{ { condition = odd, wealth }, \"text\" } }, 1.0 }",
    "{ ctx_save = { x = switch{ value = age, { value = 1, 5.0 }, { next } } }, 1.0 }",
    // A lone bool is not a number for a parent that wants one.
    "select = { { condition = true, true }, { 1.0 } }"
  }) {
    CAPTURE(safe);
    CAPTURE(text);
    const auto sys = make_system(safe);
    CHECK_THROWS(((void)sys->parse<double, npc>("script", text)));
  }
}

TEST_CASE("fold types: the message names the row") {
  const auto sys = make_system(true);
  CHECK_THROWS_WITH(((void)sys->parse<double, npc>("script", "{ next{ wealth, title{} } }")), doctest::Contains("title"));
  CHECK_THROWS_WITH(((void)sys->parse<double, npc>("script", "{ next{ wealth, next } }")), doctest::Contains("'next' in 'ADD' returns"));
}

TEST_CASE("fold types: numbers and bools convert in any position") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    CHECK(run<double>(safe, "{ next{ age, 2.5 } }", 1) == 4.5);
    CHECK(run<double>(safe, "{ next{ true, wealth } }", 1) == 21.0);
    CHECK(run<double>(safe, "{ next{ wealth, true } }", 1) == 21.0);
    CHECK(run<double>(safe, "sequence = { { condition = true, age }, { condition = true, wealth } }", 1) == 11.0);
  }
}

TEST_CASE("fold types: a first-available block converts to the type of its first row") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    const std::string saved = "{ ctx_save = { x = next{ { condition = odd, wealth }, age } }, ctx:saved:x }";
    CHECK(run<double>(safe, saved, 1) == 2.0);
    CHECK(run<double>(safe, saved, 2) == 30.0);
    // Nothing after an unconditional row is ever read.
    CHECK(run<double>(safe, "{ ctx_save = { x = next{ wealth, \"text\" } }, ctx:saved:x }", 1) == 20.0);
  }
}

TEST_CASE("fold types: switch takes the type of its first case where any type will do") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    const std::string saved = "{ ctx_save = { x = switch{ value = age, { value = 1, 5.0 }, { 6 } } }, ctx:saved:x }";
    CHECK(run<double>(safe, saved, 1) == 5.0);
    CHECK(run<double>(safe, saved, 2) == 6.0);
    CHECK(run<double>(safe, "{ ctx:list:l = { add_to = switch{ value = age, { value = 1, 5.0 }, { 6.0 } } }, ctx:list:l = { sum = this } }", 2) == 6.0);
    CHECK(run<double>(safe, "{ ctx_save = { x = switch{ value = age, { value = 1, next }, { this } } }, ctx:saved:x.wealth }", 1) == 20.0);
  }
}

TEST_CASE("fold types: a skipped scope stands in with the type of its body") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    CHECK(run<double>(safe, "{ ({ none ?= { true } } + age), 1 }", 3) == 4.0);
    CHECK(run<double>(safe, "{ ({ next ?= { true } } + age), 1 }", 3) == 5.0);
  }
}

TEST_CASE("fold types: a skipped term is not converted") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    CHECK(run<double>(safe, "ADD = { { condition = odd, true }, 7 }", 1) == 8.0);
    CHECK(run<double>(safe, "ADD = { { condition = odd, true }, 7 }", 2) == 7.0);
    CHECK(run<double>(safe, "{ next{ { condition = odd, true }, 7 } }", 1) == 7.0);
    CHECK(run<double>(safe, "{ next{ { condition = odd, true }, 7 } }", 2) == 8.0);
    CHECK(run<pair_value>(safe, "{ make_pair(1.0), { condition = odd, 2.0 } }", 1).x == 3.0);
    CHECK(run<pair_value>(safe, "{ make_pair(1.0), { condition = odd, 2.0 } }", 2).x == 1.0);
  }
}

TEST_CASE("fold types: a missing object leaves its term out of a custom fold") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    CHECK(run<pair_value>(safe, "{ make_pair(1.0), none ?= { make_pair(2.0) } }", 1).x == 1.0);
    CHECK(run<pair_value>(safe, "{ none ?= { make_pair(2.0), 1.0 }, make_pair(1.0) }", 1).x == 1.0);
    CHECK(run<pair_value>(safe, "{ make_pair(1.0), next ?= { make_pair(2.0) } }", 1).x == 3.0);
    CHECK(run<pair_value>(safe, "{ make_pair(1.0), next{ none ?= { make_pair(2.0) }, 1.0 } }", 1).x == 2.0);
  }
}

TEST_CASE("fold types: a list takes an argument whose type the script never tells") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    const auto sys = make_system(safe);
    const auto script = sys->parse<double, void>("script", "{ ctx:list:l = { add_to = ctx:arg:x, add_to = ctx:arg:x, count = true } }");
    ds::context ctx;
    ctx.create_lists(&script);
    ctx.set_arg(0, 3.0);
    script.process(&ctx);
    CHECK(ctx.get_return<double>() == 2.0);
  }
}

TEST_CASE("fold types: execute does not write a converted value back") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    const auto sys = make_system(safe);
    const auto sub = sys->parse<double, void>("sub", "ctx:arg:a * 2.0");
    sys->set_script_resolver([&](std::string_view) -> const ds::script_container* { return &sub; });
    CHECK_THROWS_WITH(((void)sys->parse<double, void>("caller", "{ ctx_save = { i = 3 }, execute{ sub, a = ctx:saved:i }, ctx:saved:i }")),
                      doctest::Contains("must match type"));
    const auto caller = sys->parse<double, void>("caller", "{ ctx_save = { i = 3 }, execute{ sub, a = ctx:saved:i + 0 }, ctx:saved:i }");
    ds::context ctx;
    caller.process(&ctx);
    CHECK(ctx.get_return<double>() == 9.0);
  }
}

TEST_CASE("fold types: a custom arithmetic type keeps its reducer inside a scope") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    const auto sum = [&](const std::string& text, const int64_t id = 1) {
      CAPTURE(text);
      const auto v = run<pair_value>(safe, text, id);
      return v.x * 100.0 + v.y;
    };
    CHECK(sum("next{ make_pair(1.0), make_pair(2.0) }") == 302.0);
    CHECK(sum("{ make_pair(1.0), next{ make_pair(3.0), 2.0 } }") == 604.0);
    CHECK(sum("{ make_pair(1.0), { condition = odd, make_pair(3.0), make_pair(4.0) } }", 1) == 803.0);
    CHECK(sum("{ make_pair(1.0), { condition = odd, make_pair(3.0), make_pair(4.0) } }", 2) == 101.0);
    CHECK(sum("{ make_pair(1.0), next{ { condition = odd, make_pair(3.0) }, 2.0 } }", 1) == 303.0);
    CHECK(sum("MUL = { make_pair(2.0), next{ make_pair(1.0), make_pair(2.0) } }") == 602.0);
    CHECK(run<double>(safe, "{ pair_sum(next{ make_pair(1.0), make_pair(2.0) }) }", 1) == 5.0);
  }
}

TEST_CASE("fold types: a description in front of the rows of a scope does not hide them") {
  for (const bool safe : { true, false }) {
    CAPTURE(safe);
    CHECK(run<double>(safe, "{ 2.0, next{ custom_description = note, 3.0, 1.0 } }", 1) == 6.0);
    CHECK(run<double>(safe, "{ 2.0, next{ 3.0, 1.0, custom_description = note } }", 1) == 6.0);
    CHECK(run<double>(safe, "{ 2.0, next{ custom_description = note, wealth } }", 1) == 22.0);
  }
}
