#include "test_helpers.h"

// describe() over whole scripts: what the skipped branches, iterator bodies, random branches and called
// scripts show, and that looking at them changes nothing.

namespace {

using desc = ds::container;
using applies = desc::description_applies;
using reason = desc::description_reason;
using state = desc::description_value_state;

struct person { int64_t id; bool valid() const { return id != 0; } };

int performed = 0;

double gold(person p) { return double(p.id) * 10.0; }
bool rich(person p) { return p.id > 1; }
person liege(person p) { return { p.id + 1 }; }
person nobody(person) { return { 0 }; }
double opinion(person a, person b) { return double(a.id * 100 + b.id); }
double broken(person) { throw std::runtime_error("broken value"); }
void pay(person, double) { performed += 1; }
double each(person p, const std::function<bool(person)>& filter, const std::function<double(person)>& value) {
  double sum = 0.0;
  for (int64_t i = 1; i <= 3; ++i) if (const person child{ p.id + i }; !filter || filter(child)) sum += value(child);
  return sum;
}
void every(person p, const std::function<void(person)>& effect) { performed += 1; effect(p); }

struct row {
  std::string name;
  size_t level;
  state st;
  ds::any_stack value, result;
  bool scoped;
  applies ap;
  reason why;
  std::optional<ds::script_float_t> chance;
  size_t iteration;
  std::string error;
  const desc* script;
  double returned;   // by process() on the same script, for the root

  double number() const {
    if (result.is<double>()) return result.get<double>();
    if (result.is<ds::script_int_t>()) return double(result.get<ds::script_int_t>());
    if (result.is<bool>()) return result.get<bool>() ? 1.0 : 0.0;
    return -12345.0;
  }
  bool empty() const { return value.type().empty() && result.type().empty(); }
};

struct fixture {
  ds::system sys;
  std::map<std::string, ds::container, std::less<>> subs;
  uint64_t prng = 0;

  explicit fixture(const bool safe = true, const bool optimize = true) : sys(options(safe, optimize)) {
    sys.init_basic_functions();
    sys.init_math();
    sys.register_function<&gold>("gold");
    sys.register_function<&rich>("rich");
    sys.register_function<&liege>("liege");
    sys.register_function<&nobody>("nobody");
    sys.register_function<&opinion>("opinion");
    sys.register_function<&broken>("broken");
    sys.register_function<&pay>("pay");
    sys.register_function_iter<&each>("each", { "filter", "value" });
    sys.register_function_iter<&every>("every", { "effect" });
    sys.set_script_resolver([this](const std::string_view name) -> const ds::script_container* {
      const auto it = subs.find(name);
      return it == subs.end() ? nullptr : &it->second;
    });
  }

  static ds::system::options options(const bool safe, const bool optimize) {
    ds::system::options o;
    o.safety = safe ? ds::system::safety::safe : ds::system::safety::unsafe;
    o.optimize = optimize;
    return o;
  }

  desc::describe_options opened() const {
    desc::describe_options o;
    o.find_container = [this](const ds::script_container& callee) -> const ds::container* {
      for (const auto& [name, script] : subs) if (&script == &callee) return &script;
      return nullptr;
    };
    return o;
  }

  template <typename RT>
  std::vector<row> describe(const std::string_view text, const desc::describe_options& options = {}) {
    CAPTURE(text);
    const auto script = sys.parse<RT, person>("script", std::string(text));
    ds::context ctx;
    ctx.create_lists(&script);
    ctx.set_arg(0, person{ 1 });
    ctx.prng_state = prng;
    performed = 0;
    std::vector<row> rows;
    script.describe(&ctx, options, [&](const desc::description_entry& e) {
      rows.push_back({ std::string(e.name), e.nest_level, e.state, e.value, e.result, !e.scope.type().empty(), e.applies, e.reason, e.chance, e.iteration, std::string(e.error), e.script, 0.0 });
    });
    CHECK(performed == 0);
    CHECK(ctx.prng_state == prng);
    CHECK_FALSE(ctx.describing);
    CHECK(ctx.describer == nullptr);
    for (const auto& list : ctx.lists) CHECK(list.empty());
    if constexpr (!std::is_void_v<RT>) {
      try {
        script.process(&ctx);
        rows.front().returned = double(ctx.get_return<RT>());
      } catch (const std::exception&) {}
    }
    return rows;
  }
};

const row& at(const std::vector<row>& rows, const std::string_view name, size_t nth = 0) {
  for (const auto& r : rows) if (r.name == name && nth-- == 0) return r;
  FAIL("no node named ", std::string(name));
  return rows.front();
}

size_t count(const std::vector<row>& rows, const std::string_view name) {
  return size_t(std::count_if(rows.begin(), rows.end(), [&](const row& r) { return r.name == name; }));
}

}  // namespace

TEST_CASE("describe: the root value is what the script returns") {
  for (const bool safe : { true, false }) for (const bool optimize : { true, false }) {
    fixture f(safe, optimize);
    for (const auto text : {
      "{ gold * 2.0, liege = { condition = rich, gold } }",
      "select = { { condition = rich, gold }, { gold * 3.0 } }",
      "switch = { value = gold, { value = 10.0, 1.0 }, { value = 20.0, 2.0 }, { 3.0 } }",
      "sequence = { { condition = true, 5.0 }, { condition = rich, 6.0 }, { condition = true, 7.0 } }",
      "{ gold, nobody ?= { gold }, liege ?= { gold } }",
      "value_or = { rich, gold, liege.gold }",
      "{ each = { filter = rich, value = { gold, 1.0 } }, 2 + 3 * 4 }",
      "{ ctx_save = { a = gold * 2.0, who = liege }, ctx:saved:a, ctx:saved:who.gold }",
      "{ ctx:list:l = { add_to = gold, add_to = 5.0 }, ctx:list:l = { filter = this > 6.0, sum = this }, ctx:list:l = { max = this, default = 1.0 } }",
      "{ ctx:list:l = { add_to = gold, filter = this > 50.0, min = this, default = gold + 1 } }"
    }) {
      CAPTURE(text);
      const auto rows = f.describe<double>(text);
      REQUIRE_FALSE(rows.empty());
      CHECK(rows.front().number() == rows.front().returned);
      for (const auto& r : rows) CHECK(r.error.empty());
    }
  }
}

TEST_CASE("describe: skipped branches have values") {
  fixture f;
  SUBCASE("logic stops at the first false") {
    const auto rows = f.describe<bool>("{ rich, gold > 5, liege = { gold > 15 } }");
    CHECK(rows.front().number() == 0.0);
    CHECK(at(rows, "rich").ap == applies::yes);
    CHECK(at(rows, ">").ap == applies::no);
    CHECK(at(rows, ">").number() == 1.0);
    CHECK(at(rows, "gold", 1).number() == 20.0);
  }
  SUBCASE("select") {
    const auto rows = f.describe<double>("select = { { condition = rich, gold + 1 }, { gold * 3.0 } }");
    CHECK(at(rows, "+").ap == applies::no);
    CHECK(at(rows, "+").number() == 11.0);
    CHECK(at(rows, "*").ap == applies::yes);
  }
  SUBCASE("a false condition: saved values are seen inside the block and nowhere else") {
    const auto rows = f.describe<void>("{ ctx_save = { x = 1.0 }, { condition = rich, ctx_save = { x = 5.0 }, pay = ctx:saved:x }, pay = ctx:saved:x }");
    CHECK(at(rows, "saved", 0).ap == applies::no);
    CHECK(at(rows, "saved", 0).number() == 5.0);
    CHECK(at(rows, "saved", 1).ap == applies::yes);
    CHECK(at(rows, "saved", 1).number() == 1.0);
  }
  SUBCASE("a missing object") {
    const auto rows = f.describe<double>("{ gold, nobody ?= { gold, 5.0 } }");
    CHECK(at(rows, "gold", 1).why == reason::invalid_scope);
    CHECK(at(rows, "gold", 1).error.empty());
    CHECK(at(rows, "5.0").number() == 5.0);
    CHECK(rows.front().number() == 10.0);
  }
  SUBCASE("a skipped call with a missing object is not made") {
    const auto rows = f.describe<void>("{ condition = rich, pay = opinion(nobody) }");
    CHECK(at(rows, "opinion").why == reason::failed);
    CHECK_FALSE(at(rows, "opinion").error.empty());
  }
}

TEST_CASE("describe: a node that opens a scope shows the object and the result") {
  fixture f;
  const auto rows = f.describe<double>("{ liege = { gold }, 1.0 }");
  const auto& scope = at(rows, "liege");
  REQUIRE(scope.value.is<person>());
  CHECK(scope.value.get<person>().id == 2);
  CHECK(scope.number() == 20.0);
}

TEST_CASE("describe: ctx_save shows the saved values") {
  fixture f;
  const auto rows = f.describe<double>("{ ctx_save = { a = gold * 2.0, who = liege }, ctx:saved:a }");
  CHECK(at(rows, "a").number() == 20.0);
  REQUIRE(at(rows, "who").value.is<person>());
  CHECK(at(rows, "who").value.get<person>().id == 2);
}

TEST_CASE("describe: a failure does not hide the rest") {
  fixture f;
  const auto rows = f.describe<double>("{ gold, 2.0 * broken, liege = { gold } }");
  CHECK(at(rows, "gold", 0).ap == applies::yes);
  CHECK(at(rows, "broken").why == reason::failed);
  CHECK(at(rows, "broken").error == "broken value");
  CHECK(at(rows, "*").why == reason::depends);
  CHECK(at(rows, "*").error == "broken value");
  CHECK(rows.front().why == reason::depends);
  CHECK(at(rows, "gold", 1).ap == applies::no);   // the script has thrown before it
  CHECK(at(rows, "gold", 1).number() == 20.0);

  // Nothing reads the list, but the script does not get to the end.
  const auto unread = f.describe<double>("{ ctx:list:l = { add_to = broken }, gold }");
  CHECK(at(unread, "broken").why == reason::failed);
  CHECK(at(unread, "gold").ap == applies::no);
  CHECK(unread.front().why == reason::depends);
  CHECK(unread.front().error == "broken value");
}

TEST_CASE("describe: iterators") {
  fixture f;
  SUBCASE("the value of the iterator and one description of its body") {
    const auto rows = f.describe<double>("each = { filter = rich, value = { gold, 1.0, ADD = { 2.0, 3.0 } } }");
    CHECK(at(rows, "each").number() == 108.0);
    CHECK(count(rows, "value") == 1);
    CHECK(at(rows, "gold").st == state::placeholder);
    CHECK(at(rows, "gold").why == reason::per_element);
    CHECK(at(rows, "1.0").number() == 1.0);
    CHECK(at(rows, "ADD", 1).number() == 5.0);
  }
  SUBCASE("iterations are for debugging") {
    desc::describe_options options;
    options.iterations = 2;
    const auto rows = f.describe<double>("each = { value = gold }", options);
    REQUIRE(count(rows, "value") == 3);
    CHECK(at(rows, "value", 0).iteration == desc::no_iteration);
    CHECK(at(rows, "value", 1).iteration == 0);
    CHECK(at(rows, "value", 1).number() == 20.0);
    CHECK(at(rows, "value", 2).iteration == 1);
    CHECK(at(rows, "value", 2).number() == 30.0);
    CHECK(at(rows, "each").number() == 90.0);
  }
  SUBCASE("numbers inside effect iterators") {
    const auto rows = f.describe<void>("{ ctx_save = { bonus = gold }, every = { effect = { pay = ctx:saved:bonus * 2.0, pay = 50 + 5, pay = gold, liege = { pay = 7 } } } }");
    CHECK(at(rows, "every").why == reason::effect);
    CHECK(at(rows, "*").number() == 20.0);
    CHECK(at(rows, "+").number() == 55.0);
    CHECK(at(rows, "gold", 1).why == reason::per_element);
    CHECK(at(rows, "7").number() == 7.0);
  }
  SUBCASE("a value the body itself changes differs between elements") {
    const auto rows = f.describe<void>("{ ctx_save = { sum = 1.0 }, every = { effect = { pay = ctx:saved:sum, ctx_save = { sum = ctx:saved:sum + 1.0 } } }, pay = ctx:saved:sum }");
    CHECK(at(rows, "saved", 0).empty());
    CHECK(at(rows, "saved", 2).empty());
  }
  SUBCASE("list operations have nodes of their own") {
    const auto rows = f.describe<double>("{ ctx:list:l = { add_to = gold, add_to = 5.0 }, ctx:list:l = { filter = this > 6.0, sum = this }, ctx:list:l = { max = this, default = gold + 1 } }");
    CHECK(count(rows, "add_to") == 2);
    CHECK(count(rows, "filter") == 1);
    CHECK(at(rows, "sum").number() == 10.0);
    CHECK(at(rows, "max").number() == 10.0);
    CHECK(at(rows, "this").why == reason::per_element);
    CHECK(at(rows, "default").ap == applies::no);
    CHECK(at(rows, "default").number() == 11.0);
  }
}

TEST_CASE("describe: random") {
  fixture f;
  const auto text = "{ random = { { weight = 1, gold }, { weight = 3, liege.gold } }, 1.0 }";
  const auto branches = [](const std::vector<row>& rows) {
    std::vector<row> out;
    for (const auto& r : rows) if (r.chance) out.push_back(r);
    return out;
  };
  SUBCASE("the outcome is hidden") {
    for (f.prng = 1; f.prng < 20; ++f.prng) {
      const auto rows = f.describe<double>(text);
      const auto found = branches(rows);
      REQUIRE(found.size() == 2);
      CHECK(*found[0].chance == doctest::Approx(0.25));
      CHECK(*found[1].chance == doctest::Approx(0.75));
      CHECK(found[0].number() == 10.0);
      CHECK(found[1].number() == 20.0);
      for (const auto& branch : found) CHECK(branch.ap == applies::unknown);
      CHECK(rows.front().why == reason::random);
      CHECK(rows.front().empty());
    }
  }
  SUBCASE("revealed on request") {
    desc::describe_options options;
    options.reveal_random = true;
    for (f.prng = 1; f.prng < 20; ++f.prng) {
      const auto rows = f.describe<double>(text, options);
      CHECK(rows.front().number() == rows.front().returned);
      const auto found = branches(rows);
      REQUIRE(found.size() == 2);
      CHECK((found[0].ap == applies::yes) != (found[1].ap == applies::yes));
    }
  }
  SUBCASE("a revealed roll in a list body is the one the script makes") {
    desc::describe_options options;
    options.reveal_random = true;
    const auto rows = f.describe<double>("{ ctx:list:l = { add_to = chance }, ctx:list:l = { first = true, default = 0.0 } }", options);
    CHECK(at(rows, "chance").number() == rows.front().returned);
    CHECK(at(f.describe<double>("each = { value = chance }", options), "chance").why == reason::per_element);
  }
  SUBCASE("a roll inside an iterator hides its value too") {
    const auto rows = f.describe<double>("each = { value = chance }");
    CHECK(at(rows, "each").why == reason::random);
  }
}

TEST_CASE("describe: execute") {
  fixture f;
  f.subs["bonus"] = f.sys.parse<double, person>("bonus", "{ gold * ctx:arg:k, 1.0 }");
  f.subs["give"] = f.sys.parse<void, person>("give", "{ pay = ctx:arg:amount * 2.0, liege = { condition = rich, pay = 3.0 } }");
  f.subs["lucky"] = f.sys.parse<double, person>("lucky", "chance");

  SUBCASE("the value without the script's tree") {
    const auto rows = f.describe<double>("{ execute{ bonus, k = 2.0 }, 1.0 }");
    CHECK(at(rows, "execute").number() == 21.0);
    CHECK(rows.front().number() == 22.0);
    CHECK(count(rows, "gold") == 0);
  }
  SUBCASE("the tree of the script, on request") {
    const auto rows = f.describe<double>("{ execute{ bonus, k = 2.0 }, 1.0 }", f.opened());
    CHECK(at(rows, "execute").number() == 21.0);
    CHECK(at(rows, "gold").script == &f.subs["bonus"]);
    CHECK(at(rows, "gold").level > at(rows, "execute").level);
    CHECK(at(rows, "arg").number() == 2.0);
  }
  SUBCASE("effects of the script are described and not performed") {
    const auto rows = f.describe<void>("every = { effect = { execute = { give, amount = 4.0 } } }", f.opened());
    CHECK(at(rows, "*").number() == 8.0);
    CHECK(at(rows, "3.0").number() == 3.0);
  }
  SUBCASE("recursion") {
    f.subs["fact"] = f.sys.parse<double, void>("fact", "ctx:arg:n * 1.0");
    f.subs["fact"] = f.sys.parse<double, void>("fact", "select{ { condition = ctx:arg:n <= 1.0, 1.0 }, { ctx:arg:n * execute{ fact, n = ctx:arg:n - 1.0 } } }");
    const auto rows = f.describe<double>("execute{ fact, n = 4.0 }", f.opened());
    CHECK(rows.front().number() == 24.0);
    CHECK(count(rows, "execute") == 2);
  }
  SUBCASE("a roll in the script is hidden as well") {
    CHECK(at(f.describe<double>("{ execute{ lucky }, 1.0 }"), "execute").why == reason::random);
    CHECK(at(f.describe<double>("{ execute{ lucky }, 1.0 }", f.opened()), "execute").why == reason::random);
  }
}

TEST_CASE("describe: make_table has one row per node") {
  fixture f;
  const auto script = f.sys.parse<double, person>("script", "select = { { condition = rich, gold + 1 }, { gold * 3.0 } }");
  ds::context ctx;
  ctx.set_arg(0, person{ 1 });
  std::vector<std::tuple<ds::any_stack, ds::any_stack>> table;
  script.make_table(&ctx, table);
  REQUIRE(table.size() == script.block_descs.size());
  for (size_t i = 0; i < table.size(); ++i) {
    const auto name = script.get_string(script.block_descs[i].name);
    if (name == "+") CHECK(std::get<0>(table[i]).type().empty());
    if (name == "*") CHECK(std::get<0>(table[i]).get<double>() == 30.0);
  }
}
