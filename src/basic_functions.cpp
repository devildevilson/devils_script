#include "devils_script/basic_functions.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>
#include "devils_script/context.h"
#include "devils_script/container.h"
#include "devils_script/prng.h"
#include "packet_math.h"

// Runtime handlers for the VM's basic opcodes.
//
// Each handler receives the command immediate, a mutable context, and the owning script.
// Stack indices stored in bytecode are relative to the current frame. Safe variants check
// stack types, and typed argument and saved-slot reads also check the declaration recorded
// by the compiler. Integer accumulation wraps and floating-point equality uses the DS epsilon.
//
// Effect commands receive their name as a stack value before invocation. List pipelines read
// three immediate-data slots from the command stream, execute callbacks in their recorded
// ranges, and then advance past those ranges. Scalar and packet chance handlers share the
// same calculation from context seed, call site, script seed and stream.

namespace devils_script {

namespace {

void check_script_arg_type(const int64_t arg, const context* ctx, const script_container* scr) {
  if (scr == nullptr || arg < 0 || static_cast<size_t>(arg) >= scr->args.size()) return;

  const auto expected = scr->args[static_cast<size_t>(arg)].type;
  if (expected.empty() || type_is_any_type(expected)) return;

  const auto actual = ctx->arg_type(arg + int64_t(ctx->arg_base));
  if (actual != expected) {
    throw std::runtime_error(std::format("Script argument #{} has type '{}', expected '{}'", arg, actual, expected));
  }
}

// Reject reads of unwritten typed saved slots. Typeless slots skip the type check.
void check_script_saved_type(const int64_t arg, const context* ctx, const script_container* scr) {
  if (scr == nullptr || arg < 0 || static_cast<size_t>(arg) >= scr->saved.size()) return;

  const auto expected = scr->saved[static_cast<size_t>(arg)].type;
  if (expected.empty() || type_is_any_type(expected)) return;

  const auto actual = ctx->saved_type(arg + int64_t(ctx->saved_base));
  if (actual != expected) {
    throw std::runtime_error(std::format("Saved value #{} has type '{}', expected '{}'", arg, actual, expected));
  }
}

}

static constexpr int64_t make_mask(const size_t count) {
  int64_t val = 0;
  for (size_t i = 0; i < std::min(count, sizeof(int64_t) * CHAR_BIT); ++i) {
    val = val | (int64_t(0x1) << i);
  }
  return val;
}

int64_t packstrid(const uint32_t pos, const uint32_t size) noexcept {
  return (int64_t(pos) << packed_size_bit_size) | (int64_t(size));
}

std::tuple<uint32_t, uint32_t> unpackstrid(const int64_t value) noexcept {
  constexpr int64_t pos_mask = make_mask(packed_pos_bit_size);
  constexpr int64_t size_mask = make_mask(packed_size_bit_size);
  return std::make_tuple(uint32_t((value >> packed_size_bit_size) & pos_mask), uint32_t((value) & size_mask));
}

int64_t pack2(const int32_t val1, const int32_t val2) noexcept {
  union p2 { struct { int32_t a, b; }; int64_t c; } p2;
  p2.a = val1; p2.b = val2;
  return p2.c;
}

std::tuple<int32_t, int32_t> unpack2(const int64_t val) noexcept {
  union p2 { struct { int32_t a, b; }; int64_t c; } p2;
  p2.c = val;
  return std::make_tuple(p2.a, p2.b);
}

bool check_value(const size_t val, const size_t bits) noexcept {
  const int64_t index_mask = ~(make_mask(bits));
  return (val & index_mask) == 0;
}

bool check_value(const int64_t val, const size_t bits) noexcept {
  const int64_t index_mask = ~(make_mask(bits));
  return (val & index_mask) == 0;
}

int64_t andjump(int64_t arg, context* ctx, const script_container*) {
  const bool b2 = ctx->stack.safe_pop<bool>();
  const bool b1 = ctx->stack.safe_pop<bool>();
  const bool res = b1 && b2;
  ctx->stack.push(res);
  if (!res) ctx->current_index = arg - 1;
  return -1;
}

int64_t orjump(int64_t arg, context* ctx, const script_container*) {
  const bool b2 = ctx->stack.safe_pop<bool>();
  const bool b1 = ctx->stack.safe_pop<bool>();
  const bool res = b1 || b2;
  ctx->stack.push(res);
  if (res) ctx->current_index = arg - 1;
  return -1;
}

int64_t condjump(int64_t arg, context* ctx, const script_container*) {
  const bool b = ctx->stack.safe_pop<bool>();
  if (!b) ctx->current_index = arg - 1;
  return -1;
}

int64_t condjump_get(int64_t arg, context* ctx, const script_container*) {
  const bool b = ctx->stack.safe_get<bool>();
  if (!b) ctx->current_index = arg - 1;
  return 0;
}

int64_t condjumpt_get(int64_t arg, context* ctx, const script_container*) {
  const bool b = ctx->stack.safe_get<bool>();
  if (b) ctx->current_index = arg - 1;
  return 0;
}

int64_t andjump_unsafe(int64_t arg, context* ctx, const script_container*) {
  const bool b2 = ctx->stack.pop<bool>();
  const bool b1 = ctx->stack.pop<bool>();
  const bool res = b1 && b2;
  ctx->stack.push(res);
  if (!res) ctx->current_index = arg - 1;
  return -1;
}

int64_t orjump_unsafe(int64_t arg, context* ctx, const script_container*) {
  const bool b2 = ctx->stack.pop<bool>();
  const bool b1 = ctx->stack.pop<bool>();
  const bool res = b1 || b2;
  ctx->stack.push(res);
  if (res) ctx->current_index = arg - 1;
  return -1;
}

int64_t condjump_unsafe(int64_t arg, context* ctx, const script_container*) {
  const bool b = ctx->stack.pop<bool>();
  if (!b) ctx->current_index = arg - 1;
  return -1;
}

int64_t condjump_get_unsafe(int64_t arg, context* ctx, const script_container*) {
  const bool b = ctx->stack.get<bool>();
  if (!b) ctx->current_index = arg - 1;
  return 0;
}

int64_t condjumpt_get_unsafe(int64_t arg, context* ctx, const script_container*) {
  const bool b = ctx->stack.get<bool>();
  if (b) ctx->current_index = arg - 1;
  return 0;
}

int64_t jump(int64_t arg, context* ctx, const script_container*) {
  ctx->current_index = arg - 1;
  return 0;
}

int64_t jumpinvalid(int64_t arg, context* ctx, const script_container*) {
  if (ctx->stack.invalid(-1)) {
    ctx->stack.erase();
    ctx->current_index = arg - 1;
    return -1;
  }
  return 0;
}

int64_t andbin(int64_t, context* ctx, const script_container*) {
  const bool n2 = ctx->stack.safe_pop<bool>();
  const bool n1 = ctx->stack.safe_pop<bool>();
  ctx->stack.push(n1 && n2);
  return -1;
}

int64_t invb(int64_t, context* ctx, const script_container*) {
  const bool b = ctx->stack.safe_pop<bool>();
  ctx->stack.push(!b);
  return 0;
}

int64_t sum(int64_t, context* ctx, const script_container*) {
  const script_float_t n2 = ctx->stack.safe_pop<script_float_t>();
  const script_float_t n1 = ctx->stack.safe_pop<script_float_t>();
  ctx->stack.push(n1 + n2);
  return -1;
}

// Integer accumulation (an integer `sequence`): wraps like the rest of the integer arithmetic.
int64_t sumi(int64_t, context* ctx, const script_container*) {
  using uint_t = std::make_unsigned_t<script_int_t>;
  const script_int_t n2 = ctx->stack.safe_pop<script_int_t>();
  const script_int_t n1 = ctx->stack.safe_pop<script_int_t>();
  ctx->stack.push(script_int_t(uint_t(n1) + uint_t(n2)));
  return -1;
}

int64_t mul(int64_t, context* ctx, const script_container*) {
  const script_float_t n2 = ctx->stack.safe_pop<script_float_t>();
  const script_float_t n1 = ctx->stack.safe_pop<script_float_t>();
  ctx->stack.push(n1 * n2);
  return -1;
}

int64_t neg(int64_t, context* ctx, const script_container*) {
  const script_float_t n1 = ctx->stack.safe_pop<script_float_t>();
  ctx->stack.push(-n1);
  return 0;
}

int64_t pos(int64_t, context* ctx, const script_container*) {
  const script_float_t n1 = ctx->stack.safe_pop<script_float_t>();
  ctx->stack.push(+n1);
  return 0;
}

int64_t invd(int64_t, context* ctx, const script_container*) {
  const script_float_t n1 = ctx->stack.safe_pop<script_float_t>();
  ctx->stack.push(1.0 / n1);
  return 0;
}

int64_t cmpeq2(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto &v1 = ctx->stack.get_view(id1);
  const auto &v2 = ctx->stack.get_view(id2);
  if (v1.type() != v2.type()) {
    ctx->stack.push(false);
  } else if (v1.type() == utils::type_name<std::string_view>()) {
    ctx->stack.push(ctx->stack.safe_get<std::string_view>(id1) == ctx->stack.safe_get<std::string_view>(id2));
  } else if (v1.type() == utils::type_name<script_float_t>()) {
    // Like `==`: within the epsilon, and never for NaN.
    ctx->stack.push(std::abs(ctx->stack.safe_get<script_float_t>(id1) - ctx->stack.safe_get<script_float_t>(id2)) < float_equality_epsilon);
  } else {
    ctx->stack.push(stack_values_equal(v1.type(), v1._mem, v2._mem));
  }
  return 1;
}

int64_t cmplessd2(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.safe_get<script_float_t>(id1);
  const auto& v2 = ctx->stack.safe_get<script_float_t>(id2);
  ctx->stack.push(v1 < v2);
  return 1;
}

int64_t cmplesseqd2(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.safe_get<script_float_t>(id1);
  const auto& v2 = ctx->stack.safe_get<script_float_t>(id2);
  ctx->stack.push(v1 <= v2);
  return 1;
}

int64_t sumsetstack(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.safe_get<script_float_t>(id1);
  const auto& v2 = ctx->stack.safe_get<script_float_t>(id2);
  ctx->stack.set(id1, v1 + v2);
  return 0;
}

int64_t mulsetstack(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.safe_get<script_float_t>(id1);
  const auto& v2 = ctx->stack.safe_get<script_float_t>(id2);
  ctx->stack.set(id1, v1 * v2);
  return 0;
}

int64_t andbin_unsafe(int64_t, context* ctx, const script_container*) {
  const bool n2 = ctx->stack.pop<bool>();
  const bool n1 = ctx->stack.pop<bool>();
  ctx->stack.push(n1 && n2);
  return -1;
}

int64_t invb_unsafe(int64_t, context* ctx, const script_container*) {
  const bool b = ctx->stack.pop<bool>();
  ctx->stack.push(!b);
  return 0;
}

int64_t sum_unsafe(int64_t, context* ctx, const script_container*) {
  const script_float_t n2 = ctx->stack.pop<script_float_t>();
  const script_float_t n1 = ctx->stack.pop<script_float_t>();
  ctx->stack.push(n1 + n2);
  return -1;
}

int64_t sumi_unsafe(int64_t, context* ctx, const script_container*) {
  using uint_t = std::make_unsigned_t<script_int_t>;
  const script_int_t n2 = ctx->stack.pop<script_int_t>();
  const script_int_t n1 = ctx->stack.pop<script_int_t>();
  ctx->stack.push(script_int_t(uint_t(n1) + uint_t(n2)));
  return -1;
}

int64_t mul_unsafe(int64_t, context* ctx, const script_container*) {
  const script_float_t n2 = ctx->stack.pop<script_float_t>();
  const script_float_t n1 = ctx->stack.pop<script_float_t>();
  ctx->stack.push(n1 * n2);
  return -1;
}

int64_t neg_unsafe(int64_t, context* ctx, const script_container*) {
  const script_float_t n1 = ctx->stack.pop<script_float_t>();
  ctx->stack.push(-n1);
  return 0;
}

int64_t pos_unsafe(int64_t, context* ctx, const script_container*) {
  const script_float_t n1 = ctx->stack.pop<script_float_t>();
  ctx->stack.push(+n1);
  return 0;
}

int64_t invd_unsafe(int64_t, context* ctx, const script_container*) {
  const script_float_t n1 = ctx->stack.pop<script_float_t>();
  ctx->stack.push(1.0 / n1);
  return 0;
}

int64_t cmpeq2_unsafe(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.get_view(id1);
  const auto& v2 = ctx->stack.get_view(id2);
  if (v1.type() != v2.type()) {
    ctx->stack.push(false);
  } else if (v1.type() == utils::type_name<std::string_view>()) {
    ctx->stack.push(ctx->stack.get<std::string_view>(id1) == ctx->stack.get<std::string_view>(id2));
  } else if (v1.type() == utils::type_name<script_float_t>()) {
    // Like `==`: within the epsilon, and never for NaN.
    ctx->stack.push(std::abs(ctx->stack.get<script_float_t>(id1) - ctx->stack.get<script_float_t>(id2)) < float_equality_epsilon);
  } else {
    ctx->stack.push(stack_values_equal(v1.type(), v1._mem, v2._mem));
  }
  return 1;
}

int64_t cmplessd2_unsafe(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.get<script_float_t>(id1);
  const auto& v2 = ctx->stack.get<script_float_t>(id2);
  ctx->stack.push(v1 < v2);
  return 1;
}

int64_t cmplesseqd2_unsafe(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.get<script_float_t>(id1);
  const auto& v2 = ctx->stack.get<script_float_t>(id2);
  ctx->stack.push(v1 <= v2);
  return 1;
}

int64_t sumsetstack_unsafe(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.get<script_float_t>(id1);
  const auto& v2 = ctx->stack.get<script_float_t>(id2);
  ctx->stack.set(id1, v1 + v2);
  return 0;
}

int64_t mulsetstack_unsafe(int64_t arg, context* ctx, const script_container*) {
  const auto [a, b] = unpack2(arg);
  const int64_t fb = int64_t(ctx->frame_base);
  const int64_t id1 = a + fb, id2 = b + fb;
  const auto& v1 = ctx->stack.get<script_float_t>(id1);
  const auto& v2 = ctx->stack.get<script_float_t>(id2);
  ctx->stack.set(id1, v1 * v2);
  return 0;
}

int64_t pushbool(int64_t arg, context* ctx, const script_container*) {
  ctx->stack.push(bool(arg));
  return 1;
}

int64_t pushvalue(int64_t arg, context* ctx, const script_container*) {
  ctx->stack.push(unpack_float(arg));
  return 1;
}

int64_t pushint(int64_t arg, context* ctx, const script_container*) {
  ctx->stack.push(script_int_t(arg));
  return 1;
}

int64_t pushstring(int64_t arg, context* ctx, const script_container* scr) {
  const auto [pos, size] = unpackstrid(arg);
  const auto str = scr->get_string(script_container::string_ref{ pos, size });
  ctx->stack.push(str);
  return 1;
}

int64_t pushroot(int64_t, context* ctx, const script_container*) {
  check_script_arg_type(0, ctx, ctx->current_script);
  ctx->stack.push(ctx->safe_get_arg<any_stack>(ctx->arg_base));
  return 1;
}

int64_t pushthis(int64_t arg, context* ctx, const script_container*) {
  const int64_t idx = arg + int64_t(ctx->frame_base);
  const auto& el = ctx->stack.element(idx);
  const auto type = ctx->stack.type(idx);
  ctx->stack.push(type, el);
  return 1;
}

int64_t pushprev(int64_t arg, context* ctx, const script_container*) {
  const int64_t idx = arg + int64_t(ctx->frame_base);
  const auto& el = ctx->stack.element(idx);
  const auto type = ctx->stack.type(idx);
  ctx->stack.push(type, el);
  return 1;
}

int64_t pushreturn(int64_t, context* ctx, const script_container*) {
  const auto &el = ctx->stack.element();
  const auto type = ctx->stack.type();
  ctx->stack.erase();
  ctx->set_return(type, el);
  return 0;
}

int64_t pusharg(int64_t, context*, const script_container*) {
  return 1;
}

int64_t pushinvalid(int64_t, context* ctx, const script_container*) {
  stack_element el;
  el.invalidate();
  ctx->stack.push(std::string_view(), el);
  return 1;
}

int64_t erase(int64_t arg, context* ctx, const script_container*) {
  ctx->stack.erase(arg + int64_t(ctx->frame_base));
  return -1;
}

int64_t erase_range(int64_t arg, context* ctx, const script_container*) {
  const auto [first, count] = unpack2(arg);
  ctx->stack.erase_range(int64_t(first) + int64_t(ctx->frame_base), size_t(count));
  return -int64_t(count);
}

int64_t pushcurrent(int64_t, context* ctx, const script_container*) {
  ctx->stack.push(ctx->stack.get_view());
  return 1;
}

script_float_t detail::chance_value(const uint64_t seed, const uint64_t site, const uint64_t script_seed, const uint64_t stream) noexcept {
  return script_float_t(prng::prng_normalize(prng::mix_splitmix(seed, site, script_seed, stream)));
}

int64_t pushchance(int64_t arg, context* ctx, const script_container* scr) {
  ctx->stack.push(detail::chance_value(ctx->prng_state, std::bit_cast<uint64_t>(arg), scr->prng_state, ctx->random_stream));
  return 1;
}

int64_t pushargcontext(int64_t, context* ctx, const script_container* scr) {
  ctx->stack.push(internal::thisarg{ ctx, scr });
  return 1;
}

int64_t pushcontext(int64_t, context* ctx, const script_container*) {
  ctx->stack.push(internal::thisctx{ ctx });
  return 1;
}

int64_t pushargvalue(int64_t arg, context* ctx, const script_container* scr) {
  check_script_arg_type(arg, ctx, scr);
  ctx->stack.push(ctx->get_arg<any_stack>(arg + int64_t(ctx->arg_base)));
  return 1;
}

int64_t setargrvalue(int64_t arg, context* ctx, const script_container*) {
  ctx->set_arg(arg + int64_t(ctx->arg_base), ctx->stack.pop<any_stack>());
  return -1;
}

int64_t setarglvalue(int64_t arg, context* ctx, const script_container*) {
  const auto [id1, id2] = unpack2(arg);
  ctx->set_arg(id2 + int64_t(ctx->arg_base), ctx->stack.get<any_stack>(id1 + int64_t(ctx->frame_base)));
  return 0;
}

int64_t pushctxvalue(int64_t arg, context* ctx, const script_container* scr) {
  check_script_saved_type(arg, ctx, scr);
  ctx->stack.push(ctx->get_saved<any_stack>(arg + int64_t(ctx->saved_base)));
  return 1;
}

int64_t savectxrvalue(int64_t arg, context* ctx, const script_container*) {
  ctx->set_saved(arg + int64_t(ctx->saved_base), ctx->stack.pop<any_stack>());
  return -1;
}

int64_t savectxlvalue(int64_t arg, context* ctx, const script_container*) {
  const auto [id1, id2] = unpack2(arg);
  ctx->set_saved(id2 + int64_t(ctx->saved_base), ctx->stack.get<any_stack>(id1 + int64_t(ctx->frame_base)));
  return 0;
}

int64_t pushlist(int64_t arg, context* ctx, const script_container*) {
  ctx->stack.push(internal::thisctxlist{ ctx, size_t(arg) + ctx->list_base });
  return 1;
}

namespace {
template <typename T>
T run_list_callback(context* ctx, const script_container* scr, const size_t start, const size_t end, const std::string_view& type, const stack_element& input) {
  ctx->stack.push(type, input);
  container_view v(scr, start, end);
  v.process(ctx);
  return ctx->stack.safe_pop<T>();
}

any_stack run_default_callback(context* ctx, const script_container* scr, const size_t start, const size_t end) {
  container_view v(scr, start, end);
  v.process(ctx);
  return ctx->stack.safe_pop<any_stack>();
}

void push_any_to_list(std::vector<stack_element>& list, const any_stack& val) {
  stack_element el;
  el.set(val.view());
  list.emplace_back(el);
}
}

int64_t list_op_data(int64_t, context*, const script_container*) { return 0; }

int64_t invalid_to_bool(int64_t arg, context* ctx, const script_container*) {
  if (ctx->stack.invalid(-1)) {
    ctx->stack.erase();
    ctx->stack.push(arg != 0);
  }
  return 0;
}

int64_t invalid_to_empty_string(int64_t, context* ctx, const script_container*) {
  if (ctx->stack.invalid(-1)) {
    ctx->stack.erase();
    ctx->stack.push(std::string_view());
  }
  return 0;
}

// Push the packed command name before the effect handler.
int64_t push_command_name(int64_t arg, context* ctx, const script_container* scr) {
  const auto [pos, size] = unpackstrid(arg);
  ctx->stack.push(scr->get_string(pos, size));
  return 1;
}

namespace detail {
// Recover the name and leave the effect arguments on top.
std::string_view take_command_name(context* ctx) {
  const auto name = ctx->stack.safe_get<std::string_view>(-1);
  ctx->stack.erase();
  return name;
}
}

int64_t list_pipeline(int64_t arg, context* ctx, const script_container* scr) {
  // Three immediate slots after the opcode carry ranges, resume index, and element type.
  const size_t P = ctx->current_index;
  const auto [kind_raw, list_index_raw] = unpack2(arg);
  const auto kind = container::list_pipeline_kind(kind_raw);
  const size_t list_index = size_t(list_index_raw);

  const auto [vs_off, ve_off] = unpack2(scr->cmds[P + 1].arg);
  const auto [ds_off, end_off] = unpack2(scr->cmds[P + 2].arg);
  const int64_t input_type_ref = scr->cmds[P + 3].arg;

  const size_t value_start = P + size_t(vs_off);
  const size_t value_end = P + size_t(ve_off);
  const size_t default_start = P + size_t(ds_off);
  const size_t end = P + size_t(end_off);
  const size_t default_end = end;  // a default section, when present, is always the last one

  // Callbacks can grow ctx->lists (`execute` frames, recursion), so the list is re-resolved by slot
  // after each one. They cannot change this list itself - the parser rejects that.
  const size_t slot = list_index + ctx->list_base;
  const auto list = [ctx, slot]() -> std::vector<stack_element>& { return ctx->lists[slot]; };
  const auto expected = input_type_ref == 0
    ? (ctx->list_types[slot].empty() ? scr->lists[list_index].type : std::string_view())
    : scr->types[size_t(input_type_ref - 1)];
  using kind_t = container::list_pipeline_kind;
  const auto input_type = kind == kind_t::add_to || kind == kind_t::clear || kind == kind_t::count || kind == kind_t::empty
    ? expected : ctx->check_list_type(slot, expected);
  // Copied: a reference would dangle along with the list.
  const auto call = [&]<typename T>(const size_t i) -> T {
    const stack_element el = list()[i];
    return run_list_callback<T>(ctx, scr, value_start, value_end, input_type, el);
  };

  switch (kind) {
    case container::list_pipeline_kind::add_to: {
      const auto val = run_default_callback(ctx, scr, default_start, default_end);
      if (!input_type.empty() && val.type() != input_type) throw std::runtime_error(std::format("List expects '{}', got '{}'", input_type, val.type()));
      ctx->check_list_type(slot, val.type());
      push_any_to_list(list(), val);
      ctx->list_types[slot] = val.type();
      break;
    }

    case container::list_pipeline_kind::clear: {
      list().clear();
      ctx->list_types[slot] = {};
      break;
    }

    case container::list_pipeline_kind::filter: {
      // Built aside and committed at the end, like map: a callback that throws leaves the list intact.
      std::vector<stack_element> kept;
      const size_t size = list().size();
      kept.reserve(size);
      for (size_t i = 0; i < size; ++i) {
        if (call.template operator()<bool>(i)) kept.push_back(list()[i]);
      }
      list().swap(kept);
      break;
    }

    case container::list_pipeline_kind::map: {
      std::vector<stack_element> tmp;
      const size_t size = list().size();
      tmp.reserve(size);
      std::string_view mapped_type;
      for (size_t i = 0; i < size; ++i) {
        const auto val = call.template operator()<any_stack>(i);
        if (mapped_type.empty()) mapped_type = val.type();
        if (mapped_type != val.type()) throw std::runtime_error(std::format("List map returned mixed types '{}' and '{}'", mapped_type, val.type()));
        push_any_to_list(tmp, val);
      }
      list().swap(tmp);
      ctx->list_types[slot] = mapped_type;
      break;
    }

    case container::list_pipeline_kind::count: {
      ctx->stack.push(script_float_t(list().size()));
      break;
    }

    case container::list_pipeline_kind::empty: {
      ctx->stack.push(list().empty());
      break;
    }

    case container::list_pipeline_kind::any:
    case container::list_pipeline_kind::all:
    case container::list_pipeline_kind::none: {
      // any: stop at the first match; all: at the first miss; none: at the first match.
      const bool stop_on = kind != container::list_pipeline_kind::all;
      bool stopped = false;
      const size_t size = list().size();
      for (size_t i = 0; i < size && !stopped; ++i) stopped = call.template operator()<bool>(i) == stop_on;
      ctx->stack.push(kind == container::list_pipeline_kind::any ? stopped : !stopped);
      break;
    }

    case container::list_pipeline_kind::count_if: {
      script_float_t ret = 0;
      const size_t size = list().size();
      for (size_t i = 0; i < size; ++i) ret += script_float_t(call.template operator()<bool>(i));
      ctx->stack.push(ret);
      break;
    }

    case container::list_pipeline_kind::sum: {
      script_float_t ret = 0;
      const size_t size = list().size();
      for (size_t i = 0; i < size; ++i) ret += call.template operator()<script_float_t>(i);
      ctx->stack.push(ret);
      break;
    }

    case container::list_pipeline_kind::min:
    case container::list_pipeline_kind::max: {
      const size_t size = list().size();
      if (size == 0) {
        ctx->stack.push(run_default_callback(ctx, scr, default_start, default_end));
        break;
      }
      auto result = call.template operator()<script_float_t>(0);
      for (size_t i = 1; i < size; ++i) {
        const auto val = call.template operator()<script_float_t>(i);
        result = kind == kind_t::min ? std::min(result, val) : std::max(result, val);
      }
      ctx->stack.push(result);
      break;
    }

    case container::list_pipeline_kind::average: {
      const size_t size = list().size();
      if (size == 0) {
        ctx->stack.push(run_default_callback(ctx, scr, default_start, default_end));
        break;
      }
      constexpr auto limit = std::numeric_limits<script_float_t>::max();
      script_float_t result = 0;
      bool running_mean = false;
      for (size_t i = 0; i < size; ++i) {
        const auto val = call.template operator()<script_float_t>(i);
        const bool finite = std::isfinite(result) && std::isfinite(val);
        if (!running_mean && finite && ((result > 0 && val >= limit - result) || (result < 0 && val <= -limit - result))) {
          // Switch to a running mean before the sum overflows. Each callback runs once.
          result /= script_float_t(i);
          running_mean = true;
        }
        if (running_mean && finite) result = std::lerp(result, val, script_float_t(1) / script_float_t(i + 1));
        else result += val;
      }
      ctx->stack.push(running_mean ? result : result / script_float_t(size));
      break;
    }

    case container::list_pipeline_kind::first:
    case container::list_pipeline_kind::last: {
      int64_t found = -1;
      const size_t size = list().size();
      for (size_t i = 0; i < size; ++i) {
        if (call.template operator()<bool>(i)) {
          found = int64_t(i);
          if (kind == container::list_pipeline_kind::first) break;
        }
      }
      if (found >= 0) {
        ctx->stack.push(input_type, list()[size_t(found)]);
      } else {
        const auto def = run_default_callback(ctx, scr, default_start, default_end);
        ctx->stack.push(def);
      }
      break;
    }
  }

  ctx->current_index = end - 1;
  return 0;
}

}

