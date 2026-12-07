#include <doctest/doctest.h>
#include "devils_script/system.h"
#include "devils_script/profile.h"

#include <format>
#include <functional>
#include <string>

namespace ds = devils_script;

namespace {
struct unit { int64_t id; bool valid() const { return id != 0; } };
int64_t hits = 0;
void hit(unit u, const int64_t v) { hits += u.id * v; }
int64_t unit_id(unit u) { return u.id; }
void each_unit(const std::function<void(unit)>& value) {
  for (int64_t i = 1; i <= 4; ++i) value(unit{ i });
}

double sum_units(const std::function<double(unit)>& value) {
  return value(unit{1}) + value(unit{2});
}

struct description_request {
  const ds::container* script;
  ds::context* context;
  size_t entries = 0;
};

void inspect(description_request* request) {
  request->script->describe(request->context, [&](const ds::container::description_entry&) { ++request->entries; });
}

ds::system make_system() {
  ds::system sys;
  sys.init_basic_functions();
  sys.init_math();
  sys.register_function<&hit>("hit");
  sys.register_function<&unit_id>("unit_id");
  sys.register_function_iter<&each_unit>("each_unit", { "value" });
  return sys;
}

const ds::script_profile::source_stat* find_row(const std::vector<ds::script_profile::source_stat>& rows, const ds::script_container* script,
                                                 const uint32_t line, const uint32_t column) {
  for (const auto& r : rows)
    if (r.script == script && r.line == line && r.column == column) return &r;
  return nullptr;
}
}

TEST_CASE("profile: exact counts through iterator callbacks, conditions and execute") {
  auto sys = make_system();
  const auto effects = sys.parse<void, void>("effects", "each_unit = { value = { { condition = { unit_id > 2 }, hit = 2 } } }");
  const auto sub = sys.parse<double, void>("sub", "1.5 * 2");
  sys.set_script_resolver([&](std::string_view name) -> const ds::script_container* { return name == "sub" ? &sub : nullptr; });
  const auto caller = sys.parse<double, void>("caller", "{ execute = { sub }, execute = { sub } }");

  ds::script_profile profile;
  ds::context ctx;
  hits = 0;
  profile.process(effects, &ctx);
  CHECK(hits == 2 * (3 + 4));
  ctx.clear();
  profile.process(caller, &ctx);
  CHECK(ctx.get_return<double>() == 6.0);
  CHECK(ctx.profile == nullptr);   // only for the run

  const auto rows = profile.by_source();
  // The iterator is entered once; its scope exit runs per element and adds commands, not calls.
  const auto* iterate = find_row(rows, &effects, 1, 1);
  REQUIRE(iterate != nullptr);
  CHECK(iterate->calls == 1);
  CHECK(iterate->commands > iterate->calls);
  // The condition runs for every element, the guarded call for two of them.
  const auto* check = find_row(rows, &effects, 1, 41);
  const auto* call = find_row(rows, &effects, 1, 56);
  REQUIRE(check != nullptr);
  REQUIRE(call != nullptr);
  CHECK(check->calls == 4);
  CHECK(call->calls == 2);
  // A called script counts its own runs.
  CHECK(profile.runs(&effects) == 1);
  CHECK(profile.runs(&caller) == 1);
  CHECK(profile.runs(&sub) == 2);
  CHECK(profile.counts(&sub).size() == sub.cmds.size());

  const auto text = profile.report(rows.size());
  CHECK(text.find("sub: 2 runs") != std::string::npos);
  CHECK(text.find("effects @ 1:56") != std::string::npos);
  CHECK(text.find("more") == std::string::npos);
  CHECK(profile.report(1).find(std::format("... {} more", rows.size() - 1)) != std::string::npos);

  profile.clear();
  CHECK(profile.by_source().empty());
  CHECK(profile.runs(&sub) == 0);
}

TEST_CASE("profile: a plain run records nothing, a failed run leaves the context clean") {
  auto sys = make_system();
  const auto effects = sys.parse<void, void>("effects", "each_unit = { value = { hit = 2 } }");
  const auto failing = sys.parse<double, void>("failing", "assert = { false }, 1.0");
  ds::script_profile profile;
  ds::context ctx;
  hits = 0;
  effects.process(&ctx);
  CHECK(hits == 20);
  CHECK(profile.counts(&effects).empty());

  ctx.clear();
  CHECK_THROWS(profile.process(failing, &ctx));
  CHECK(ctx.profile == nullptr);
  CHECK(ctx.current_script == nullptr);
  CHECK(profile.runs(&failing) == 1);
}

TEST_CASE("profile: a nested description does not count iterator callbacks") {
  auto sys = make_system();
  sys.register_function_iter<&sum_units>("sum_units", {"value"});
  sys.register_function<&inspect>("inspect");
  const auto observed = sys.parse<double, void>("observed", "sum_units = { value = { unit_id * 2.0 } }");
  const auto caller = sys.parse<void, description_request*>("caller", "inspect");
  ds::script_profile profile;
  ds::context ctx;
  description_request request{&observed, &ctx};
  ctx.set_arg(0, &request);
  profile.process(caller, &ctx);

  CHECK(request.entries > 0);
  CHECK(profile.runs(&caller) == 1);
  CHECK(profile.counts(&observed).empty());
}
