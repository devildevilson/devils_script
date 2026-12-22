// Overload resolution: how much it compiles, and that a remembered decision is only reused where it holds.
// Work is counted in calls to a function's init rather than in time.
#include "test_helpers.h"

namespace {
double overload_dd(double a, double b) { return a + b; }
int64_t overload_id(int64_t a, double b) { return a + int64_t(b); }
double kind_of_double(double) { return 100.0; }
double kind_of_int(int64_t) { return 200.0; }

// A parameterless `probe` that counts how often it is compiled.
void register_probe(ds::system& sys, size_t& compiled) {
  using data = ds::system::command_data;
  sys.register_function(data{
    .name = "probe",
    .expected_scope = ds::scope_type_name<void>(),
    .return_type = ds::utils::type_name<double>(),
    .argument_types = {},
    .function_signature = "double()",
    .priority = 0,
    .arg_count = 0,
    .assoc = data::associativity::left,
    .type = data::ftype::function_t,
    .init = [&compiled](ds::system::emitter& e, const ds::system::command_block& call) {
      compiled += 1;
      e.emit(ds::basicf::pushvalue, std::bit_cast<int64_t>(2.5));
      return call.size();
    }
  });
}

size_t probes_compiled(const std::string& text) {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  size_t compiled = 0;
  register_probe(sys, compiled);
  (void)sys.parse<double, void>("script", text);
  return compiled;
}

std::string nested_select(const size_t depth) {
  std::string text = "probe";
  for (size_t i = 0; i < depth; ++i) text = "select{ { condition = " + text + " > 2, 1.5 }, { 1.0 } }";
  return text;
}
}

TEST_CASE("Overload resolution cost") {
  SUBCASE("nesting does not multiply the work") {
    // Every level tries `>` for integers and for doubles, so it used to be 2^depth.
    const size_t shallow = probes_compiled(nested_select(5));
    const size_t deep = probes_compiled(nested_select(20));
    CHECK(shallow > 0);
    CHECK(deep <= shallow * 8);
  }

  SUBCASE("rows are compiled a constant number of times") {
    const auto rows = [](const size_t count) {
      std::string text = "{\n";
      for (size_t i = 0; i < count; ++i) text += "probe * 2.0\n";
      return text + "}";
    };
    CHECK(probes_compiled(rows(400)) == 10 * probes_compiled(rows(40)));
  }
}

TEST_CASE("Remembered overload decisions") {
  using safety = enum ds::system::safety;
  for (const auto mode : { safety::safe, safety::unsafe }) {
    ds::system::options opts;
    opts.safety = mode;
    ds::system sys(opts);
    sys.init_basic_functions();
    sys.init_math();
    sys.register_function<&overload_id>("pick");
    sys.register_function<&overload_dd>("pick");
    sys.register_function<&kind_of_double>("kind");
    sys.register_function<&kind_of_int>("kind");

    SUBCASE("the choice follows the type an argument got from the enclosing overload") {
      // `ctx:arg:n` takes its type from its first use: an integer under pick(int, double), which is
      // tried first, and a double under pick(double, double), which wins. Reusing the inner choice of
      // `kind` from the first trial would reject the winner.
      const auto cont = sys.parse<double, void>("script", "pick(ctx:arg:n, kind(ctx:arg:n))");
      REQUIRE(cont.args.size() == 1);
      CHECK(cont.args[0].type == ds::utils::type_name<double>());
      ds::context ctx;
      ctx.set_arg(0, 3.5);
      cont.process(&ctx);
      CHECK(ctx.get_return<double>() == 103.5);
    }

    SUBCASE("a rejected candidate leaves nothing behind") {
      const auto cont = sys.parse<double, void>("script", "{ pick({ ctx_save{ v = 1.5 }, 2.5 }, 1.0), ctx:saved:v }");
      CHECK(cont.saved.size() == 1);
      CHECK(cont.locs.size() == cont.cmds.size());
      ds::context ctx;
      cont.process(&ctx);
      CHECK(ctx.get_return<double>() == 5.0);
    }

    SUBCASE("a remembered failure repeats its message") {
      const std::string text = "pick(pick(\"a\", 1.0) + 1.0, 2.0)";
      std::string first, second;
      try { (void)sys.parse<double, void>("script", text); } catch (const std::exception& e) { first = e.what(); }
      try { (void)sys.parse<double, void>("script", "pick(\"a\", 1.0)"); } catch (const std::exception& e) { second = e.what(); }
      CHECK(first.find("'pick'") != std::string::npos);
      CHECK(first.substr(first.find(": ")) == second.substr(second.find(": ")));
    }
  }
}
