#include "devils_script/system.h"
#include "builtin_ops.h"
#include "packet_math.h"
#include "profile_run.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <optional>

// Register built-in operators and implement the lowering and runtime handlers for
// built-in calls. Arithmetic follows the script number types: integer operations
// wrap, division returns floating point and narrowing is explicit. Control-flow
// lowering reconciles branch types and emits checks for missing cases and invalid weights.
// Packet metadata is attached only to recognized built-in scalar thunks.
//
// `execute = script_name` and `execute = { script_name, arg = expr, ... }` resolve
// a precompiled script whose caller-managed lifetime covers execution. The callee
// uses the same context with separate operand, argument, saved and list frames.
// The current scope supplies a declared root, and named inputs are emitted in
// declared slot order. Bare saved or argument paths bind scalars for write-back.
// Bare names bind same-named lists by swapping them into and out of the callee frame.
// Other lists stay local to the callee. Failure unwinds list bindings and retains
// completed list mutations. Scalar write-back runs only after success.
//
// List pipelines preserve the type at each operation and record their callback
// sections as opcode-relative metadata. A live input list is protected from
// mutation by its callbacks. Recorded section bounds support optimizer relocation.

namespace devils_script {

#define EPSILON float_equality_epsilon

namespace internal {
using script_uint_t = std::make_unsigned_t<script_int_t>;

// Use unsigned arithmetic to define script integer wrapping.
static script_int_t rawaddi(const script_int_t val1, const script_int_t val2) noexcept { return script_int_t(script_uint_t(val1) + script_uint_t(val2)); }
static script_int_t rawmuli(const script_int_t val1, const script_int_t val2) noexcept { return script_int_t(script_uint_t(val1) * script_uint_t(val2)); }
static script_int_t rawsubi(const script_int_t val1, const script_int_t val2) noexcept { return script_int_t(script_uint_t(val1) - script_uint_t(val2)); }
static script_int_t rawposi(const script_int_t val1) noexcept { return +val1; }
static script_int_t rawnegi(const script_int_t val1) noexcept { return script_int_t(0u - script_uint_t(val1)); }
// Reject zero and handle the overflowing remainder case directly.
static script_int_t rawmodi(const script_int_t val1, const script_int_t val2) {
  if (val2 == 0) throw std::runtime_error("Integer remainder by zero");
  if (val2 == -1) return 0;
  return val1 % val2;
}
static bool rawmorei(const script_int_t val1, const script_int_t val2) noexcept { return val1 > val2; }
static bool rawlessi(const script_int_t val1, const script_int_t val2) noexcept { return val1 < val2; }
static bool rawmoreeqi(const script_int_t val1, const script_int_t val2) noexcept { return val1 >= val2; }
static bool rawlesseqi(const script_int_t val1, const script_int_t val2) noexcept { return val1 <= val2; }
static script_float_t rawadd(const script_float_t val1, const script_float_t val2) noexcept { return val1 + val2; }
static script_float_t rawmul(const script_float_t val1, const script_float_t val2) noexcept { return val1 * val2; }
static script_float_t rawsub(const script_float_t val1, const script_float_t val2) noexcept { return val1 - val2; }
static script_float_t rawdiv(const script_float_t val1, const script_float_t val2) noexcept { return val1 / val2; }
static script_float_t rawmod(const script_float_t val1, const script_float_t val2) noexcept { return std::fmod(val1, val2); }
static script_float_t rawpos(const script_float_t val1) noexcept { return +val1; }
static script_float_t rawneg(const script_float_t val1) noexcept { return -val1; }
static bool rawnot(const bool val1) noexcept { return !val1; }

static bool rawmore(const script_float_t val1, const script_float_t val2) noexcept { return val1 > val2; }
static bool rawless(const script_float_t val1, const script_float_t val2) noexcept { return val1 < val2; }
static bool rawmoreeq(const script_float_t val1, const script_float_t val2) noexcept { return val1 >= val2; }
static bool rawlesseq(const script_float_t val1, const script_float_t val2) noexcept { return val1 <= val2; }

static script_int_t rawmaxi(const script_int_t val1, const script_int_t val2) noexcept { return std::max(val1, val2); }
static script_int_t rawmini(const script_int_t val1, const script_int_t val2) noexcept { return std::min(val1, val2); }
static script_int_t rawabsi(const script_int_t val1) noexcept { return val1 < 0 ? script_int_t(0u - script_uint_t(val1)) : val1; }   // wraps for the minimum
// NaN wins either way round; std::max/std::min answered by argument order.
static script_float_t rawmax(const script_float_t val1, const script_float_t val2) noexcept { return std::isnan(val1) || std::isnan(val2) ? std::numeric_limits<script_float_t>::quiet_NaN() : std::max(val1, val2); }
static script_float_t rawmin(const script_float_t val1, const script_float_t val2) noexcept { return std::isnan(val1) || std::isnan(val2) ? std::numeric_limits<script_float_t>::quiet_NaN() : std::min(val1, val2); }
static script_float_t rawabs(const script_float_t val1) noexcept { return std::abs(val1); }
static script_float_t rawceil(const script_float_t val1) noexcept { return std::ceil(val1); }
static script_float_t rawfloor(const script_float_t val1) noexcept { return std::floor(val1); }
static script_float_t rawround(const script_float_t val1) noexcept { return std::round(val1); }
static script_float_t rawtrunc(const script_float_t val1) noexcept { return std::trunc(val1); }
static script_float_t rawexp(const script_float_t val1) noexcept { return std::exp(val1); }
static script_float_t rawsqrt(const script_float_t val1) noexcept { return std::sqrt(val1); }
static script_float_t rawinversesqrt(const script_float_t val1) noexcept { return 1.0 / std::sqrt(val1); }
static script_float_t rawsin(const script_float_t val1) noexcept { return std::sin(val1); }
static script_float_t rawcos(const script_float_t val1) noexcept { return std::cos(val1); }
static script_float_t rawasin(const script_float_t val1) noexcept { return std::asin(val1); }
static script_float_t rawacos(const script_float_t val1) noexcept { return std::acos(val1); }
static script_float_t rawtan(const script_float_t val1) noexcept { return std::tan(val1); }
static script_float_t rawatan(const script_float_t val1) noexcept { return std::atan(val1); }
static script_float_t rawinc(const script_float_t val1) noexcept { return val1 + 1.0; }
static script_float_t rawdec(const script_float_t val1) noexcept { return val1 - 1.0; }
static script_float_t rawinv(const script_float_t val1) noexcept { return 1.0 / val1; }
// Keep narrowing explicit. Division always returns a float.
static script_int_t rawtoint(const script_float_t val1) {
  constexpr auto lower = static_cast<script_float_t>(std::numeric_limits<script_int_t>::min());
  // The power-of-two upper bound is exact in either float width and exclusive.
  if (!(val1 >= lower && val1 < -lower))
    throw std::runtime_error(std::format("'to_int' cannot represent {} as an integer", val1));
  return script_int_t(val1);
}

static bool raweqb(const bool val1, const bool val2) noexcept { return val1 == val2; }
static bool raweqi(const script_int_t val1, const script_int_t val2) noexcept { return val1 == val2; }
static bool raweqd(const script_float_t val1, const script_float_t val2) noexcept { return std::abs(val1 - val2) < EPSILON; }
static bool raweqs(const std::string_view& val1, const std::string_view& val2) noexcept { return val1 == val2; }
// Compare mixed types directly because the first operand is below the second.
static bool raweqid(const script_int_t val1, const script_float_t val2) noexcept { return raweqd(script_float_t(val1), val2); }
static bool raweqdi(const script_float_t val1, const script_int_t val2) noexcept { return raweqd(val1, script_float_t(val2)); }
static bool raweq(const element_view& val1, const element_view& val2) {
  return val1.type() == val2.type() && stack_values_equal(val1.type(), val1._mem, val2._mem);
}

static bool operator_or(const bool val1, const bool val2) noexcept { return val1 || val2; }
static bool operator_and(const bool val1, const bool val2) noexcept { return val1 && val2; }

static script_float_t rawsign(const script_float_t v1) noexcept { return v1 > 0.0 ? 1.0 : (v1 < 0.0 ? -1.0 : 0.0); }
static script_float_t rawfma(const script_float_t v1, const script_float_t v2, const script_float_t v3) noexcept { return v1 * v2 + v3; }
static script_float_t rawfract(const script_float_t v1) noexcept { return v1 - rawfloor(v1); }
static script_float_t rawmix(const script_float_t v1, const script_float_t v2, const script_float_t v3) noexcept { return v1 * (1.0 - v3) + v2 * v3; }
// std::clamp is undefined for lo > hi.
static script_float_t rawsclamp(const script_float_t t, const script_float_t v1, const script_float_t v2) {
  if (v2 < v1) throw std::runtime_error(std::format("'clamp' lower bound {} is greater than upper bound {}", v1, v2));
  return std::clamp(t, v1, v2);
}
static script_float_t rawsmoothstep(const script_float_t v1, const script_float_t v2, const script_float_t x) noexcept {
  if (x <= v1) return 0.0;
  if (x >= v2) return 1.0;
  const script_float_t t = rawsclamp((x - v1) / (v2 - v1), 0.0, 1.0);
  return t * t * (3.0 - 2.0 * t);
}
static script_float_t rawstep(const script_float_t v1, const script_float_t x) noexcept { return x < v1 ? 0.0 : 1.0; }
static script_float_t rawrndmix1(const script_float_t v1) noexcept { return prng::prng_normalize(prng::mix(uint64_t(pack_float(v1)))); }
static script_float_t rawrndmix(const script_float_t v1, const script_float_t v2) noexcept { return prng::prng_normalize(prng::mix(uint64_t(pack_float(v1)), uint64_t(pack_float(v2)))); }
}

namespace detail {
namespace {
struct packet_rule { function_t scalar; const column_fold* fold; };

template <auto f>
constexpr auto packet_pair(const function_t safe, const function_t unsafe) {
  constexpr auto fold = column_fold_of<f>();
  return std::array{packet_rule{safe, fold}, packet_rule{unsafe, fold}};
}

template <auto f>
constexpr auto operator_pair() {
  using scope = scope_t<decltype(f)>;
  static_assert(utils::is_void_v<scope>);
  return packet_pair<f>(&mathfunc<f, scope, &is_valid<scope>>, &mathfunc_unsafe<f, scope, &is_valid<scope>>);
}

template <auto f>
constexpr auto function_pair() {
  using scope = scope_t<decltype(f)>;
  static_assert(utils::is_void_v<scope>);
  return packet_pair<f>(&userfunc<f, scope, &is_valid<scope>>, &userfunc_unsafe<f, scope, &is_valid<scope>>);
}

template <auto f>
constexpr auto direct_pair() {
  return packet_pair<f>(&mathfunc<f>, &mathfunc_unsafe<f>);
}

template <typename From, typename To>
To cast_number(const From value) noexcept { return To(value); }
} // namespace

const column_fold* find_column_fold(const function_t scalar) noexcept {
  if (scalar == &convert<script_int_t, script_float_t> || scalar == &convert_unsafe<script_int_t, script_float_t>) {
    return column_fold_of<&cast_number<script_int_t, script_float_t>, utils::void_t, &is_valid<utils::void_t>>();
  }
  if (scalar == &convert<bool, script_float_t> || scalar == &convert_unsafe<bool, script_float_t>) {
    return column_fold_of<&cast_number<bool, script_float_t>, utils::void_t, &is_valid<utils::void_t>>();
  }
  // Match the exact scalar thunk and safety mode to preserve consumer overloads.
  using namespace internal;
  static constexpr std::array bindings{
    operator_pair<&rawaddi>(), operator_pair<&rawmuli>(), operator_pair<&rawsubi>(), operator_pair<&rawmodi>(),
    operator_pair<&rawadd>(), operator_pair<&rawmul>(), operator_pair<&rawsub>(), operator_pair<&rawdiv>(), operator_pair<&rawmod>(),
    operator_pair<&rawposi>(), operator_pair<&rawnegi>(), operator_pair<&rawpos>(), operator_pair<&rawneg>(),
    operator_pair<&rawinc>(), operator_pair<&rawdec>(), operator_pair<&rawnot>(),
    operator_pair<&rawmorei>(), operator_pair<&rawlessi>(), operator_pair<&rawmoreeqi>(), operator_pair<&rawlesseqi>(),
    operator_pair<&rawmore>(), operator_pair<&rawless>(), operator_pair<&rawmoreeq>(), operator_pair<&rawlesseq>(),
    operator_pair<&operator_and>(), operator_pair<&operator_or>(),
    direct_pair<&raweqb>(), direct_pair<&raweqi>(), direct_pair<&raweqd>(), direct_pair<&raweqid>(), direct_pair<&raweqdi>(),
    function_pair<&rawaddi>(), function_pair<&rawmuli>(), function_pair<&rawadd>(), function_pair<&rawmul>(),
    function_pair<&rawmore>(), function_pair<&rawless>(), function_pair<&rawmoreeq>(), function_pair<&rawlesseq>(),
    function_pair<&rawmaxi>(), function_pair<&rawmini>(), function_pair<&rawabsi>(),
    function_pair<&rawmax>(), function_pair<&rawmin>(), function_pair<&rawabs>(),
    function_pair<&rawfloor>(), function_pair<&rawceil>(), function_pair<&rawround>(), function_pair<&rawtrunc>(),
    function_pair<&rawsqrt>(), function_pair<&rawinversesqrt>(), function_pair<&rawinv>(), function_pair<&rawsign>(),
    function_pair<&rawsclamp>(), function_pair<&rawstep>(), function_pair<&rawrndmix1>(), function_pair<&rawrndmix>(),
    function_pair<&rawfma>(), function_pair<&rawfract>(), function_pair<&rawmix>(), function_pair<&rawsmoothstep>(),
    function_pair<&rawexp>(), function_pair<&rawsin>(), function_pair<&rawcos>(), function_pair<&rawasin>(),
    function_pair<&rawacos>(), function_pair<&rawtan>(), function_pair<&rawatan>(), function_pair<&rawtoint>(),
    packet_pair<&rawadd>(&sum, &sum_unsafe), packet_pair<&rawaddi>(&sumi, &sumi_unsafe),
    packet_pair<&rawmul>(&mul, &mul_unsafe), packet_pair<&rawnot>(&invb, &invb_unsafe),
    packet_pair<&rawneg>(&neg, &neg_unsafe), packet_pair<&rawpos>(&pos, &pos_unsafe),
    packet_pair<&operator_and>(&andbin, &andbin_unsafe),
  };
  if (scalar != nullptr) {
    for (const auto& pair : bindings) {
      for (const auto& binding : pair) {
        if (binding.scalar == scalar) return binding.fold;
      }
    }
  }
  return nullptr;
}
} // namespace detail

#define RFI(func) register_function<&func>
#define ROI(func) register_operator<&func>

namespace {
// Tag built-in registrations for constant folding.
struct builtin_registration_scope {
  bool* flag;
  bool prev;
  explicit builtin_registration_scope(bool& f) noexcept : flag(&f), prev(f) { f = true; }
  ~builtin_registration_scope() noexcept { *flag = prev; }
};

// Trap fallthrough in a value-producing switch without a default.
int64_t switch_no_match(int64_t, context* ctx, const script_container* scr) {
  scr->error_at(ctx, "'switch' found no matching case and has no default case");
}

// Reject weights that would make selection fail.
int64_t check_random_weight(int64_t, context* ctx, const script_container* scr) {
  const auto weight = ctx->stack.get<script_float_t>(-1);
  if (!std::isfinite(weight) || weight < script_float_t(0))
    scr->error_at(ctx, std::format("'random' weight must be a non-negative number with finite value, got {}", weight));
  return 0;
}

int64_t prepare_random_weights(const int64_t arg, context* ctx, const script_container*) {
  const auto [draw_slot, count] = unpack2(arg);
  const auto draw = int64_t(ctx->frame_base) + draw_slot;
  const auto end = draw + count + 1;
  auto& stack = ctx->stack;
  bool rescale = false;
  script_float_t sum = 0;
  for (auto i = draw + 1; i < end; ++i) {
    const auto weight = stack.get<script_float_t>(i);
    if (weight >= std::numeric_limits<script_float_t>::max() - sum) {
      rescale = true;
      break;
    }
    sum += weight;
  }

  script_float_t scale = 1;
  if (rescale || (sum > 0 && sum < std::numeric_limits<script_float_t>::min())) {
    // Scale extreme weights so the total and the draw stay in the normal range.
    scale = 0;
    for (auto i = draw + 1; i < end; ++i) scale = std::max(scale, stack.get<script_float_t>(i));
    sum = 0;
    for (auto i = draw + 1; i < end; ++i) sum += stack.get<script_float_t>(i) / scale;
  }

  const auto target = stack.get<script_float_t>(draw) * sum;
  script_int_t selected = 0;  // An all-zero set keeps the first branch.
  script_float_t cumulative = 0;
  for (auto i = draw + 1; i < end; ++i) {
    const auto weight = stack.get<script_float_t>(i);
    if (weight == 0) continue;
    cumulative += weight / scale;
    selected = script_int_t(i - draw - 1);
    if (target <= cumulative) break;
  }
  stack.set(draw, selected);
  return 0;
}

int64_t matches_random_branch(const int64_t arg, context* ctx, const script_container*) {
  const auto [draw_slot, branch] = unpack2(arg);
  ctx->stack.push(ctx->stack.get<script_int_t>(int64_t(ctx->frame_base) + draw_slot) == branch);
  return 1;
}
}

void system::init_math() {
  builtin_registration_scope builtins(registering_builtins);
  ROI(internal::rawposi)("unary_plus", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawnegi)("unary_minus", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawpos)("unary_plus", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawneg)("unary_minus", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawnot)("not", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawinc)("++", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawdec)("--", { 14, command_data::math_ftype::prefix, command_data::associativity::right });
  ROI(internal::rawmuli)("*", { 12, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmul)("*", { 12, command_data::math_ftype::binary, command_data::associativity::left });
  // Division widens integer operands and returns floating point.
  ROI(internal::rawdiv)("/", { 12, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmodi)("%", { 12, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmod)("%", { 12, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawaddi)("+", { 11, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawsubi)("-", { 11, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawadd)("+", { 11, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawsub)("-", { 11, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmoreeqi)(">=", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawlesseqi)("<=", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmorei)(">", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawlessi)("<", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmoreeq)(">=", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawlesseq)("<=", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawmore)(">", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::rawless)("<", { 8, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::operator_and)("and", { 3, command_data::math_ftype::binary, command_data::associativity::left });
  ROI(internal::operator_or)("or", { 2, command_data::math_ftype::binary, command_data::associativity::left });
  
  // Integers first, like ADD: an integer max must not go through double (2^53 + 1 would round).
  RFI(internal::rawmaxi)("max");
  RFI(internal::rawmini)("min");
  RFI(internal::rawabsi)("abs");
  RFI(internal::rawmax)("max");
  RFI(internal::rawmin)("min");
  RFI(internal::rawabs)("abs");
  RFI(internal::rawceil)("ceil");
  RFI(internal::rawfloor)("floor");
  RFI(internal::rawround)("round");
  RFI(internal::rawtrunc)("trunc");
  RFI(internal::rawexp)("exp");
  RFI(internal::rawsqrt)("sqrt");
  RFI(internal::rawinversesqrt)("inversesqrt");
  RFI(internal::rawsin)("sin");
  RFI(internal::rawcos)("cos");
  RFI(internal::rawasin)("asin");
  RFI(internal::rawacos)("acos");
  RFI(internal::rawtan)("tan");
  RFI(internal::rawatan)("atan");
  RFI(internal::rawinv)("inv");
  RFI(internal::rawtoint)("to_int");

  RFI(internal::rawsign)("sign");
  RFI(internal::rawfma)("fma");
  RFI(internal::rawfract)("fract");
  RFI(internal::rawmix)("mix");
  RFI(internal::rawsclamp)("clamp");
  RFI(internal::rawsmoothstep)("smoothstep");
  RFI(internal::rawstep)("step");

  RFI(internal::rawrndmix1)("rndmix1");
  RFI(internal::rawrndmix)("rndmix");
}

namespace internal {
static any_stack value_or(const bool, const element_view&, const element_view&) { return any_stack{}; }
static any_object thisfn() { return any_object{}; }
static any_object prevfn() { return any_object{}; }
static any_stack selectfn(const bool, const element_view&) { return any_stack{}; }
static any_stack switchfn(const bool, const element_view&) { return any_stack{}; }

enum class ctx_value {};
static thisctx ctx() { return thisctx{}; }
static ignore_value ctx_save(const element_view&) { return ignore_value{}; }
static ignore_value ctx_save_as(ctx_value) { return ignore_value{}; }
static any_stack loadctx(thisctx, ctx_value) { return any_stack{}; }

enum class arg_value {};
static thisarg arg() { return thisarg{}; }

static ignore_value ctx_set(arg_value) { return ignore_value{}; }
static ignore_value ctx_set_as(arg_value) { return ignore_value{}; }

static thisctxlist list(const thisctx&, const std::string_view&) { return thisctxlist{}; }
static ignore_value add_to(const thisctxlist& l, const any_stack &val) {
  l.ctx->check_list_type(l.idx, val.type());
  stack_element el;
  el.set(val.view());
  l.ctx->lists[l.idx].emplace_back(el);
  l.ctx->list_types[l.idx] = val.type();
  return ignore_value{};
}

// List membership compares like `==`.
static bool list_element_equals(const stack_element& el, const any_stack& val) {
  return stack_values_equal(val.type(), el.mem, val._mem);
}

static size_t list_find(const std::vector<stack_element>& list, const any_stack& val) {
  size_t counter = 0;
  for (; counter < list.size() && !list_element_equals(list[counter], val); ++counter) {}
  return counter;
}

static bool is_in(const thisctxlist& l, const any_stack& val) {
  l.ctx->check_list_type(l.idx, val.type());
  const auto& list = l.ctx->lists[l.idx];
  return list_find(list, val) < list.size();
}

static ignore_value remove_from(const thisctxlist& l, const any_stack& val) {
  l.ctx->check_list_type(l.idx, val.type());
  auto& list = l.ctx->lists[l.idx];
  const size_t counter = list_find(list, val);
  if (counter < list.size()) list.erase(list.begin() + counter);   // an absent value removes nothing
  return ignore_value{};
}

static script_float_t chance() { return 1; }
static any_stack randomfn(script_float_t, const element_view&) { return any_stack{}; }

// The caller supplies the command name for diagnostics.
static std::string debug_environment(const context* ctx, const std::string_view fn, const size_t consumed_args) {
  const int64_t scope_index = int64_t(ctx->stack.size()) - int64_t(consumed_args) - 1;
  const auto scope = scope_index >= 0 ? ctx->stack.type(scope_index) : std::string_view();
  return std::format("function '{}', scope '{}'", fn, scope);
}

static int64_t debug_assert(int64_t, context* ctx, const script_container* scr) {
  const auto message = ctx->stack.safe_pop<std::string_view>();
  const bool condition = ctx->stack.safe_pop<bool>();
  if (!condition) scr->error_at(ctx, std::format("assert failed: '{}' ({})", message, debug_environment(ctx, "assert", 2)));
  return -2;
}

static int64_t debug_trace(int64_t, context* ctx, const script_container* scr) {
  const auto message = ctx->stack.safe_pop<std::string_view>();
  const auto loc = scr->loc_at(ctx);
  if (!ctx->describing) ctx->trace(std::format("Script trace @ {}:{}: '{}' ({})", loc.line, loc.column, message, debug_environment(ctx, "trace", 1)));
  return -1;
}
// Append the callee's empty list frame.
int64_t list_frame_enter(int64_t arg, context* ctx, const script_container*) {
  const auto size = ctx->lists.size() + size_t(arg);
  ctx->list_types.reserve(size);
  ctx->lists.resize(size);
  ctx->list_types.resize(size);
  return 0;
}

// Drop the top `arg` list slots — the sub-script's list frame — once the call has returned.
int64_t list_frame_exit(int64_t arg, context* ctx, const script_container*) {
  ctx->lists.resize(ctx->lists.size() - size_t(arg));
  ctx->list_types.resize(ctx->lists.size());
  return 0;
}

// Swap bound lists in both directions while list_base belongs to the caller.
// The callee slot is relative to the end of the list vector.
int64_t swap_bound_list(int64_t arg, context* ctx, const script_container*) {
  const auto [top_off, caller_index] = unpack2(arg);
  const auto callee = ctx->lists.size() - size_t(top_off);
  const auto caller = size_t(caller_index) + ctx->list_base;
  std::swap(ctx->lists[callee], ctx->lists[caller]);
  std::swap(ctx->list_types[callee], ctx->list_types[caller]);
  return 0;
}

int64_t check_native_list_type(const int64_t arg, context* ctx, const script_container* scr) {
  const auto [slot, type] = unpack2(arg);
  if (type >= 0) ctx->check_list_type(ctx->list_base + size_t(slot), scr->types[size_t(type)]);
  return 0;
}

// The callee's retained arguments start after the caller's slots.
static inline size_t returned_sub_arg_base(const context* ctx, const script_container* scr) {
  return ctx->arg_base + scr->args.size();
}

// Copy the callee argument back to the caller saved slot.
int64_t writeback_arg_to_saved(int64_t arg, context* ctx, const script_container* scr) {
  const auto [sub_slot, caller_index] = unpack2(arg);
  ctx->set_saved(size_t(caller_index) + ctx->saved_base, ctx->get_arg<any_stack>(returned_sub_arg_base(ctx, scr) + size_t(sub_slot)));
  return 0;
}

// Copy the callee argument back to the caller argument slot.
int64_t writeback_arg_to_arg(int64_t arg, context* ctx, const script_container* scr) {
  const auto [sub_slot, caller_index] = unpack2(arg);
  ctx->set_arg(size_t(caller_index) + ctx->arg_base, ctx->get_arg<any_stack>(returned_sub_arg_base(ctx, scr) + size_t(sub_slot)));
  return 0;
}

static constexpr uint32_t execute_shape(const size_t nargs, const size_t nlists) noexcept {
  return uint32_t(nargs) | (uint32_t(nlists) << 16);
}

// FNV-1a over the names and types of the callee's arguments and lists. Arguments are bound to slots by
// name at compile time, so a renamed or retyped argument breaks the caller as surely as a missing one.
static int64_t execute_signature(const script_container* sub) noexcept {
  uint64_t h = UINT64_C(14695981039346656037);
  const auto mix = [&h](const std::string_view s) {
    for (const char c : s) { h ^= uint8_t(c); h *= UINT64_C(1099511628211); }
    h ^= 0xff; h *= UINT64_C(1099511628211);   // separator: ("ab","c") != ("a","bc")
  };
  for (size_t i = 0; i < sub->args.size(); ++i) { mix(sub->get_arg_name(i)); mix(sub->args[i].type); }
  for (size_t i = 0; i < sub->lists.size(); ++i) { mix(sub->get_list_name(i)); mix(sub->lists[i].type); }
  return int64_t(h);
}

// Consume arguments from the stack top and run the callee above the caller's frame. The two commands
// after this one are immediate data: the callee's shape and signature when the caller was compiled.
int64_t execute_script(int64_t arg, context* ctx, const script_container* scr) {
  const auto* sub = reinterpret_cast<const script_container*>(static_cast<intptr_t>(arg));
  const auto [shape, type_index] = unpack2(scr->cmds[ctx->current_index + 1].arg);
  const size_t compiled_nargs = uint32_t(shape) & 0xffff;
  const auto old_index = ctx->current_index;
  const auto old_frame = ctx->frame_base;
  const auto old_arg = ctx->arg_base;
  const auto old_saved = ctx->saved_base;
  const auto old_list = ctx->list_base;
  const auto old_return = ctx->_return_value;
  const auto old_size = ctx->stack.size();
  struct depth_guard {
    size_t& depth;
    explicit depth_guard(size_t& depth) : depth(depth) { ++depth; }
    ~depth_guard() { --depth; }
  };
  try {
  // Inside the try: list_frame_enter / swap_bound_list already ran, and the handler below undoes them.
  if (ctx->execute_depth >= context::max_execute_depth)
    scr->error_at(ctx, std::format("'execute' of '{}' nests deeper than {} scripts (recursion?)", sub->get_name(), context::max_execute_depth));
  const depth_guard depth(ctx->execute_depth);
  // The callee may have been re-parsed in place (a recursive script) since the caller was compiled.
  const auto compiled_return = scr->types[size_t(type_index)];
  if (uint32_t(shape) != execute_shape(sub->args.size(), sub->lists.size()) || compiled_return != sub->return_type)
    scr->error_at(ctx, std::format("'execute' target '{}' changed since this script was compiled ({} arguments, {} lists, returns '{}'; "
                                   "compiled against {} arguments, {} lists, returns '{}'); recompile the caller",
                                   sub->get_name(), sub->args.size(), sub->lists.size(), sub->return_type,
                                   compiled_nargs, uint32_t(shape) >> 16, compiled_return));
  if (scr->cmds[ctx->current_index + 2].arg != execute_signature(sub))
    scr->error_at(ctx, std::format("'execute' target '{}' changed since this script was compiled (names or types of its arguments "
                                   "or lists); recompile the caller", sub->get_name()));
  const size_t nargs = sub->args.size();

  // Place callee arguments above the caller arguments for later write-back.
  const size_t new_arg_base = ctx->arg_base + scr->args.size();
  if (new_arg_base + nargs > context::script_arguments_size)
    scr->error_at(ctx, std::format("script-in-script argument frame overflow: '{}' needs {} arg slots at base {}, only {} available", sub->get_name(), nargs, new_arg_base, context::script_arguments_size));
  const size_t nsaved = sub->saved.size();
  // Saved values are frame-local: the sub-script's saved frame sits ABOVE the caller's.
  const size_t new_saved_base = ctx->saved_base + scr->saved.size();
  // Check the actual capacity of this context.
  if (new_saved_base + nsaved > ctx->saved_stack.size())
    scr->error_at(ctx, std::format("script-in-script saved-value frame overflow: '{}' needs {} saved slots at base {}, only {} available", sub->get_name(), nsaved, new_saved_base, ctx->saved_stack.size()));
  // Use the list frame already appended by list_frame_enter.
  const size_t nlists = sub->lists.size();
  const size_t new_list_base = ctx->lists.size() - nlists;
  const size_t saved_list_base = ctx->list_base;

  const size_t saved_index = ctx->current_index;
  const size_t saved_frame_base = ctx->frame_base;
  const size_t saved_arg_base = ctx->arg_base;
  const size_t saved_saved_base = ctx->saved_base;
  const any_stack saved_return = ctx->_return_value;

  // Move the argument values (top `nargs` of the stack, in slot order) into the sub's arg frame.
  const size_t base = ctx->stack._size - nargs;
  for (size_t k = 0; k < nargs; ++k) {
    ctx->args_stack._data[new_arg_base + k] = ctx->stack._data[base + k];
    ctx->args_stack._types[new_arg_base + k] = ctx->stack._types[base + k];
  }
  ctx->stack._size = base;       // consume the arguments; sub-script runs above this point

  ctx->frame_base = base;        // zero-based sub indices resolve relative to the live stack top
  ctx->arg_base = new_arg_base;      // sub's arg slots sit above the caller's frame
  ctx->saved_base = new_saved_base;  // sub's saved slots sit above the caller's frame
  ctx->list_base = new_list_base;    // sub's lists sit above the caller's in ctx->lists
  // Clear saved types so reads before writes fail the type check.
  for (size_t i = 0; i < nsaved; ++i) ctx->saved_stack._types[new_saved_base + i] = std::string_view();
  ctx->current_index = 0;
  ctx->entering_script = sub;     // the one nested entry process() accepts on a running context
  // process() saves/restores current_script itself.
  if (ctx->describer != nullptr) [[unlikely]] detail::describe_execute(*sub, ctx);
  else if (ctx->profile != nullptr) [[unlikely]] detail::process_profiled(*sub, ctx);
  else sub->process(ctx);

  const any_stack result = ctx->_return_value;

  // Restore caller offsets and retain callee arguments for write-back.
  ctx->stack._size = base;
  ctx->frame_base = saved_frame_base;
  ctx->arg_base = saved_arg_base;
  ctx->saved_base = saved_saved_base;
  ctx->list_base = saved_list_base;
  ctx->_return_value = saved_return;
  ctx->current_index = saved_index + 2;   // step over the shape and signature slots

  if (!type_is_void(sub->return_type)) {
    stack_element rel;
    memcpy(rel.mem, result._mem, MAXIMUM_STACK_VAL_SIZE);
    ctx->stack.push(result.type(), rel);
    return int64_t(1) - int64_t(nargs);
  }
  return -int64_t(nargs);
  } catch (...) {
    ctx->current_index = old_index;
    ctx->frame_base = old_frame;
    ctx->arg_base = old_arg;
    ctx->saved_base = old_saved;
    ctx->list_base = old_list;
    ctx->_return_value = old_return;
    ctx->stack._size = old_size - compiled_nargs;
    // Unwind the list frame on failure, retaining completed list mutations.
    // Skip scalar write-backs when the call fails.
    for (size_t i = old_index + 3; i < scr->cmds.size(); ++i) {   // past the shape and signature slots
      const auto& cmd = scr->cmds[i];
      if (cmd.fp == &writeback_arg_to_saved || cmd.fp == &writeback_arg_to_arg) continue;
      if (cmd.fp == &swap_bound_list) { swap_bound_list(cmd.arg, ctx, scr); continue; }
      if (cmd.fp == &list_frame_exit) list_frame_exit(cmd.arg, ctx, scr);
      break;
    }
    throw;
  }
}

static any_stack executefn() { return any_stack{}; }
}

template <auto f>
static void add_cmd(const system* sys, container* scr) {
  constexpr function_t fs[] = { &mathfunc_unsafe<f>, &mathfunc<f> };
  const auto fp = fs[size_t(sys->safety())];
  scr->cmds.emplace_back(fp, INT64_C(0));
  scr->note_call({ .fp = fp, .operands = uint8_t(utils::function_arguments_count<decltype(f)>), .pushes = true });
}

using call_kind = container::call_info::kind;
static void add_builtin(container* scr, const container::call_info& info, const int64_t arg = 0) {
  scr->cmds.emplace_back(info.fp, arg);
  scr->note_call(info);
}

#define ADD_CMD(fn) add_cmd<fn>

void system::init_basic_functions() {
  builtin_registration_scope builtins(registering_builtins);
  RFI(internal::operator_and)("AND", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    set_expected_type set(ctx, utils::type_name<bool>());   // a condition inside a numeric block is still bool
    return sys->fold_block(ctx, scr, args, basicf::AND);
  });
  RFI(internal::operator_or)("OR", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    set_expected_type set(ctx, utils::type_name<bool>());   // a condition inside a numeric block is still bool
    return sys->fold_block(ctx, scr, args, basicf::OR);
  });
  RFI(internal::operator_and)("NAND", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    set_expected_type set(ctx, utils::type_name<bool>());   // a condition inside a numeric block is still bool
    return sys->fold_block(ctx, scr, args, basicf::NAND);
  });
  RFI(internal::operator_or)("NOR", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    set_expected_type set(ctx, utils::type_name<bool>());   // a condition inside a numeric block is still bool
    return sys->fold_block(ctx, scr, args, basicf::NOR);
  });
  RFI(internal::rawaddi)("ADD");
  RFI(internal::rawmuli)("MUL");
  RFI(internal::rawadd)("ADD");
  RFI(internal::rawmul)("MUL");

  RFI(internal::ctx_save)("assert", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    size_t offset = 1;
    auto cond = command_block(args, offset);
    if (cond.name() == custom_description_constant) { offset += cond.size(); cond = command_block(args, offset); }
    offset += sys->parse_arg<bool>(ctx, scr, cond, 0, utils::type_name<bool>(), std::string_view(), {});

    auto message = command_block(args, offset);
    if (message.name() == custom_description_constant) { offset += message.size(); message = command_block(args, offset); }
    const auto message_text = sys->static_string_arg(message, args.name());
    sys->push_string(ctx, scr, message_text);
    offset += message.size();
    if (offset < args.size()) sys->raise_error(std::format("Too many arguments for function '{}'", args.name()));

    add_builtin(scr, { .fp = &internal::debug_assert, .type = call_kind::trap, .operands = 2 });
    ctx->pop();
    ctx->pop();
    // No value, like ctx_save: a value block skips it, so debug helpers work in any block.
    ctx->push<ignore_value>();
    return args.size();
  });

  RFI(internal::ctx_save)("trace", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    size_t offset = 1;
    auto message = command_block(args, offset);
    if (message.name() == custom_description_constant) { offset += message.size(); message = command_block(args, offset); }
    const auto message_text = sys->static_string_arg(message, args.name());
    sys->push_string(ctx, scr, message_text);
    offset += message.size();
    if (offset < args.size()) sys->raise_error(std::format("Too many arguments for function '{}'", args.name()));

    add_builtin(scr, { .fp = &internal::debug_trace, .operands = 1 });
    ctx->pop();
    ctx->push<ignore_value>();   // see assert
    return args.size();
  });

  // Resolve the target and compile the inputs in declared slot order.
  RFI(internal::executefn)("execute", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;

    size_t offset = 1;
    auto name_block = command_block(args, offset);
    if (name_block.name() == custom_description_constant) { offset += name_block.size(); name_block = command_block(args, offset); }
    if (name_block.empty() || name_block.args_count() != 0 || name_block.size() != 1)
      sys->raise_error("'execute' expects a script name as its first argument");
    const auto script_name = name_block.name();
    offset += name_block.size();

    const script_container* sub = sys->resolve_script(script_name);
    if (sub == nullptr) sys->raise_error(std::format("'execute' could not resolve script '{}' (is a script_resolver installed?)", script_name));
    if (sub == static_cast<const script_container*>(scr)) sys->raise_error(std::format("'execute' cannot call the script currently being compiled ('{}')", script_name));

    const bool has_root = !sub->args.empty() && sub->args[0].name.count == SIZE_MAX;
    const size_t named_base = has_root ? 1 : 0;

    // Pass the current scope as the first argument when the callee declares a root.
    if (has_root) {
      if (ctx->scope_stack.empty())
        sys->raise_error(std::format("'execute' target '{}' needs root scope '{}' but no scope is active", script_name, sub->args[0].type));
      const auto cur_type = ctx->current_scope_type();
      if (cur_type != sub->args[0].type)
        sys->raise_error(std::format("'execute' target '{}' expects root scope '{}', but current scope is '{}'", script_name, sub->args[0].type, cur_type));
      sys->push_basic_function(ctx, scr, basicf::pushthis, ctx->current_scope_index());
      ctx->push(cur_type);
    }

    // A named value binds a scalar. A bare name binds a same-named list.
    std::vector<std::pair<std::string_view, command_block>> provided;
    struct list_bind { size_t sub_slot; size_t caller_idx; };
    std::vector<list_bind> list_bindings;
    while (offset < args.size()) {
      auto child = command_block(args, offset);
      offset += child.size();
      if (child.name() == custom_description_constant) continue;

      if (child.args_count() == 0) {
        const auto lname = child.name();
        const size_t sub_slot = sub->find_list(lname);
        if (sub_slot >= sub->lists.size())
          sys->raise_error(std::format("'execute' target '{}' has no list parameter '{}'", script_name, lname));
        for (const auto& b : list_bindings) if (b.sub_slot == sub_slot)
          sys->raise_error(std::format("'execute' list parameter '{}' bound more than once", lname));

        size_t caller_idx = scr->find_list(lname);
        if (caller_idx >= scr->lists.size()) {
          scr->lists.push_back({ sys->store_string(scr, lname), sub->lists[sub_slot].type });
          caller_idx = scr->lists.size() - 1;
        } else if (scr->lists[caller_idx].type.empty()) {
          scr->lists[caller_idx].type = sub->lists[sub_slot].type;
        } else if (!sub->lists[sub_slot].type.empty() && scr->lists[caller_idx].type != sub->lists[sub_slot].type) {
          sys->raise_error(std::format("'execute' list '{}' type mismatch: caller holds '{}', target '{}' expects '{}'",
            lname, scr->lists[caller_idx].type, script_name, sub->lists[sub_slot].type));
        }
        // Reject bindings to lists with a live iteration.
        if (caller_idx == ctx->list_index_upvalue ||
            std::find(ctx->iterated_lists.begin(), ctx->iterated_lists.end(), caller_idx) != ctx->iterated_lists.end())
          sys->raise_error(std::format("'execute' target '{}' cannot bind list '{}' while it is being iterated", script_name, lname));
        list_bindings.push_back({ sub_slot, caller_idx });
        continue;
      }

      if (child.args_count() != 1)
        sys->raise_error(std::format("'execute' argument '{}' must be of the form '{} = <value>'", child.name(), child.name()));
      provided.emplace_back(child.name(), command_block(child, 1));
    }

    // Only a bare ctx:saved:X or ctx:arg:X path enables scalar write-back.
    const auto inout_target = [](const command_block& v) -> std::optional<std::pair<bool, std::string_view>> {
      if (v.args_count() != 0 || v.size() != 1) return std::nullopt;
      const auto n = v.name();
      constexpr std::string_view sp = "ctx:saved:", ap = "ctx:arg:";
      std::string_view var; bool is_saved;
      if (n.starts_with(sp)) { var = n.substr(sp.size()); is_saved = true; }
      else if (n.starts_with(ap)) { var = n.substr(ap.size()); is_saved = false; }
      else return std::nullopt;
      if (var.empty() || var.find(':') != std::string_view::npos) return std::nullopt;  // direct slot only
      return std::make_pair(is_saved, var);
    };
    struct inout_bind { size_t sub_slot; bool is_saved; size_t caller_idx; };
    std::vector<inout_bind> scalar_inout;

    const size_t nargs = sub->args.size();
    size_t matched = 0;
    for (size_t slot = named_base; slot < nargs; ++slot) {
      const auto arg_name = sub->get_arg_name(slot);
      const auto expected = sub->args[slot].type;

      const command_block* value = nullptr;
      for (auto& [pname, pblock] : provided) if (pname == arg_name) { value = &pblock; break; }
      if (value == nullptr) sys->raise_error(std::format("'execute' target '{}' is missing argument '{}'", script_name, arg_name));
      matched += 1;

      const auto inout = inout_target(*value);

      {
        set_expected_type set(ctx, expected);
        sys->dispatch_node(ctx, scr, *value);
      }
      const auto top = ctx->top();
      if (inout) {
        // The result is written back, so the caller's slot needs the exact type; reading it may have converted.
        const auto [is_saved, var] = *inout;
        const auto slot_type = is_saved ? scr->saved[scr->find_saved(var)].type : scr->args[scr->find_arg(var)].type;
        if (slot_type != expected)
          sys->raise_error(std::format("'execute' in/out argument '{}' of '{}' must match type '{}' exactly, but '{}' is '{}'; pass an expression to pass it by value",
                                       arg_name, script_name, expected, var, slot_type));
      }
      if (top != expected) {
        // Use registered implicit conversions for by-value arguments.
        if (!sys->can_convert_implicitly(top, expected))
          sys->raise_error(std::format("'execute' argument '{}' of '{}' expects type '{}', got '{}'", arg_name, script_name, expected, top));
        sys->setup_type_conversion(ctx, scr, top, expected);
      }

      if (inout) {
        const auto [is_saved, var] = *inout;
        // The dispatch above read (and for ctx:arg, ensured the existence of) the caller slot.
        const size_t caller_idx = is_saved ? scr->find_saved(var) : scr->find_arg(var);
        scalar_inout.push_back({ slot, is_saved, caller_idx });
      }
    }
    if (matched != provided.size()) {
      for (size_t i = 0; i < provided.size(); ++i) {
        const auto pname = provided[i].first;
        for (size_t j = 0; j < i; ++j)
          if (provided[j].first == pname) sys->raise_error(std::format("'execute' argument '{}' of '{}' is given more than once", pname, script_name));
        bool known = false;
        for (size_t slot = named_base; slot < nargs && !known; ++slot) known = sub->get_arg_name(slot) == pname;
        if (!known) sys->raise_error(std::format("'execute' target '{}' has no argument '{}'", script_name, pname));
      }
    }

    const auto ret = sub->return_type;
    if (!type_is_void(ret) && type_is_void(ctx->expected_type))
      sys->raise_error(std::format("'execute' target '{}' returns '{}' but is used in an effect context", script_name, ret));

    // Bracket execute and its bindings with a list frame when needed.
    const size_t nlists = sub->lists.size();
    const auto swap_arg = [&](const list_bind& b) { return pack2(int32_t(nlists - b.sub_slot), int32_t(b.caller_idx)); };

    if (nlists > 0) scr->cmds.emplace_back(container::command(&internal::list_frame_enter, int64_t(nlists)));
    for (const auto& b : list_bindings) scr->cmds.emplace_back(container::command(&internal::swap_bound_list, swap_arg(b)));
    scr->cmds.emplace_back(container::command(&internal::execute_script, int64_t(reinterpret_cast<intptr_t>(sub))));
    // The callee's shape and signature as compiled here, checked at run time: the opcode holds only a
    // pointer to a container the caller does not own.
    {
      auto itr = std::find(scr->types.begin(), scr->types.end(), ret);
      if (itr == scr->types.end()) itr = scr->types.insert(itr, ret);
      const size_t shape_slot = scr->cmds.size();
      scr->cmds.emplace_back(container::command(&list_op_data,
        pack2(int32_t(internal::execute_shape(nargs, nlists)), int32_t(itr - scr->types.begin()))));
      scr->cmds.emplace_back(container::command(&list_op_data, internal::execute_signature(sub)));
      sys->record_data_slots(ctx, shape_slot, 2);
    }
    // Write bound scalars back from the retained argument frame.
    for (const auto& b : scalar_inout)
      scr->cmds.emplace_back(container::command(
        b.is_saved ? &internal::writeback_arg_to_saved : &internal::writeback_arg_to_arg,
        pack2(int32_t(b.sub_slot), int32_t(b.caller_idx))));
    for (const auto& b : list_bindings) scr->cmds.emplace_back(container::command(&internal::swap_bound_list, swap_arg(b)));
    if (nlists > 0) scr->cmds.emplace_back(container::command(&internal::list_frame_exit, int64_t(nlists)));

    // Add the callee's peaks above the caller frame that remains live.
    const size_t exec_base = ctx->stack_types.size() - nargs;
    if (exec_base + sub->max_stack > ctx->max_stack_depth) ctx->max_stack_depth = exec_base + sub->max_stack;
    if (sub->max_saved > ctx->max_child_saved) ctx->max_child_saved = sub->max_saved;
    if (sub->max_lists > ctx->max_child_lists) ctx->max_child_lists = sub->max_lists;
    if (sub->max_args > ctx->max_child_args) ctx->max_child_args = sub->max_args;

    for (size_t k = 0; k < nargs; ++k) ctx->pop();   // consume root (if any) + named arguments
    if (!type_is_void(ret)) ctx->push(ret);
    else ctx->push<ignore_value>();

    return args.size();
  });

  // Fixed-arity builtins with hand-written argument parsing: anything after the last argument is an error.
  const auto reject_extra_arguments = [](const system* sys, const command_block& args, size_t offset) {
    while (offset < args.size()) {
      const auto extra = command_block(args, offset);
      offset += extra.size();
      if (extra.name() == custom_description_constant) continue;
      sys->raise_error(std::format("Too many arguments for function '{}'", args.name()));
    }
  };

  RFI(internal::value_or)("value_or", {}, [reject_extra_arguments](emitter& e, const command_block& args, const std::vector<std::string> &) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    if (ctx->ftype != function_type::lvalue) sys->raise_error(std::format("'value_or' expected to be lvalue"));
    if (type_is_void(ctx->expected_type)) sys->raise_error(std::format("Could not use 'value_or' in this context, is it effect block?"));


    size_t offset = 1;
    do { 
      auto cb = command_block(args, offset);
      if (cb.name() == custom_description_constant) { offset += cb.size(); cb = command_block(args, offset); }
      offset += sys->parse_arg<0, 0, decltype(&internal::value_or)>(ctx, scr, cb, utils::type_name<bool>(), std::string_view(), {});
    } while (ctx->pop_while_ignore());

    auto else_branch = e.make_label();   // first arg false -> skip the second arg, take the default
    e.jump_to(basicf::condjump, else_branch);

    do {
      auto cb = command_block(args, offset);
      if (cb.name() == custom_description_constant) { offset += cb.size(); cb = command_block(args, offset); }
      offset += sys->parse_arg<1, 1, decltype(&internal::value_or)>(ctx, scr, cb, ctx->expected_type, std::string_view(), {});
    } while (ctx->pop_while_ignore());
    // Convert within each branch so it reaches the merge with the common type.
    sys->convert_top_to(ctx, scr, ctx->expected_type, "'value_or' value");
    const auto second_arg_value_type = ctx->top();
    auto end = e.make_label();
    e.jump_to(basicf::jump, end);
    e.bind(else_branch);

    ctx->pop();

    do { 
      auto cb = command_block(args, offset);
      if (cb.name() == custom_description_constant) { offset += cb.size(); cb = command_block(args, offset); }
      offset += sys->parse_arg<2, 2, decltype(&internal::value_or)>(ctx, scr, cb, second_arg_value_type, std::string_view(), {});
    } while (ctx->pop_while_ignore());
    if (!type_is_any_type(second_arg_value_type) && !type_is_any_object(second_arg_value_type) && ctx->top() != second_arg_value_type) {
      if (!sys->can_convert_implicitly(ctx->top(), second_arg_value_type))
        sys->raise_error(std::format("'value_or' default returns '{}', but its value returns '{}'", ctx->top(), second_arg_value_type));
      sys->setup_type_conversion(ctx, scr, ctx->top(), second_arg_value_type);
    }
    reject_extra_arguments(sys, args, offset);
    e.bind(end);

    // Return the common type from the branch compiler.
    ctx->pop();
    ctx->push(second_arg_value_type);

    return args.size();
  });
  
  const auto is_service_scope = [](const std::string_view type) {
    return type == utils::type_name<internal::thisarg>() || type == utils::type_name<internal::thisctx>() ||
           type == utils::type_name<internal::thisctxlist>();
  };

  RFI(internal::thisfn)("this", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    if (ctx->scope_stack.size() == 0) sys->raise_error(std::format("Function 'this' requires at least 1 element in scope_stack"));
    sys->push_basic_function(ctx, scr, basicf::pushthis, ctx->current_scope_index());
    ctx->push(ctx->current_scope_type());

    if (args.size() == 1) return args.size();

    ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
    sys->fold_block(ctx, scr, args, basicf::invalid);
    sys->scope_exit(ctx, scr, 1);

    return args.size();
  });
  
  RFI(internal::prevfn)("prev", {}, [is_service_scope](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    // `prev` walks the objects a script moved through; the service scopes `ctx`, `ctx:list` and
    // `ctx:arg` do not count.
    std::vector<size_t> visible;
    visible.reserve(ctx->scope_stack.size());
    for (const auto idx : ctx->scope_stack) if (!is_service_scope(ctx->stack_types[size_t(idx)])) visible.push_back(size_t(idx));
    if (visible.size() <= 1 + ctx->prev_chaining) sys->raise_error(std::format("Function 'prev' has no previous scope here"));

    // `prev_chaining` lets repeated `prev.prev` walk outward through the visible scopes.
    const size_t scope_index = visible[((visible.size()-1)-ctx->prev_chaining)-1];
    sys->push_basic_function(ctx, scr, basicf::pushprev, scope_index);
    ctx->push(ctx->stack_types[scope_index]);

    if (args.size() == 1) return args.size();

    change_chain_index cci(ctx);
    ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
    sys->fold_block(ctx, scr, args, basicf::invalid);
    sys->scope_exit(ctx, scr, 1);

    return args.size();
  });

  // Skip internal ctx/list scopes and return the nearest user-visible outer scope.
  RFI(internal::prevfn)("outer", {}, [is_service_scope](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    size_t fin_index = SIZE_MAX;
    for (auto itr = ctx->scope_stack.rbegin(); itr != ctx->scope_stack.rend(); ++itr) {
      const size_t idx = *itr;
      if (!is_service_scope(ctx->stack_types[idx])) {
        fin_index = idx;
        break;
      }
    }

    if (fin_index == SIZE_MAX) throw std::runtime_error(std::format("'outer' could not find any valuable scope in this context"));

    sys->push_basic_function(ctx, scr, basicf::pushprev, fin_index);
    ctx->push(ctx->stack_types[fin_index]);

    if (args.size() == 1) return args.size();

    // `prev` counts visible scopes only, so the service scopes `outer` skipped need no correction.
    ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
    sys->fold_block(ctx, scr, args, basicf::invalid);
    sys->scope_exit(ctx, scr, 1);

    return args.size();
  });

  // Equality is type-directed because script values can be bool, number, string, or object handles.
  const auto eqfn = [reject_extra_arguments](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto expected = utils::type_name<element_view>();
    size_t offset = 1;
    do { 
      auto cb = command_block(args, offset);
      if (cb.name() == custom_description_constant) { offset += cb.size(); cb = command_block(args, offset); }
      offset += sys->parse_arg<element_view>(ctx, scr, cb, 0, expected, std::string_view(), {});
    } while (ctx->pop_while_ignore());
    const auto first_type = ctx->top();

    do {
      auto cb = command_block(args, offset);
      if (cb.name() == custom_description_constant) { offset += cb.size(); cb = command_block(args, offset); }
      offset += sys->parse_arg<element_view>(ctx, scr, cb, 1, expected, std::string_view(), {});
    } while (ctx->pop_while_ignore());
    const auto second_type = ctx->top();
    reject_extra_arguments(sys, args, offset);

    if (type_is_bool(first_type) && type_is_bool(second_type)) {
      ADD_CMD(internal::raweqb)(sys, scr);
    } else if (type_is_integral(first_type) && type_is_integral(second_type)) {
      ADD_CMD(internal::raweqi)(sys, scr);
    } else if (type_is_floating_point(first_type) && type_is_floating_point(second_type)) {
      ADD_CMD(internal::raweqd)(sys, scr);
    } else if (type_is_integral(first_type) && type_is_floating_point(second_type)) {
      ADD_CMD(internal::raweqid)(sys, scr);
    } else if (type_is_floating_point(first_type) && type_is_integral(second_type)) {
      ADD_CMD(internal::raweqdi)(sys, scr);
    } else if ((type_is_bool(first_type) || type_is_fundamental(first_type)) && (type_is_bool(second_type) || type_is_fundamental(second_type))) {
      if (type_is_bool(first_type)) sys->setup_type_conversion<bool, double>(ctx, scr);
      if (type_is_integral(first_type)) sys->setup_type_conversion<int64_t, double>(ctx, scr);
      if (type_is_bool(second_type)) sys->setup_type_conversion<bool, double>(ctx, scr);
      if (type_is_integral(second_type)) sys->setup_type_conversion<int64_t, double>(ctx, scr);
      ADD_CMD(internal::raweqd)(sys, scr);
    } else if (type_is_string(first_type) && type_is_string(second_type)) {
      ADD_CMD(internal::raweqs)(sys, scr);
    } else {
      if (first_type != second_type) sys->raise_error(std::format("Could not make an equality check on different types '{}' and '{}'", first_type, second_type));
      ADD_CMD(internal::raweq)(sys, scr);
    }

    ctx->pop();
    ctx->pop();
    ctx->push<bool>();

    return args.size();
  };

  RFI(internal::raweq)("EQ", {}, [eqfn](emitter& e, const command_block& args, const std::vector<std::string>& func_args_names) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    return std::invoke(eqfn, e, args, func_args_names);
  });

  const operator_props op_specs = { 7, command_data::math_ftype::binary, command_data::associativity::left };
  ROI(internal::raweq)("==", op_specs, [eqfn](emitter& e, const command_block& args, const std::vector<std::string>& func_args_names) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    return std::invoke(eqfn, e, args, func_args_names);
  });

  RFI(internal::raweq)("NEQ", {}, [eqfn](emitter& e, const command_block& args, const std::vector<std::string>& func_args_names) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const size_t count = std::invoke(eqfn, e, args, func_args_names);
    e.emit(basicf::notfn, 0);
    return count;
  });

  ROI(internal::raweq)("!=", op_specs, [eqfn](emitter& e, const command_block& args, const std::vector<std::string>& func_args_names) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const size_t count = std::invoke(eqfn, e, args, func_args_names);
    e.emit(basicf::notfn, 0);
    return count;
  });

  // Find the first true condition and evaluate that block; the final block is the else branch.
  RFI(internal::selectfn)("select", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) -> size_t {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto exp = ctx->expected_type;
    if (type_is_string(exp) || type_is_object(exp)) sys->raise_error(std::format("Current language design makes 'select' meaningless in string and object blocks"));

    // Any value context needs a value on every path: an unconditional last block.
    const bool requires_at_least_one_value = !type_is_void(exp);

    auto end = e.make_label();   // a matched clause jumps past all the rest

    const auto kids = args.children();
    if (requires_at_least_one_value && kids.begin() == kids.end()) sys->raise_error("'select' used as a value needs at least one block");
    for (auto it = kids.begin(); it != kids.end(); ++it) {
      const auto block = *it;
      const bool last_block = it.is_last();

      const auto cond = block.find("condition");
      const system::condition_claim claim(ctx->consumed_conditions, cond);   // the clause's guard, evaluated here
      if (requires_at_least_one_value && !last_block && cond.empty()) sys->raise_error(std::format("Each script block in 'select' except last one requires 'condition'"));
      if (requires_at_least_one_value && last_block && !cond.empty()) sys->raise_error(std::format("Last script block in 'select' must not contain 'condition'"));

      const bool has_cond = !cond.empty();
      if (has_cond) sys->dispatch_node(ctx, scr, cond, "AND");
      e.guarded_clause(end, has_cond, [&]{
        const size_t before = ctx->stack_types.size();
        sys->dispatch_node(ctx, scr, block);
        if (type_is_void(exp)) ctx->drop_ignore_above(before);
        else if (ctx->is_ignore()) sys->raise_error(std::format("Block in 'select' function returns 'ignore_value'"));
        else sys->convert_top_to(ctx, scr, exp, std::format("Block '{}' in 'select'", block.name()));
      });

      if (!type_is_void(exp)) ctx->pop();
    }

    if (!type_is_void(exp)) ctx->push(exp);

    e.bind(end);

    return args.size();
  });
  
  // Evaluate blocks while each condition is true; the first false condition exits.
  RFI(internal::selectfn)("sequence", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto exp = ctx->expected_type;
    if (type_is_string(exp) || type_is_object(exp)) sys->raise_error(std::format("Current language design makes 'sequence' meaningless in string and object blocks"));

    const bool exp_is_void = type_is_void(exp);
    const bool exp_is_bool = type_is_bool(exp);
    const bool exp_is_fund = type_is_fundamental(exp);

    const bool exp_is_int = exp_is_fund && type_is_integral(exp);
    if (!exp_is_void) {
      if (exp_is_bool) sys->push_basic_function(ctx, scr, basicf::pushbool, true);
      else if (exp_is_int) sys->push_basic_function(ctx, scr, basicf::pushint, 0);   // used to be a double, rejected in an integer block
      else if (exp_is_fund) sys->push_basic_function(ctx, scr, basicf::pushvalue, std::bit_cast<int64_t>(0.0));
    }

    auto end = e.make_label();   // a failed condition jumps out of the whole sequence

    for (const auto& block : args.children()) {
      const auto cond = block.find("condition");
      if (cond.empty()) sys->raise_error(std::format("Each script block in 'sequence' requires 'condition'"));
      const system::condition_claim claim(ctx->consumed_conditions, cond);   // the clause's guard, evaluated here

      sys->dispatch_node(ctx, scr, cond, "AND"); // condition would generate a description
      e.jump_to(basicf::condjump, end);

      const size_t before = ctx->stack_types.size();
      sys->dispatch_node(ctx, scr, block);
      if (exp_is_void) ctx->drop_ignore_above(before);
      else if (ctx->is_ignore()) sys->raise_error(std::format("Block in 'sequence' function returns 'ignore_value'"));

      if (exp_is_bool) {
        if (ctx->is<int64_t>()) sys->setup_type_conversion<int64_t, bool>(ctx, scr);
        if (ctx->is<double>()) sys->setup_type_conversion<double, bool>(ctx, scr);
        sys->push_basic_function(ctx, scr, basicf::andbin, 0);
      }

      if (exp_is_int) {
        sys->convert_top_to(ctx, scr, exp, std::format("Block '{}' in 'sequence'", block.name()));
        sys->push_basic_function(ctx, scr, basicf::sumi, 0);
      } else if (exp_is_fund) {
        sys->convert_top_to_number(ctx, scr, std::format("Block '{}' in 'sequence'", block.name()));
        sys->push_basic_function(ctx, scr, basicf::sum, 0);
      }
    }

    e.bind(end);

    return args.size();
  });

  RFI(internal::switchfn)("switch", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto exp = ctx->expected_type;
    const bool exp_is_void = type_is_void(exp);

    auto emit_value = [&](const command_block& value_node) {
      if (value_node.empty()) sys->raise_error("'switch' case requires 'value'");
      if (value_node.args_count() != 1) sys->raise_error(std::format("'switch' value '{}' must contain exactly one expression", value_node.name()));
      const auto value_expr = command_block(value_node, 1);
      sys->dispatch_node(ctx, scr, value_expr);
    };

    const auto switch_value_node = args.find("value");
    if (switch_value_node.empty()) sys->raise_error("'switch' requires top-level 'value'");

    size_t switch_index = 0;
    std::string_view switch_type;
    {
      set_expected_type set(ctx, utils::type_name<element_view>());
      const size_t before = ctx->stack_types.size();
      emit_value(switch_value_node);
      if (before >= ctx->stack_types.size()) sys->raise_error("'switch' top-level 'value' does not produce a value");
      switch_index = ctx->stack_types.size() - 1;
      switch_type = ctx->top();
    }
    if (type_is_bool(switch_type) || type_is_void(switch_type) || type_is_ignore(switch_type))
      sys->raise_error(std::format("'switch' cannot compare values of type '{}'", switch_type));

    // `switch` is sugar for a `select` whose conditions are `value == case value`: the switch value is
    // a temporary operand, not a scope.
    auto end = e.make_label();
    bool has_case = false;
    bool has_default = false;

    // Runs a case body and brings its value to the switch's type: the expected one, or that of the first
    // case where any type will do.
    std::string_view result_type = exp;
    const auto emit_case_body = [&](const command_block& curblock) {
      const size_t before_case = ctx->stack_types.size();
      sys->dispatch_node(ctx, scr, curblock);
      if (exp_is_void) ctx->drop_ignore_above(before_case);
      else {
        if (ctx->is_ignore()) sys->raise_error(std::format("'switch' case '{}' returns 'ignore_value'", curblock.name()));
        if (type_is_any_type(result_type)) result_type = ctx->top();
        sys->convert_top_to(ctx, scr, result_type, std::format("'switch' case '{}'", curblock.name()));
        ctx->pop();
      }
    };

    size_t offset = 1;
    while (offset < args.size()) {
      const auto curblock = command_block(args, offset);
      offset += curblock.size();
      if (curblock.name() == "value" || curblock.name() == custom_description_constant) continue;
      if (has_default) sys->raise_error("'switch' default case (the one without 'value') must be the last case");

      const auto case_value_node = curblock.find("value");
      if (case_value_node.empty()) {
        // The default case: reached only when no case before it matched.
        has_default = true;
        emit_case_body(curblock);
        continue;
      }
      has_case = true;

      {
        set_expected_type set(ctx, switch_type);
        const size_t before = ctx->stack_types.size();
        emit_value(case_value_node);
        if (before >= ctx->stack_types.size()) sys->raise_error("'switch' case 'value' does not produce a value");
        if (ctx->top() != switch_type)
          sys->raise_error(std::format("'switch' top-level value has type '{}', but case value '{}' returns '{}'", switch_type, case_value_node.name(), ctx->top()));
      }

      const size_t case_index = ctx->stack_types.size() - 1;
      sys->push_basic_function(ctx, scr, basicf::cmpeq2, pack2(int32_t(switch_index), int32_t(case_index)));

      auto next_case = e.make_label();
      e.jump_to(basicf::condjump, next_case);

      sys->push_basic_function(ctx, scr, basicf::erase, case_index);
      ctx->erase(case_index);

      emit_case_body(curblock);

      e.jump_to(basicf::jump, end);
      e.bind(next_case);
      sys->push_basic_function(ctx, scr, basicf::erase, case_index);
    }

    if (!has_case) sys->raise_error("'switch' requires at least one case block with 'value'");
    if (!has_default && !exp_is_void) add_builtin(scr, { .fp = &switch_no_match, .type = call_kind::trap });

    e.bind(end);
    sys->push_basic_function(ctx, scr, basicf::erase, int64_t(switch_index));
    ctx->erase(switch_index);
    if (!exp_is_void) ctx->push(result_type);

    return args.size();
  });

  RFI(internal::rawmoreeq)("MOREEQ");
  RFI(internal::rawlesseq)("LESSEQ");
  RFI(internal::rawmore)("MORE");
  RFI(internal::rawless)("LESS");

  RFI(internal::chance)("chance", {}, [](emitter& e, const command_block&, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto val = ctx->gen_value();
    sys->push_basic_function(ctx, scr, basicf::chance, std::bit_cast<int64_t>(val));
    return 0;
  });

  RFI(internal::randomfn)("random", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto exp = ctx->expected_type;

    const bool is_void = type_is_void(exp);
    {
      const auto kids = args.children();
      if (!is_void && kids.begin() == kids.end()) sys->raise_error("'random' used as a value needs at least one weighted block");
    }

    auto end = e.make_label();   // a chosen weighted branch jumps past the rest
    const auto val = ctx->gen_value();
    const size_t chance_index = sys->push_basic_function(ctx, scr, basicf::chance, std::bit_cast<int64_t>(val));
    if (chance_index > INT32_MAX) sys->raise_error("wtf");
    const size_t stack_index = ctx->stack_types.size() - 1;
    size_t weight_count = 0;

    {
      for (const auto& curblock : args.children()) {
        const auto wnode = curblock.find("weight");
        if (wnode.empty()) sys->raise_error(std::format("'random' node requires all of nodes to have node 'weight'"));

        set_expected_type set(ctx, utils::type_name<script_float_t>());
        const auto start = sys->begin_description(ctx, scr, wnode);
        sys->fold_block(ctx, scr, wnode, basicf::ADD);
        const auto cd = wnode.find(custom_description_constant);
        sys->setup_block_description(ctx, scr, wnode.name(), sys->static_string_arg(cd, custom_description_constant), start);

        if (ctx->stack_types.size() != stack_index + weight_count + 2)
          sys->raise_error("'random' weight must produce one value");
        sys->convert_top_to(ctx, scr, utils::type_name<script_float_t>(), "'random' weight");
        add_builtin(scr, { .fp = &check_random_weight, .type = call_kind::in_place, .operands = 1, .pushes = true });
        ++weight_count;
      }
    }

    add_builtin(scr, { .fp = &prepare_random_weights, .type = call_kind::draw }, pack2(int32_t(stack_index), int32_t(weight_count)));
    ctx->stack_types[stack_index] = utils::type_name<script_int_t>();

    std::string_view value_type = exp;

    size_t counter = 0;
    for (const auto& curblock : args.children()) {
      add_builtin(scr, { .fp = &matches_random_branch, .type = call_kind::draw, .pushes = true }, pack2(int32_t(stack_index), int32_t(counter++)));
      ctx->push<bool>();
      e.guarded_clause(end, true, [&]{
        const size_t stack_size = ctx->stack_types.size();
        const auto start = sys->begin_description(ctx, scr, curblock);
        sys->fold_block(ctx, scr, curblock, basicf::invalid);
        const auto cd = curblock.find(custom_description_constant);
        sys->setup_block_description(ctx, scr, curblock.name(), sys->static_string_arg(cd, custom_description_constant), start);
        if (is_void) ctx->drop_ignore_above(stack_size);
        else {
          if (stack_size == ctx->stack_types.size()) sys->raise_error(std::format("'{}' produces no value on stack", curblock.name()));
          sys->convert_top_to(ctx, scr, value_type, std::format("'random' node '{}'", curblock.name()));
          if (value_type != ctx->top()) sys->raise_error(std::format("'random' node expects all of values to be same type, expected type '{}', but got '{}'", value_type, ctx->top()));
          ctx->pop();
        }
      });
    }

    e.bind(end);

    // Erase temporary weights from the highest stack index down to keep lower indexes valid.
    for (size_t i = weight_count; i > 0; --i) {
      const size_t id = stack_index + i;
      sys->push_basic_function(ctx, scr, basicf::erase, id);
      ctx->erase(id);
    }
    sys->push_basic_function(ctx, scr, basicf::erase, stack_index);
    ctx->erase(stack_index);

    if (!is_void) ctx->push(value_type);

    return args.size();
  });

  RFI(internal::ctx)("ctx", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const size_t ctx_cmd = scr->cmds.size();
    sys->push_basic_function(ctx, scr, basicf::context, 0);
    if (args.size() == 1) return args.size();
    
    const int64_t ctx_slot = int64_t(ctx->stack_types.size()) - 1;
    ctx->scope_stack.push_back(size_t(ctx_slot));
    sys->fold_block(ctx, scr, args, basicf::invalid);
    sys->scope_exit(ctx, scr, 1);

    // Record the unused context scope for the optimizer. The emitted sequence runs as-is.
    const size_t unwind = scr->cmds.size() - 1;
    if (unwind > ctx_cmd + 1 && find_basicf_by_fp(scr->cmds[unwind].fp) == basicf::erase) {
      size_t reads = 0;
      bool only_reads_and_fallthrough = true;
      for (size_t i = ctx_cmd + 1; i < unwind && only_reads_and_fallthrough; ++i) {
        switch (find_basicf_by_fp(scr->cmds[i].fp)) {
          case basicf::pushctxvalue:
          case basicf::pushargvalue:
          case basicf::pushlist:
            ++reads;
            break;
          // Skip the description jump when identifying the dead scope shape.
          case basicf::jump:
            only_reads_and_fallthrough = size_t(scr->cmds[i].arg) == i + 1;
            break;
          default:
            only_reads_and_fallthrough = false;
            break;
        }
      }
      if (only_reads_and_fallthrough && reads == 1) sys->record_dead_context_push(ctx, ctx_cmd, unwind, ctx_slot);
    }

    return args.size();
  });

  RFI(internal::loadctx)("saved", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto child = command_block(args, 1);
    if (child.empty() || child.args_count() != 0 || child.size() != 1) sys->raise_error(std::format("'ctx:load' expects a string as the only argument"));

    const auto nextblock = command_block(args, 1 + child.size());

    size_t index = scr->find_saved(child.name());
    if (index >= scr->saved.size()) {
      sys->raise_error(std::format("Trying to load unsaved value '{}'", child.name()));
    } else {
      // Allow registered conversions on saved reads.
      if (!type_is_any_type(ctx->expected_type) && nextblock.empty() &&
          scr->saved[index].type != ctx->expected_type &&
          !sys->can_convert_implicitly(scr->saved[index].type, ctx->expected_type))
        sys->raise_error(std::format("Saved value type '{}' cannot be used where '{}' is expected", scr->saved[index].type, ctx->expected_type));
    }

    sys->push_basic_function(ctx, scr, basicf::pushctxvalue, index);
    if (nextblock.empty()) return args.size();

    const scope_type_inference inference(ctx);
    ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
    // Dispatch the next scope-path element itself before its children.
    sys->dispatch_node(ctx, scr, nextblock);
    sys->scope_exit(ctx, scr, 1);

    return args.size();
  });

  RFI(internal::ctx_save)("ctx_save", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    size_t offset = 1;
    while (offset < args.size()) {
      const auto child = command_block(args, offset);
      offset += child.size();

      if (child.args_count() != 1) sys->raise_error("'ctx:save' requires block with [key] = [value] pairs");

      set_expected_type set(ctx, utils::type_name<element_view>());
      const auto childchild = command_block(child, 1);
      const auto start = sys->begin_description(ctx, scr, child);
      sys->dispatch_node(ctx, scr, childchild);

      const auto top = ctx->top();
      if (ctx->is_ignore()) sys->raise_error(std::format("Saved value '{}' has no value", child.name()));
      sys->setup_block_description(ctx, scr, child.name(), std::string_view(), start, container::description_node_kind::argument);

      size_t index = scr->find_saved(child.name());
      if (index >= scr->saved.size()) {
        scr->saved.push_back({ sys->store_string(scr, child.name()), top });
        index = scr->saved.size()-1;
      } else {
        scr->saved[index].type = sys->slot_value_type(ctx, scr, scr->saved[index].type, top, true, std::format("Saved value '{}'", child.name()));
      }

      sys->push_basic_function(ctx, scr, basicf::savectxrvalue, index);
    }

    ctx->push<ignore_value>();

    return args.size();
  });

  RFI(internal::ctx_save_as)("ctx_save_as", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto child = command_block(args, 1);
    if (child.empty() || child.size() > 1) sys->raise_error("'ctx:save_as' expects string as the only argument");

    if (ctx->scope_stack.size() < 1) throw std::runtime_error(std::format("Context does not contain scope to save!"));
    const size_t scope_index = ctx->scope_stack[ctx->scope_stack.size() - 1];
    const auto type = ctx->stack_types[scope_index];
    size_t index = scr->find_saved(child.name());
    if (index >= scr->saved.size()) {
      scr->saved.push_back({ sys->store_string(scr, child.name()), type });
      index = scr->saved.size()-1;
    } else {
      scr->saved[index].type = sys->slot_value_type(ctx, scr, scr->saved[index].type, type, false, std::format("Saved value '{}'", child.name()));
    }

    sys->push_basic_function(ctx, scr, basicf::savectxlvalue, pack2(scope_index, index));
    ctx->push<ignore_value>();

    return args.size();
  });

  RFI(internal::arg)("arg", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto child = command_block(args, 1);
    if (child.empty() || child.size() > 1) sys->raise_error("'arg:get' expects string as the only argument");

    auto exp_value = ctx->expected_type;

    const auto nextblock = command_block(args, 1 + child.size());
    if (!nextblock.empty()) exp_value = utils::type_name<element_view>();

    size_t index = scr->find_arg(child.name());
    if (index >= scr->args.size()) {
      scr->args.push_back({ sys->store_string(scr, child.name()), exp_value });
      index = scr->args.size()-1;
    } else {
      if (type_is_bool(scr->args[index].type) || type_is_fundamental(scr->args[index].type) || type_is_string(scr->args[index].type)) {
        if (!nextblock.empty()) sys->raise_error(std::format("Could not use argument '{}' as lvalue, type is '{}'", child.name(), scr->args[index].type));
      }

      exp_value = scr->args[index].type;
    }

    if (index >= context::script_arguments_size) sys->raise_error(std::format("Maximum arguments count is {}", context::script_arguments_size));

    sys->push_basic_function(ctx, scr, basicf::pushargvalue, index);
    if (!nextblock.empty()) {
      const scope_type_inference inference(ctx);
      ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
      sys->dispatch_node(ctx, scr, nextblock);
      sys->scope_exit(ctx, scr, 1);

      if (!ctx->scope_type_upvalue.empty() && exp_value == utils::type_name<element_view>()) {
        scr->args[index].type = ctx->scope_type_upvalue;
      }
    }

    return args.size();
  });

  RFI(internal::ctx_set)("ctx_set", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    size_t offset = 1;
    while (offset < args.size()) {
      const auto child = command_block(args, offset);
      offset += child.size();

      if (child.args_count() != 1) sys->raise_error("'arg:set' requires block with [key] = [value] pairs");

      set_expected_type set(ctx, utils::type_name<element_view>());
      const auto childchild = command_block(child, 1);
      const auto start = sys->begin_description(ctx, scr, child);
      sys->dispatch_node(ctx, scr, childchild);

      const auto top = ctx->top();
      if (ctx->is_ignore()) sys->raise_error(std::format("Argument '{}' has no value", child.name()));
      sys->setup_block_description(ctx, scr, child.name(), std::string_view(), start, container::description_node_kind::argument);

      // Reuse a matching argument slot before declaring one.
      size_t index = scr->find_arg(child.name());
      if (index >= scr->args.size()) {
        scr->args.push_back({ sys->store_string(scr, child.name()), top });
        index = scr->args.size()-1;
      } else {
        scr->args[index].type = sys->slot_value_type(ctx, scr, scr->args[index].type, top, true, std::format("Argument '{}'", child.name()));
      }

      sys->push_basic_function(ctx, scr, basicf::setargrvalue, index);
    }

    ctx->push<ignore_value>();

    return args.size();
  });

  RFI(internal::ctx_set_as)("ctx_set_as", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto child = command_block(args, 1);
    if (child.empty() || child.size() > 1) sys->raise_error("'ctx:save_as' expects string as the only argument");

    if (ctx->scope_stack.size() < 1) throw std::runtime_error(std::format("Context does not contain scope to save!"));
    const size_t scope_index = ctx->scope_stack[ctx->scope_stack.size() - 1];
    const auto type = ctx->stack_types[scope_index];
    // Look up this name in the argument table.
    size_t index = scr->find_arg(child.name());
    if (index >= scr->args.size()) {
      scr->args.push_back({ sys->store_string(scr, child.name()), type });
      index = scr->args.size() - 1;
    } else {
      scr->args[index].type = sys->slot_value_type(ctx, scr, scr->args[index].type, type, false, std::format("Argument '{}'", child.name()));
    }
    if (index >= context::script_arguments_size) sys->raise_error(std::format("Maximum arguments count is {}", context::script_arguments_size));

    sys->push_basic_function(ctx, scr, basicf::setarglvalue, pack2(scope_index, index));
    ctx->push<ignore_value>();

    return args.size();
  });

  RFI(internal::list)("list", {}, [](emitter& e, const command_block& args, const std::vector<std::string>&) {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    const auto child = command_block(args, 1);
    if (child.empty() || child.size() > 1) sys->raise_error("'ctx:list' expects string as the only argument");

    size_t index = scr->find_list(child.name());
    if (index >= scr->lists.size()) {
      scr->lists.push_back({ sys->store_string(scr, child.name()), std::string_view() });
      index = scr->lists.size()-1;
    } else {}

    const bool iterated = std::find(ctx->iterated_lists.begin(), ctx->iterated_lists.end(), index) != ctx->iterated_lists.end();
    const auto reject_if_iterated = [&](const std::string_view what) {
      if (iterated) sys->raise_error(std::format("List '{}' cannot be changed by '{}' inside its own pipeline", child.name(), what));
    };

    const size_t start = ctx->stack_types.size();

    sys->push_basic_function(ctx, scr, basicf::pushlist, index);
    if (ctx->ftype != function_type::lvalue) sys->raise_error(std::format("Trying to use function 'list' as rvalue"));

    const auto nextblock = command_block(args, 1 + child.size());

    const auto op_kind = [](const std::string_view name) -> std::optional<container::list_pipeline_kind> {
      using k = container::list_pipeline_kind;
      if (name == "add_to") return k::add_to;
      if (name == "clear") return k::clear;
      if (name == "filter") return k::filter;
      if (name == "map") return k::map;
      if (name == "count") return k::count;
      if (name == "empty") return k::empty;
      if (name == "any") return k::any;
      if (name == "all") return k::all;
      if (name == "none") return k::none;
      if (name == "count_if") return k::count_if;
      if (name == "sum") return k::sum;
      if (name == "min") return k::min;
      if (name == "max") return k::max;
      if (name == "average") return k::average;
      if (name == "first") return k::first;
      if (name == "last") return k::last;
      return std::nullopt;
    };

    bool is_pipeline = false;
    if (!nextblock.empty()) {
      bool has_pipeline_op = false;
      bool has_non_pipeline_op = false;
      for (const auto& op : nextblock.children()) {
        if (op.name() == custom_description_constant) continue;
        const bool is_default = op.name() == "default";
        const bool is_op = op_kind(op.name()).has_value();
        has_pipeline_op = has_pipeline_op || is_op;
        has_non_pipeline_op = has_non_pipeline_op || (!is_op && !is_default);
      }
      is_pipeline = has_pipeline_op && !has_non_pipeline_op;
    }

    if (is_pipeline) {
      const auto requires_default = [](const container::list_pipeline_kind kind) {
        using k = container::list_pipeline_kind;
        return kind == k::first || kind == k::last || kind == k::min || kind == k::max || kind == k::average;
      };
      const auto is_reducer = [](const container::list_pipeline_kind kind) {
        using k = container::list_pipeline_kind;
        return kind == k::count || kind == k::empty || kind == k::any || kind == k::all || kind == k::none ||
               kind == k::count_if || kind == k::sum || kind == k::min || kind == k::max || kind == k::average ||
               kind == k::first || kind == k::last;
      };
      const auto has_value_callback = [](const container::list_pipeline_kind kind) {
        using k = container::list_pipeline_kind;
        return kind == k::filter || kind == k::map || kind == k::any || kind == k::all || kind == k::none ||
               kind == k::count_if || kind == k::sum || kind == k::min || kind == k::max || kind == k::average ||
               kind == k::first || kind == k::last;
      };
      const auto callback_expected = [](const container::list_pipeline_kind kind) {
        using k = container::list_pipeline_kind;
        if (kind == k::map) return utils::type_name<any_stack>();
        if (kind == k::sum || kind == k::min || kind == k::max || kind == k::average) return utils::type_name<script_float_t>();
        return utils::type_name<bool>();
      };

      auto direct_body = [](const command_block& op) {
        return op.size() > 1 ? command_block(op, 1) : command_block();
      };

      auto compile_value_section = [&](const command_block& body, const std::string_view expected) {
        const size_t section_start = scr->cmds.size();
        if (body.empty()) sys->raise_error("List pipeline operation requires a script body");

        const size_t before = ctx->stack_types.size();
        const auto prev_scope_upvalue = ctx->scope_type_upvalue;
        ctx->scope_type_upvalue = std::string_view();
        const auto input_type = scr->lists[index].type.empty() ? utils::type_name<element_view>() : scr->lists[index].type;
        ctx->push(input_type);
        ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
        {
          // Mark the live list so callbacks cannot mutate it.
          push_list_index_upvalue pliu(ctx, index);
          struct iterating {
            std::vector<size_t>& lists;
            iterating(std::vector<size_t>& lists, const size_t index) : lists(lists) { lists.push_back(index); }
            ~iterating() { lists.pop_back(); }
          } it(ctx->iterated_lists, index);
          set_expected_type set(ctx, expected);
          sys->dispatch_node(ctx, scr, body);
        }
        sys->scope_exit(ctx, scr, 1);

        if (ctx->stack_types.size() <= before) sys->raise_error(std::format("List pipeline body '{}' produced no value", body.name()));
        // Widen integer elements for floating-point list operations.
        if (!type_is_any_type(expected) && ctx->top() != expected && sys->can_convert_implicitly(ctx->top(), expected))
          sys->setup_type_conversion(ctx, scr, ctx->top(), expected);
        const auto result_type = ctx->top();
        if (!type_is_any_type(expected) && result_type != expected) sys->raise_error(std::format("List pipeline body '{}' expected '{}', got '{}'", body.name(), expected, result_type));
        ctx->pop();

        if (scr->lists[index].type.empty() && !ctx->scope_type_upvalue.empty()) scr->lists[index].type = ctx->scope_type_upvalue;
        ctx->scope_type_upvalue = prev_scope_upvalue;
        return std::make_tuple(section_start, scr->cmds.size(), result_type);
      };

      auto compile_default_section = [&](const command_block& body, const std::string_view expected) {
        const size_t section_start = scr->cmds.size();
        if (body.empty()) sys->raise_error("'default' requires a script body");
        bool pushed_outer_scope = false;
        if (!ctx->scope_stack.empty()) {
          const auto& curtype = ctx->current_scope_type();
          if (curtype == utils::type_name<internal::thisarg>() ||
              curtype == utils::type_name<internal::thisctx>() ||
              curtype == utils::type_name<internal::thisctxlist>()) {
            for (auto itr = ctx->scope_stack.rbegin(); itr != ctx->scope_stack.rend(); ++itr) {
              const auto& type = ctx->stack_types[*itr];
              if (type != utils::type_name<internal::thisarg>() &&
                  type != utils::type_name<internal::thisctx>() &&
                  type != utils::type_name<internal::thisctxlist>()) {
                ctx->scope_stack.push_back(*itr);
                pushed_outer_scope = true;
                break;
              }
            }
          }
        }
        {
          set_expected_type set(ctx, expected);
          sys->dispatch_node(ctx, scr, body);
        }
        if (pushed_outer_scope) ctx->scope_stack.pop_back();
        if (ctx->stack_types.size() <= start) sys->raise_error("'default' produced no value");
        const auto result_type = ctx->top();
        if (!type_is_any_type(expected) && result_type != expected) sys->raise_error(std::format("'default' expected '{}', got '{}'", expected, result_type));
        ctx->pop();
        return std::make_tuple(section_start, scr->cmds.size(), result_type);
      };

      bool reduced = false;
      size_t offset = 1;
      while (offset < nextblock.size()) {
        const auto op = command_block(nextblock, offset);
        offset += op.size();
        if (op.name() == custom_description_constant) continue;
        if (op.name() == "default") sys->raise_error("'default' must immediately follow first/last/min/max/average");
        if (reduced) sys->raise_error(std::format("List reducer must be the last significant operation, found '{}'", op.name()));

        const auto maybe_kind = op_kind(op.name());
        if (!maybe_kind) sys->raise_error(std::format("Unknown list pipeline operation '{}'", op.name()));
        const auto kind = *maybe_kind;
        if (kind == container::list_pipeline_kind::add_to || kind == container::list_pipeline_kind::clear ||
            kind == container::list_pipeline_kind::filter || kind == container::list_pipeline_kind::map) reject_if_iterated(op.name());

        command_block default_body;
        if (requires_default(kind)) {
          if (offset >= nextblock.size()) sys->raise_error(std::format("List operation '{}' requires 'default' immediately after it", op.name()));
          const auto def = command_block(nextblock, offset);
          if (def.name() != "default") sys->raise_error(std::format("List operation '{}' requires 'default' immediately after it", op.name()));
          default_body = direct_body(def);
          offset += def.size();
        }

        // Backpatch three metadata slots with opcode-relative bounds and the input type at this op.
        auto input_type_at_op = scr->lists[index].type;
        const auto op_node = sys->begin_description(ctx, scr, op);
        const size_t op_cmd = scr->cmds.size();
        scr->cmds.emplace_back(container::command(&list_pipeline, pack2(int32_t(kind), int32_t(index))));
        scr->cmds.emplace_back(container::command(&list_op_data, int64_t(0)));  // [op+1] value range
        scr->cmds.emplace_back(container::command(&list_op_data, int64_t(0)));  // [op+2] default_start + end
        scr->cmds.emplace_back(container::command(&list_op_data, int64_t(0)));  // [op+3] input_type index into scr->types
        sys->record_data_slots(ctx, op_cmd + 1, 3);
        size_t value_start = 0, value_end = 0, default_start = 0;  // absolute cmd indices; 0 == section absent

        if (kind == container::list_pipeline_kind::add_to) {
          const auto [s, en, result_type] = compile_default_section(direct_body(op), utils::type_name<any_stack>());
          default_start = s;  // default_end is always the resume point `end`
          if (type_is_ignore(result_type) || type_is_void(result_type)) sys->raise_error(std::format("List operation '{}' cannot add '{}'", op.name(), result_type));
          if (scr->lists[index].type.empty()) scr->lists[index].type = result_type;
          else if (scr->lists[index].type != result_type) sys->raise_error(std::format("List '{}' expects '{}', got '{}'", child.name(), scr->lists[index].type, result_type));
          input_type_at_op = scr->lists[index].type;
        } else if (has_value_callback(kind)) {
          const auto [s, en, result_type] = compile_value_section(direct_body(op), callback_expected(kind));
          value_start = s; value_end = en;
          if (input_type_at_op.empty()) input_type_at_op = scr->lists[index].type;
          if (kind == container::list_pipeline_kind::map) {
            if (type_is_ignore(result_type) || type_is_void(result_type)) sys->raise_error(std::format("List operation '{}' cannot map to '{}'", op.name(), result_type));
            scr->lists[index].type = result_type;
          }
        }

        if (requires_default(kind)) {
          const auto expected = (kind == container::list_pipeline_kind::min || kind == container::list_pipeline_kind::max || kind == container::list_pipeline_kind::average)
            ? utils::type_name<script_float_t>()
            : (scr->lists[index].type.empty() ? utils::type_name<any_stack>() : scr->lists[index].type);
          const auto default_node = sys->begin_description(ctx, scr, default_body);
          const auto [s, en, result_type] = compile_default_section(default_body, expected);
          ctx->push(result_type);
          sys->setup_block_description(ctx, scr, "default", std::string_view(), default_node, container::description_node_kind::argument);
          ctx->pop();
          default_start = s;  // default_end == end
        }

        const size_t end_abs = scr->cmds.size();
        scr->cmds[op_cmd + 1].arg = pack2(int32_t(value_start ? value_start - op_cmd : 0), int32_t(value_end ? value_end - op_cmd : 0));
        scr->cmds[op_cmd + 2].arg = pack2(int32_t(default_start ? default_start - op_cmd : 0), int32_t(end_abs - op_cmd));
        // Record the relative section fields for command relocation.
        sys->record_cmd_index(ctx, op_cmd + 1, 1, op_cmd, true);
        sys->record_cmd_index(ctx, op_cmd + 1, 2, op_cmd, true);
        sys->record_cmd_index(ctx, op_cmd + 2, 1, op_cmd, true);
        sys->record_cmd_index(ctx, op_cmd + 2, 2, op_cmd, false);
        if (type_is_any_type(input_type_at_op)) scr->cmds[op_cmd + 3].arg = -1;
        else if (!input_type_at_op.empty()) {
          // 1-based index into scr->types; 0 means "the list's own type".
          auto itr = std::find(scr->types.begin(), scr->types.end(), input_type_at_op);
          if (itr == scr->types.end()) itr = scr->types.insert(itr, input_type_at_op);
          scr->cmds[op_cmd + 3].arg = int64_t(itr - scr->types.begin()) + 1;
        }

        if (kind == container::list_pipeline_kind::filter || kind == container::list_pipeline_kind::map || kind == container::list_pipeline_kind::clear) {
          // no stack value
        } else if (kind == container::list_pipeline_kind::count || kind == container::list_pipeline_kind::count_if || kind == container::list_pipeline_kind::sum ||
                   kind == container::list_pipeline_kind::min || kind == container::list_pipeline_kind::max || kind == container::list_pipeline_kind::average) {
          ctx->push<double>();
        } else if (kind == container::list_pipeline_kind::empty || kind == container::list_pipeline_kind::any || kind == container::list_pipeline_kind::all || kind == container::list_pipeline_kind::none) {
          ctx->push<bool>();
        } else if (kind == container::list_pipeline_kind::first || kind == container::list_pipeline_kind::last) {
          ctx->push(scr->lists[index].type.empty() ? utils::type_name<any_stack>() : scr->lists[index].type);
        }
        sys->setup_block_description(ctx, scr, op.name(), std::string_view(), op_node, has_value_callback(kind) ? container::description_node_kind::iterator : container::description_node_kind::function);

        reduced = is_reducer(kind);
      }

      sys->push_basic_function(ctx, scr, basicf::erase, start);
      ctx->erase(start);
      if (!reduced) ctx->push<ignore_value>();
      return args.size();
    }

    // add_to / remove_from / is_in; conservatively all of them, since they share one scope.
    reject_if_iterated(nextblock.name());
    push_list_index_upvalue pliu(ctx, index);
    ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
    auto expected = scr->lists[index].type;
    const auto type_check = scr->cmds.size();
    scr->cmds.emplace_back(&internal::check_native_list_type, pack2(int32_t(index), -1));
    sys->dispatch_node(ctx, scr, nextblock);
    if (expected.empty()) expected = scr->lists[index].type;
    if (!expected.empty()) {
      auto type = std::find(scr->types.begin(), scr->types.end(), expected);
      if (type == scr->types.end()) type = scr->types.insert(type, expected);
      scr->cmds[type_check].arg = pack2(int32_t(index), int32_t(type - scr->types.begin()));
    }
    sys->scope_exit(ctx, scr, 1);

    size_t counter = start;
    while (counter < ctx->stack_types.size()) {
      if (type_is_ignore(ctx->stack_types[counter])) ctx->stack_types.erase(ctx->stack_types.begin() + counter);
      else counter += 1;
    }

    if (ctx->stack_types.size() == start) ctx->push<ignore_value>();

    return args.size();
  });

  RFI(internal::add_to)("add_to");
  RFI(internal::is_in)("is_in");
  RFI(internal::remove_from)("remove_from");
}

#undef EPSILON

}
