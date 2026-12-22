#include <doctest/doctest.h>
#include "devils_script/system.h"
#include <limits>
#include <cmath>
namespace ds = devils_script;
namespace {
int effects = 0;
void bump() { ++effects; }
int64_t integer() { return 9007199254740993LL; }
int fold_calls = 0;
double counting_add(const double a, const double b) { ++fold_calls; return a + b + 100; }
double dbl(const double x) { return x; }
bool truth(bool x) { return x; }
std::string_view text_id(std::string_view x) { return x; }
double choose_bool(bool) { return 1; }
double choose_double(double) { return 2; }
int64_t warned_double(double) { return 3; }
int64_t exact_integer(int64_t) { return 10; }
struct nontrivial_copy {
  int x;
  nontrivial_copy(const nontrivial_copy& rhs) : x(rhs.x) {}
};
struct no_default {
  int64_t x;
  no_default() = delete;
  explicit no_default(int64_t x) : x(x) {}
};
static_assert(!ds::valid_stack_type<nontrivial_copy>);
static_assert(ds::valid_stack_type<no_default>);
static_assert(!std::is_nothrow_default_constructible_v<ds::context>);
}

TEST_CASE("audit: byte storage round trips without a default constructor") {
  ds::context::stack_t stack(4);
  stack.push(no_default{123});
  stack.push(1.25);
  stack.erase(1);
  CHECK(stack.safe_get<no_default>().x == 123);
  ds::any_stack copy(stack.get_view());
  CHECK(copy.get<no_default>().x == 123);
  ds::stack_element el;
  el.set(no_default{456});
  CHECK(el.rawget<no_default>().x == 456);
  el.set(true);
  for (size_t i = sizeof(bool); i < sizeof(el.mem); ++i) CHECK(el.mem[i] == 0);
  CHECK(ds::element_view{} == ds::element_view{});
  CHECK_FALSE(ds::element_view{}.valid());
  CHECK(copy.view().rawget<ds::element_view>().type() == copy.type());
}

TEST_CASE("audit: conversion cost and generated path agree") {
  for (const auto safety : {ds::system::safety::safe, ds::system::safety::unsafe}) {
    ds::system sys;
    sys.init_basic_functions();
    if (sys.safety() != (safety == ds::system::safety::safe)) sys.toggle_safety();
    sys.register_implicit_conversion<int64_t, double>(1);
    sys.register_implicit_conversion<int64_t, bool>(10);
    sys.register_implicit_conversion<double, bool>(1);
    const auto i = ds::utils::type_name<int64_t>();
    const auto d = ds::utils::type_name<double>();
    const auto b = ds::utils::type_name<bool>();
    CHECK(sys.implicit_conversion_cost(i, b) == 2);
    sys.register_function<&integer>("integer");
    sys.register_function<&truth>("truth");
    ds::context ctx;
    auto script = sys.parse<bool, void>("conversion", "truth = integer");
    CHECK(std::count_if(script.cmds.begin(), script.cmds.end(), [](const auto& c) {
      return c.fp == &ds::convert<int64_t, double> || c.fp == &ds::convert_unsafe<int64_t, double>;
    }) == 1);
    script.process(&ctx);
    CHECK(ctx.get_return<bool>());
    sys.register_function<&choose_bool>("choose");
    sys.register_function<&choose_double>("choose");
    const auto chosen = sys.parse<double, void>("overload", "choose = integer");
    ctx.clear();
    chosen.process(&ctx);
    CHECK(ctx.get_return<double>() == 2.0);
    sys.register_implicit_conversion<double, bool>(0);
    sys.register_implicit_conversion<bool, double>(0);
    CHECK(sys.implicit_conversion_cost(i, b) == 1);
    CHECK(sys.implicit_conversion_cost(b, d) == 0);
    sys.register_implicit_conversion<int64_t, bool>(1);
    const auto tie = sys.parse<bool, void>("tie", "truth = integer");
    CHECK(std::count_if(tie.cmds.begin(), tie.cmds.end(), [](const auto& c) {
      return c.fp == &ds::convert<int64_t, bool> || c.fp == &ds::convert_unsafe<int64_t, bool>;
    }) == 1);
    // Re-registering an existing edge replaces its cost.
    sys.register_implicit_conversion<int64_t, bool>(0);
    CHECK(sys.implicit_conversion_cost(i, b) == 0);
    CHECK_THROWS(sys.register_implicit_conversion<int64_t, bool>(-1));
    CHECK(sys.implicit_conversion_cost(i, b) == 0);
  }
  ds::system overflow;
  overflow.register_implicit_conversion<int64_t, double>(INT32_MAX);
  overflow.register_implicit_conversion<double, bool>(1);
  CHECK_THROWS(overflow.implicit_conversion_cost(ds::utils::type_name<int64_t>(), ds::utils::type_name<bool>()));
  overflow.register_implicit_conversion<int64_t, bool>(2);
  CHECK(overflow.implicit_conversion_cost(ds::utils::type_name<int64_t>(), ds::utils::type_name<bool>()) == 2);
}

TEST_CASE("audit: overload probing keeps diagnostics transactional") {
  std::vector<std::string> errors;
  std::vector<std::string> warnings;
  ds::system::options opts;
  opts.error = [&](const std::string& msg) { errors.push_back(msg); };
  opts.warning = [&](const std::string& msg) { warnings.push_back(msg); };
  ds::system sys(opts);
  sys.init_basic_functions();
  sys.init_math();

  // This candidate is viable, but loses to the exact integer overload. Its warning must be
  // discarded together with its speculative parse_context.
  sys.register_function<&warned_double>(
    "diagnostic_pick", {},
    [](ds::system::emitter& e, const ds::system::command_block&, const std::vector<std::string>&) {
      e.warn("warning from rejected overload");
      e.ctx->push<int64_t>();
    }
  );
  sys.register_function<&exact_integer>("diagnostic_pick");

  const auto selected = sys.parse<int64_t, void>("selected", "diagnostic_pick = 1");
  ds::context ctx;
  selected.process(&ctx);
  CHECK(ctx.get_return<int64_t>() == 10);
  CHECK(errors.empty());
  CHECK(warnings.empty());

  // No overload can produce a string. This is a real parse failure: report it once, and retain
  // the statically checked return-type reason instead of claiming that the function is absent.
  CHECK_THROWS(sys.parse<std::string_view, void>("rejected", "diagnostic_pick = 1"));
  REQUIRE(errors.size() == 1);
  CHECK(errors.front().find("expected type") != std::string::npos);
  CHECK(errors.front().find(ds::utils::type_name<std::string_view>()) != std::string::npos);
  CHECK(warnings.empty());

  errors.clear();
  tavl::parser parser;
  sys.configure_parser(parser);
  parser.flush("diagnostic_pick = 1");
  parser.finish();
  ds::system::parse_context parse_ctx;
  ds::container partial;
  parse_ctx.init<std::string_view, void>(sys, partial);
  const auto [event, parse_error] = sys.parse("streamed_rejection", parser, parse_ctx, partial);
  CHECK(event.type == tavl::event_type::row_end);
  CHECK_FALSE(parse_error.no_error());
  REQUIRE(errors.size() == 1);
  CHECK(errors.front().find(ds::utils::type_name<std::string_view>()) != std::string::npos);
  CHECK(warnings.empty());
}

TEST_CASE("audit: describe never performs the effects of a subscript") {
  ds::system sys;
  sys.init_basic_functions(); sys.init_math();
  sys.register_function<&bump>("bump");
  const auto effect = sys.parse<void, void>("effect", "bump");
  sys.set_script_resolver([&](std::string_view) -> const ds::script_container* { return &effect; });
  const auto sub = sys.parse<double, void>("sub", "{ execute = { effect }, ctx_set = { v = ctx:arg:v + 1.0 }, ctx:list:nums = { add_to = 9.0 }, 7.0 }");
  sys.set_script_resolver([&](std::string_view name) -> const ds::script_container* { return name == "sub" ? &sub : &effect; });
  for (auto source : {
    "{ ctx_save = { x = 2.0 }, ctx:list:nums = { add_to = 1.0 }, execute = { sub, nums, v = ctx:saved:x } }",
    "{ execute = { effect }, 4.0 }",
    "{ ctx:list:xs = { add_to = 1.0 }, ctx:list:xs = { sum = { execute = { sub, v = 2.0 } } } }"
  }) {
    const auto caller = sys.parse<double, void>("caller", source);
    ds::context ctx;
    ctx.create_lists(&caller);
    ctx.set_saved(0, 33.0);
    effects = 0;
    bool shown = false;
    caller.describe(&ctx, [&](const ds::container::description_entry& e) {
      CHECK(e.error.empty());
      if (e.name == "execute" && e.type == ds::utils::type_name<double>()) { CHECK(e.value.get<double>() == 7.0); shown = true; }
      if (e.name == "execute" && e.type.empty()) shown = true;
    });
    CHECK(shown);
    CHECK(effects == 0);
    CHECK(ctx.get_saved<double>(0) == 33.0);
    for (const auto& list : ctx.lists) CHECK(list.empty());
    CHECK(ctx.current_script == nullptr);
    CHECK_FALSE(ctx.describing);
  }
}

TEST_CASE("audit: nested failure restores frames and in-out lists") {
  ds::system sys;
  sys.init_basic_functions(); sys.init_math();
  const auto sub = sys.parse<void, void>("sub", "{ ctx_set = { v = ctx:arg:v + 10.0 }, ctx:list:nums = { add_to = 9.0 }, assert = { false, broken } }");
  ds::container middle;
  sys.set_script_resolver([&](std::string_view name) -> const ds::script_container* { return name == "sub" ? &sub : &middle; });
  middle = sys.parse<void, void>("middle", "execute = { sub, nums, v = ctx:arg:v }");
  const auto caller = sys.parse<double, void>("caller", "{ ctx_save = { x = 2.0 }, ctx:list:nums = { add_to = 1.0 }, execute = { middle, nums, v = ctx:saved:x }, 4.0 }");
  ds::context ctx;
  ctx.create_lists(&caller);
  ctx.set_return(42.0);
  CHECK_THROWS(caller.process(&ctx));
  CHECK(ctx.current_script == nullptr);
  CHECK(ctx.frame_base == 0);
  CHECK(ctx.arg_base == 0);
  CHECK(ctx.saved_base == 0);
  CHECK(ctx.list_base == 0);
  CHECK(ctx.get_return<double>() == 42.0);
  CHECK(ctx.get_saved<double>(caller.find_saved("x")) == 2.0);
  REQUIRE(ctx.lists.size() == caller.lists.size());
  REQUIRE(ctx.lists[caller.find_list("nums")].size() == 2);
  CHECK(ctx.lists[caller.find_list("nums")][1].get<double>() == 9.0);
  ctx.clear();
  CHECK(ctx.current_script == nullptr);
  CHECK(ctx.return_type().empty());
  const auto ok = sys.parse<double, void>("ok", "12.0");
  ok.process(&ctx);
  CHECK(ctx.get_return<double>() == 12.0);
}

TEST_CASE("audit: constant folding keeps the semantics of the unfolded stream") {
  ds::system sys;
  sys.init_basic_functions(); sys.init_math();
  sys.register_function<&dbl>("dbl");
  ds::context ctx;

  // Folding still happens: a constant sub-expression collapses to pushvalue/pushbool + pushreturn.
  const auto folded = sys.parse<double, void>("folded", "1.0 - 2.0 - 3.0");
  CHECK(folded.cmds.size() == 2);
  folded.process(&ctx);
  CHECK(ctx.get_return<double>() == -4.0);

  for (const auto* source : { "AND = { true, true }", "NOR = { false, false }", "2.0 >= 2.0", "not false" }) {
    const auto boolean = sys.parse<bool, void>("boolean", source);
    CHECK(boolean.cmds.size() == 2);
    ctx.clear();
    boolean.process(&ctx);
    CHECK(ctx.get_return<bool>());
  }

  // The accumulator starts at the first operand, so folding an n-ary block cannot add a leading
  // identity - that used to turn every negative zero into a positive one.
  for (const auto* source : { "-0.0", "unary_minus = 0.0", "ADD = { -0.0 }", "-0.0 * 1.0", "MUL = { -0.0, 1.0 }" }) {
    const auto zero = sys.parse<double, void>("zero", source);
    ctx.clear();
    zero.process(&ctx);
    CHECK(std::signbit(ctx.get_return<double>()));
  }

  // A folded constant may only stand in for a value codegen would have produced here. Mixing kinds
  // needs a conversion the folder cannot see, so these must be rejected exactly as when unfolded.
  CHECK_THROWS(sys.parse<bool, void>("num_as_bool", "0.0"));
  CHECK_THROWS(sys.parse<bool, void>("num_as_bool", "1.0 + 2.0"));
  CHECK_THROWS(sys.parse<double, void>("bool_as_num", "true and true"));
  CHECK_THROWS(sys.parse<bool, void>("mixed_eq", "true == 1.0"));
  CHECK_THROWS([&] { const auto s = sys.parse<bool, void>("num_block", "AND = { 1.0, 2.0 }"); ctx.clear(); s.process(&ctx); }());

  // Comparisons fold to what the runtime opcode computes: doubles compare with a tolerance.
  // Two integers past the precision of double now compare as the integers they are written as.
  const auto exact = sys.parse<bool, void>("exact", "9007199254740992 == 9007199254740993");
  CHECK(exact.cmds.size() == 2);
  ctx.clear();
  exact.process(&ctx);
  CHECK_FALSE(ctx.get_return<bool>());

  ctx.clear();
  const auto eps = sys.parse<bool, void>("eps", "1.0 == 1.0000000001");
  CHECK(eps.cmds.size() == 2);
  eps.process(&ctx);
  CHECK(ctx.get_return<bool>());

  // Integer constants fold as integers, exactly. Reading them as doubles first is what made
  // `9007199254740992 + 1` collapse onto its own left operand.
  const auto integral = sys.parse<int64_t, void>("integral", "9007199254740992 + 1");
  CHECK(integral.cmds.size() == 2);
  ctx.clear();
  integral.process(&ctx);
  CHECK(ctx.get_return<int64_t>() == 9007199254740993LL);
}

TEST_CASE("audit: constant folding never replaces a user-registered operator") {
  ds::system sys;
  sys.init_basic_functions();
  CHECK(sys.is_builtin_function("ADD"));
  CHECK_FALSE(sys.is_builtin_function("+"));
  sys.register_operator<&counting_add>("+",
    ds::system::operator_props{ 11, ds::system::command_data::math_ftype::binary, ds::system::command_data::associativity::left });
  CHECK_FALSE(sys.is_builtin_function("+"));

  fold_calls = 0;
  const auto script = sys.parse<double, void>("user_op", "1.0 + 2.0 + 3.0");
  ds::context ctx;
  script.process(&ctx);
  CHECK(fold_calls == 2);
  CHECK(ctx.get_return<double>() == 206.0);

  // Names the consumer did not touch keep folding.
  const auto builtin = sys.parse<double, void>("builtin_block", "ADD = { 1.0, 2.0 }");
  CHECK(builtin.cmds.size() == 2);
  ctx.clear();
  builtin.process(&ctx);
  CHECK(ctx.get_return<double>() == 3.0);
}

TEST_CASE("audit: tavl syntax errors reject the script") {
  std::vector<std::string> errors;
  ds::system::options opts;
  opts.error = [&](const std::string& msg) { errors.push_back(msg); };
  ds::system sys(opts);
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&text_id>("text_id");
  sys.register_function<&dbl>("dbl");
  sys.register_function<&bump>("bump");

  // Each of these used to compile: tavl reported the error, the AST builder dropped it. An
  // unterminated string even lost its last character to the quote stripping.
  const std::pair<std::string_view, std::string_view> cases[] = {
    { "text_id = \"abc", "unterminated string" },
    { "text_id = 'abc", "unterminated string" },
    { "text_id = \"a\\qb\"", "invalid escape" },
    { "text_id = \"a\xff b\"", "invalid utf8" },
    { "text_id = \"a\x01" "b\"", "forbidden control" },
    { "text_id = \"ok\" /* open", "unterminated block comment" },
    { "text_id = (\"ok\"]", "bracket missmatch" },
    { "text_id = (\"ok\",,)", "empty row" },
    { "text_id =", "missing operand after '='" },   // every block is data to tavl: the AST builder reports it
  };
  for (const auto& [source, what] : cases) {
    CAPTURE(source);
    errors.clear();
    CHECK_THROWS(sys.parse<std::string_view, void>("bad", source));
    REQUIRE(errors.size() == 1);
    CHECK(errors.front().starts_with("Syntax error @ 1:"));
    CHECK(errors.front().ends_with(what));
  }

  errors.clear();
  CHECK_THROWS(sys.parse<double, void>("bad", "dbl = 1e400"));
  REQUIRE(errors.size() == 1);
  CHECK(errors.front() == "Syntax error @ 1:7: float out of range");

  // tavl's data-profile naming rules do not apply to devils_script expression blocks.
  errors.clear();
  for (const auto source : { "{ -7.0 / 2.0 }", "{ dbl = 1.0, }", "{\n  dbl = 1.0\n\n  dbl = 2.0\n}" }) {
    CAPTURE(source);
    CHECK_NOTHROW(sys.parse<double, void>("good", source));
  }
  CHECK_NOTHROW(sys.parse<void, void>("good", "{ bump // a bare call: tavl's warn_object_without_value\n }"));
  CHECK(errors.empty());
}

TEST_CASE("audit: the AST builder rejects malformed expressions") {
  std::vector<std::string> errors;
  ds::system::options opts;
  opts.error = [&](const std::string& msg) { errors.push_back(msg); };
  ds::system sys(opts);
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&text_id>("text_id");
  sys.register_function<&dbl>("dbl");

  // A missing operand used to become an empty-token leaf, and a token after a complete expression
  // was silently dropped together with the rest of its block.
  const std::pair<std::string_view, std::string_view> cases[] = {
    { "5.0 + 3.0 *", "Syntax error @ 1:11: missing operand after '*'" },
    { "dbl = -", "Syntax error @ 1:7: missing operand after '-'" },
    { "not", "Syntax error @ 1:1: missing operand after 'not'" },
    { "dbl = 5.0 6.0", "Syntax error @ 1:11: unexpected '6.0' after the expression" },
    { "{ dbl = 1.0 2.0, 3.0 }", "Syntax error @ 1:13: unexpected '2.0' after the expression" },
    { "1.0 + dbl(2.0) 3.0", "Syntax error @ 1:16: unexpected '3.0' after the expression" },
    { "= 1.0", "Syntax error @ 1:1: expected a function name before '='" },
    { "{ ?= 1.0 }", "Syntax error @ 1:3: expected a function name before '?='" },
  };
  for (const auto& [source, message] : cases) {
    CAPTURE(source);
    errors.clear();
    CHECK_THROWS(sys.parse<double, void>("bad", source));
    REQUIRE(errors.size() == 1);
    CHECK(errors.front() == message);
  }

  // In a string context the empty leaf compiled as "".
  errors.clear();
  CHECK_THROWS(sys.parse<std::string_view, void>("bad", "text_id = \"a\" +"));
  REQUIRE(errors.size() == 1);
  CHECK(errors.front() == "Syntax error @ 1:15: missing operand after '+'");

  // The streaming overload returns the same error for its row and goes on with the next one.
  errors.clear();
  tavl::parser p;
  sys.configure_parser(p);
  p.flush("dbl = 1.0 2.0\ndbl = 3.0\n");
  p.finish();
  ds::system::parse_context parse_ctx;
  ds::container streamed;
  parse_ctx.init<double, void>(sys, streamed);
  const auto [ev1, err1] = sys.parse("streamed", p, parse_ctx, streamed);
  CHECK(err1.type == tavl::error_type::err_too_many_values);
  REQUIRE(errors.size() == 1);
  CHECK(errors.front() == "Syntax error @ 1:11: unexpected '2.0' after the expression");
  const auto [ev2, err2] = sys.parse("streamed", p, parse_ctx, streamed);
  CHECK(err2.no_error());
  CHECK(ev2.type == tavl::event_type::row_end);
  ds::context ctx;
  streamed.process(&ctx);
  CHECK(ctx.get_return<double>() == 3.0);
}

TEST_CASE("audit: streamed syntax errors are returned per row") {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();

  // Byte-by-byte input: the error can arrive on an event the builder skips (the empty row) and
  // before a resume; it must still reach the row's terminal event, and the next row stays clean.
  const std::string_view source = "(5,,6)\n\"a\\qb\"\n7\n";
  tavl::parser p;
  sys.configure_parser(p);
  ds::script_ast_context ctx;
  std::vector<tavl::node> nodes;
  std::vector<std::pair<tavl::error_type, bool>> rows;
  const auto drain = [&] {
    for (;;) {
      const auto [ev, err] = ds::make_script_ast(p, ctx, nodes);
      if (ev.type == tavl::event_type::not_enought_data) return;
      if (ev.type == tavl::event_type::eof && nodes.empty() && err.no_error()) return;
      rows.emplace_back(err.type, nodes.empty());
      if (ev.type == tavl::event_type::eof) return;
    }
  };
  for (const char c : source) { p.flush(std::string_view(&c, 1)); drain(); }
  p.finish();
  drain();
  REQUIRE(rows.size() == 3);
  CHECK(rows[0] == std::pair{ tavl::error_type::err_empty_row, true });
  CHECK(rows[1] == std::pair{ tavl::error_type::err_invalid_escape, true });
  CHECK(rows[2] == std::pair{ tavl::error_type::no_error, false });

  // The system overload reports the error through the callback and returns it.
  std::vector<std::string> errors;
  ds::system::options opts;
  opts.error = [&](const std::string& msg) { errors.push_back(msg); };
  ds::system reporting(opts);
  reporting.init_basic_functions();
  tavl::parser rp;
  reporting.configure_parser(rp);
  rp.flush("\"abc");
  rp.finish();
  ds::system::parse_context parse_ctx;
  ds::container partial;
  parse_ctx.init<std::string_view, void>(reporting, partial);
  const auto [event, parse_error] = reporting.parse("streamed", rp, parse_ctx, partial);
  CHECK(parse_error.type == tavl::error_type::err_unterminated_string);
  REQUIRE(errors.size() == 1);
  CHECK(errors.front() == "Syntax error @ 1:1: unterminated string");
  CHECK(partial.cmds.empty());
}
