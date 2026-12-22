#include "devils_script/system.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cassert>
#include <optional>
#include <cstring>
#include <tuple>
#include <vector>
#include "devils_script/context.h"
#include "devils_script/string-utils.hpp"
#include "packet_math.h"
#include "builtin_ops.h"

// Compiler and public system entry points. Whole scripts and streamed rows both lower from
// normalized prefix blocks into a typed command stream. Scope dispatch, overload resolution,
// conversions and block combinators share a compile-time model of the operand stack.
//
// Overload candidates and streamed rows are transactional. Failed candidates keep their source
// errors for diagnostics. Ranking favors conversions on results over conversions on arguments,
// then uses the expected return type and arithmetic rank to resolve ties. Constant folding is
// limited to literal expressions with built-in operators and follows runtime types and arithmetic.
//
// Codegen records description ranges, source positions and every encoded command-index field
// needed by the optimizer. The container retains a deduplicated string pool. Peak operand,
// argument, saved and list storage includes the relevant frames of any called script. In
// particular, reserving the whole list subtree keeps live pipeline references valid across calls.

namespace devils_script {

namespace {
// How much a failed overload candidate says about the script. Overload resolution reports the
// highest one: an overload that cannot return the expected type, or whose argument has another
// type, is usually just the wrong overload, while any other error is the script's own.
enum class rejection : uint8_t { return_type, argument_type, error };

// The innermost dispatch_node with a position locates this error.
class parse_rejected final : public std::runtime_error {
public:
  explicit parse_rejected(const std::string& msg, const rejection kind = rejection::error) : std::runtime_error(msg), reason(msg), kind(kind) {}
  parse_rejected(const std::string& reason, const size_t line, const size_t column, const std::string& full, const rejection kind)
    : std::runtime_error(full), reason(reason), line(line), column(column), kind(kind) {}
  std::string reason;              // what went wrong, without the position
  size_t line = 0, column = 0;     // where; 0 = not known yet
  rejection kind = rejection::error;
  bool positioned() const noexcept { return line != 0; }
};

parse_rejected positioned_error(const std::string& reason, const size_t line, const size_t column, const std::string& details, const rejection kind) {
  return parse_rejected(reason, line, column, std::format("@ {}:{}: {}", line, column, details), kind);
}
}

bool type_is_ignore(const std::string_view& type) noexcept { return type == utils::type_name<ignore_value>(); }
bool type_is_void(const std::string_view& type) noexcept { return type == utils::type_name<void>() || type == utils::type_name<utils::void_t>(); }
bool type_is_bool(const std::string_view& type) noexcept { return type == utils::type_name<bool>(); }
bool type_is_integral(const std::string_view& type) noexcept { return type == utils::type_name<script_int_t>(); }
bool type_is_floating_point(const std::string_view& type) noexcept { return type == utils::type_name<script_float_t>(); }
bool type_is_fundamental(const std::string_view& type) noexcept { return type_is_integral(type) || type_is_floating_point(type); }
bool type_is_string(const std::string_view& type) noexcept { return type == utils::type_name<std::string_view>(); }
bool type_is_object(const std::string_view& type) noexcept { return !type_is_ignore(type) && !type_is_void(type) && !type_is_bool(type) && !type_is_fundamental(type) && !type_is_string(type); }
bool type_is_element_view(const std::string_view& type) noexcept { return type == utils::type_name<element_view>(); }
bool type_is_object_view(const std::string_view& type) noexcept { return type == utils::type_name<object_view>(); }
bool type_is_any_stack(const std::string_view& type) noexcept { return type == utils::type_name<any_stack>(); }
bool type_is_any_object(const std::string_view& type) noexcept { return type == utils::type_name<any_object>(); }
bool type_is_any_type_object(const std::string_view& type) noexcept { return type_is_object_view(type) || type_is_any_object(type);  }
bool type_is_any_type(const std::string_view& type) noexcept { return type_is_any_stack(type) || type_is_element_view(type) || type_is_any_type_object(type); }

static constexpr char invalid_memory[MAXIMUM_STACK_VAL_SIZE] = {-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1}; // 0xFF, ...

stack_element::view::view() noexcept : _mem(nullptr) {}
stack_element::view::view(const char* _mem, const std::string_view& _type) noexcept : _mem(_mem), _type(_type) {}
bool stack_element::view::valid() const { return _mem && !_type.empty() && memcmp(_mem, invalid_memory, MAXIMUM_STACK_VAL_SIZE) != 0; }
std::string_view stack_element::view::type() const { return _type; }
bool operator==(const stack_element::view& v1, const stack_element::view& v2) {
  if (!v1._mem || !v2._mem) return v1._mem == v2._mem && v1._type == v2._type;
  return memcmp(v1._mem, v2._mem, MAXIMUM_STACK_VAL_SIZE) == 0 && v1._type == v2._type;
}
bool operator!=(const stack_element::view& v1, const stack_element::view& v2) {
  return !(v1 == v2);
}
void stack_element::invalidate() { memset(mem, -1, MAXIMUM_STACK_VAL_SIZE); }
bool stack_element::invalid() const { return memcmp(mem, invalid_memory, MAXIMUM_STACK_VAL_SIZE) == 0; }
any_stack::any_stack() noexcept { memset(_mem, 0, MAXIMUM_STACK_VAL_SIZE); }
any_stack::any_stack(const char* mem, const std::string_view& _type) noexcept : _type(_type) { memcpy(_mem, mem, MAXIMUM_STACK_VAL_SIZE); }
void any_stack::invalidate() { memset(_mem, -1, MAXIMUM_STACK_VAL_SIZE); }
bool any_stack::invalid() const { return memcmp(_mem, invalid_memory, MAXIMUM_STACK_VAL_SIZE) == 0; }
std::string_view any_stack::type() const { return _type; }
stack_element::view any_stack::view() const { return stack_element::view(_mem, type()); }

void context::create_lists(const script_container* scr) {
  // Reserve the subtree peak so nested calls preserve live list references.
  const auto capacity = std::max(scr->max_lists, scr->lists.size());
  lists.reserve(capacity);
  list_types.reserve(capacity);
  lists.clear();
  lists.resize(scr->lists.size());
  list_types.assign(scr->lists.size(), {});
}

std::string_view context::check_list_type(const size_t slot, const std::string_view expected) const {
  const auto actual = list_types[slot];
  if (actual.empty() || lists[slot].empty()) return expected;
  if (!expected.empty() && !type_is_any_type(expected) && actual != expected) {
    const auto message = std::format("List expects elements of type '{}', but holds '{}'", expected, actual);
    if (current_script != nullptr) current_script->error_at(this, message);
    throw std::runtime_error(message);
  }
  return actual;
}

static size_t rpn_block_direct_child_count(const system::rpn_conversion_ctx::block* data, const size_t size) {
  if (data == nullptr || size == 0) return 0;

  using kind = system::rpn_conversion_ctx::block_kind;
  switch (data[0].kind) {
    case kind::scope_path: return 0;
    case kind::scope_path_call: return size > 1 ? 1 : 0;
    case kind::node:
    case kind::string_literal:
    case kind::nullable_call:
    case kind::braced_call:
    case kind::nullable_braced_call:
      break;
  }

  size_t count = 0;
  for (size_t i = 1; i < size; i += data[i].size) count += 1;
  return count;
}

const std::string_view basicf_names[] = {
  "none",
#define X(name) #name,
  DEVILS_SCRIPT_BASIC_FUNCTIONS_LIST
#undef X
  "invalid"
};
const size_t basicf_names_size = sizeof(basicf_names) / sizeof(basicf_names[0]);

std::string_view to_string(const basicf val) noexcept {
  if (static_cast<size_t>(val) >= basicf_names_size) return std::string_view();
  return basicf_names[static_cast<size_t>(val)];
}

basicf find_basicf(const std::string_view& str) noexcept {
  for (size_t i = 0; i < basicf_names_size; ++i) {
    if (str == basicf_names[i]) return static_cast<basicf>(i);
  }
  return basicf::invalid;
}

template <typename T1, typename T2> requires(is_typeless_v<T1> && is_typeless_v<T2>)
bool operator==(const T1& s1, const T2& s2) noexcept {
  return memcmp(s1._mem, s2._mem, MAXIMUM_STACK_VAL_SIZE) == 0 && s1.type() == s2.type();
}

template <typename T1, typename T2> requires(is_typeless_v<T1> && is_typeless_v<T2>)
bool operator!=(const T1& s1, const T2& s2) noexcept {
  return !(operator==(s1, s2));
}

namespace text {

bool is_bool(const std::string_view& str) noexcept {
  return str == "true" || str == "false";
}

bool as_bool(const std::string_view& str) noexcept {
  return str == "true";
}

bool is_number(const std::string_view& str, script_float_t& val) noexcept {
  const auto last = str.data() + str.size();
  const auto [ptr, ec] = std::from_chars(str.data(), last, val);
  return ec == std::errc() && ptr == last;
}

constexpr std::string_view engalpha = "AaBbCcDdEeFfGgHhIiJjKkLlMmNnOoPpQqRrSsTtUuVvWwXxYyZz_";
constexpr std::string_view specials = "!@#$%^&*-+=<>?/;\\|`~";
constexpr std::string_view numbers = "1234567890";
constexpr std::string_view reserved_tokens[] = {
  "condition", "custom_description", "value", "weight",
  "__empty_lvalue", "__effect_block", "__string_block", "__object_block"
};
constexpr std::string_view tokens_ignore_list[] = {
  "condition", "custom_description", "value", "weight",
};
constexpr std::string_view reserved_operators[] = { "=", "?=", "//", "/*", "*/" };

constexpr bool is_common_english(const char c) {
  return std::any_of(engalpha.begin(), engalpha.end(), [c](const char ac) { return ac == c; });
}

constexpr bool is_special(const char c) {
  return std::any_of(specials.begin(), specials.end(), [c](const char ac) { return ac == c; });
}

constexpr bool is_number_char(const char c) {
  return std::any_of(numbers.begin(), numbers.end(), [c](const char ac) { return ac == c; });
}

constexpr bool is_reserved_word(const std::string_view& str) {
  return std::any_of(std::begin(reserved_tokens), std::end(reserved_tokens), [&str](const std::string_view& reserv) { return reserv == str; });
}

constexpr bool is_reserved_operator(const std::string_view& str) {
  return std::any_of(std::begin(reserved_operators), std::end(reserved_operators), [&str](const std::string_view& reserv) { return reserv == str; });
}

bool is_valid_function_name(const std::string_view& str) noexcept {
  if (str.empty()) return false;
  if (is_number_char(str[0])) return false;
  if (is_reserved_word(str)) return false;

  return std::all_of(str.begin(), str.end(), [](const char c) {
    return is_common_english(c) || is_number_char(c);
  });
}

bool is_valid_operator_name(const std::string_view& str) noexcept {
  if (str.empty()) return false;
  if (is_reserved_word(str)) return false;
  if (is_reserved_operator(str)) return false;
  return std::all_of(str.begin(), str.end(), [](const char c) {
    return is_common_english(c) || is_number_char(c) || is_special(c);
  });
}

bool is_special_operator(const std::string_view& str) noexcept {
  return std::all_of(str.begin(), str.end(), [](const char c) {
    return is_special(c);
  });
}

bool has_special_symbols(const std::string_view& str) noexcept {
  return std::any_of(str.begin(), str.end(), [](const char c) {
    return is_special(c);
  });
}

bool has_common_symbols(const std::string_view& str) noexcept {
  return std::any_of(str.begin(), str.end(), [](const char c) {
    return is_common_english(c) || is_number_char(c);
  });
}

bool is_in_ignore_list(const std::string_view& str) noexcept {
  return std::any_of(std::begin(tokens_ignore_list), std::end(tokens_ignore_list), [&str](const std::string_view& reserv) { return reserv == str; });
}

}

#define EPSILON float_equality_epsilon


system::nest_level_changer::nest_level_changer(parse_ctx* ctx) noexcept : ctx(ctx) { ctx->nest_level += 1; }
system::nest_level_changer::~nest_level_changer() noexcept { ctx->nest_level -= 1; }

system::source_position_changer::source_position_changer(parse_ctx* ctx, const size_t line, const size_t column) noexcept :
  ctx(ctx), prev_line(ctx->source_line), prev_column(ctx->source_column) { ctx->source_line = line; ctx->source_column = column; }
system::source_position_changer::~source_position_changer() noexcept { ctx->source_line = prev_line; ctx->source_column = prev_column; }

system::function_name_changer::function_name_changer(parse_ctx* ctx, const std::string_view& str) noexcept : ctx(ctx) { ctx->push_func(str);  }
system::function_name_changer::~function_name_changer() noexcept { ctx->pop_func(); }

system::set_expected_type::set_expected_type(parse_ctx* ctx, const std::string_view& expected) noexcept : ctx(ctx), expected(ctx->expected_type) { ctx->expected_type = expected; }
system::set_expected_type::~set_expected_type() noexcept { ctx->expected_type = expected; }

system::set_function_type::set_function_type(parse_ctx* ctx, const function_type t) noexcept : ctx(ctx), t(ctx->ftype) { ctx->ftype = t; }
system::set_function_type::~set_function_type() noexcept { ctx->ftype = t; }

system::push_list_index_upvalue::push_list_index_upvalue(parse_ctx* ctx, const size_t id) noexcept :
  ctx(ctx), prev_id(ctx->list_index_upvalue)
{ ctx->list_index_upvalue = id; }

system::push_list_index_upvalue::~push_list_index_upvalue() noexcept { ctx->list_index_upvalue = prev_id; }

system::scope_type_inference::scope_type_inference(parse_ctx* ctx) noexcept : ctx(ctx), prev(ctx->scope_type_upvalue) { ctx->scope_type_upvalue = std::string_view(); }
system::scope_type_inference::~scope_type_inference() noexcept { ctx->scope_type_upvalue = prev; }
system::change_chain_index::change_chain_index(parse_ctx* ctx) noexcept : ctx(ctx) { ctx->prev_chaining += 2; }
system::change_chain_index::~change_chain_index() noexcept { ctx->prev_chaining -= 2; }




using p_t = prng::xoshiro256starstar;
system::options::options() noexcept : seed(1), safety(safety::safe), optimize(true), error([](const std::string& msg) { throw std::runtime_error(msg); }), warning([](const std::string& msg) { std::cout << "WARN: " << msg << "\n"; }) {}
system::system(const options& opts) noexcept : seed(opts.seed), safet(opts.safety), optimize(opts.optimize), error(opts.error), warning(opts.warning) {
  register_arithmetic_type<script_int_t>("ADD", 10);
  register_arithmetic_type<script_float_t>("ADD", 20);
  register_implicit_conversion<script_int_t, script_float_t>(1);
}

void system::toggle_safety() { this->safet = static_cast<enum safety>(!static_cast<bool>(this->safet)); }
void system::toggle_optimizations() { this->optimize = !this->optimize; }
bool system::optimizations() const { return this->optimize; }
bool system::safety() const { return static_cast<bool>(this->safet); }
[[noreturn]] void system::raise_error(const std::string& msg) const { throw parse_rejected(msg); }
[[noreturn]] void system::raise_argument_type_error(const command_block& argument, const std::string& msg) const {
  if (argument.empty() || argument.line() == 0) throw parse_rejected(msg, rejection::argument_type);
  throw positioned_error(msg, argument.line(), argument.column(), msg, rejection::argument_type);
}
void system::raise_warning(const std::string& msg) const { warning(msg); }
uint64_t system::get_seed() const { return seed; }
void system::reseed(const uint64_t val) { seed = val; scripts_parsed.value = 0; }
uint64_t system::next_script_state() const noexcept { return prng::mix(seed, scripts_parsed.value.fetch_add(1) + 1); }
void system::set_script_resolver(script_resolver_t resolver) { script_resolver = std::move(resolver); }
const script_container* system::resolve_script(const std::string_view& name) const {
  return script_resolver ? script_resolver(name) : nullptr;
}
uint64_t system::parse_context::gen_value() { prng_s = p_t::next(prng_s); return p_t::value(prng_s); }
void system::parse_context::seed_script(const system& sys, container& c) {
  prng_s = p_t::init(fixed_script_state ? *fixed_script_state : sys.next_script_state());
  c.prng_state = gen_value();
}

static std::string_view command_data_ftype_name(const system::command_data::ftype t) noexcept {
  using ftype = system::command_data::ftype;
  switch (t) {
    case ftype::operator_t: return "operator";
    case ftype::function_t: return "function";
    case ftype::invalid: return "invalid";
  }
  return "invalid";
}

static std::string_view command_data_assoc_name(const system::command_data::associativity a) noexcept {
  using associativity = system::command_data::associativity;
  switch (a) {
    case associativity::left: return "left";
    case associativity::right: return "right";
  }
  return "right";
}

static std::string_view description_kind_name(const container::description_node_kind k) noexcept {
  using kind = container::description_node_kind;
  switch (k) {
    case kind::unknown: return "unknown";
    case kind::literal: return "literal";
    case kind::function: return "function";
    case kind::effect: return "effect";
    case kind::operator_t: return "operator";
    case kind::iterator: return "iterator";
    case kind::block: return "block";
    case kind::argument: return "argument";
    case kind::scope: return "scope";
    case kind::control_flow: return "control_flow";
    case kind::conversion: return "conversion";
    case kind::instruction: return "instruction";
  }
  return "unknown";
}

namespace {
std::string_view operator_position_name(const int32_t mtype) noexcept {
  using math_ftype = system::command_data::math_ftype;
  switch (static_cast<math_ftype>(mtype)) {
    case math_ftype::prefix: return "prefix";
    case math_ftype::binary: return "binary";
    case math_ftype::postfix: return "postfix";
  }
  return "binary";
}

std::string json_string(const std::string_view text) {
  std::string out = "\"";
  for (const char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
        else out += c;
    }
  }
  return out + "\"";
}

// `base: double, bonus: double?, value: (item) -> void`
std::string argument_list(const system::command_data& data) {
  std::string out;
  for (const auto& a : data.arguments) {
    if (!out.empty()) out += ", ";
    if (!a.name.empty()) out += a.name + ": ";
    if (!a.callback_input.empty()) out += std::format("({}) -> {}", a.callback_input, a.type);
    else out += a.type;
    if (a.optional) out += "?";
  }
  return out;
}
}

std::string system::dump_registered_functions(const dump_format format) const {
  std::vector<const command_data*> entries;
  for (const auto& [name, overloads] : mfuncs) {
    (void)name;
    for (const auto& data : overloads) entries.push_back(&data);
  }

  std::sort(entries.begin(), entries.end(), [](const command_data* lhs, const command_data* rhs) {
    if (lhs->name != rhs->name) return lhs->name < rhs->name;
    if (lhs->expected_scope != rhs->expected_scope) return lhs->expected_scope < rhs->expected_scope;
    if (lhs->type != rhs->type) return lhs->type < rhs->type;
    return lhs->return_type < rhs->return_type;
  });

  const auto has_batch = [&](const command_data& data) {
    if (data.call == nullptr) return false;
    if (detail::find_column_fold(data.call) != nullptr) return true;
    return std::any_of(batch_folds.begin(), batch_folds.end(), [&](const auto& b) { return b.scalar == data.call; });
  };
  // Effects return void_t and free functions have a void scope: show both plainly.
  const auto returns = [](const command_data& data) { return type_is_void(data.return_type) ? std::string_view("void") : data.return_type; };
  const auto has_scope = [](const command_data& data) { return !type_is_void(data.expected_scope); };
  const auto is_variadic = [](const command_data& data) {
    return data.type == command_data::ftype::function_t && data.arg_count == INT32_MAX;
  };

  std::string out;
  if (format == dump_format::json) {
    out += "{\"functions\":[";
    for (size_t i = 0; i < entries.size(); ++i) {
      const command_data& data = *entries[i];
      const bool op = data.type == command_data::ftype::operator_t;
      out += i == 0 ? "\n" : ",\n";
      out += std::format("{{\"name\":{},\"form\":\"{}\",\"special\":{},\"scope\":{},\"kind\":\"{}\",\"builtin\":{}",
                         json_string(data.name), command_data_ftype_name(data.type), data.special_form,
                         has_scope(data) ? json_string(data.expected_scope) : std::string("null"),
                         description_kind_name(data.description_kind), data.builtin);
      if (op) {
        out += std::format(",\"operator\":{{\"priority\":{},\"position\":\"{}\",\"associativity\":\"{}\"}}",
                           data.priority, operator_position_name(data.arg_count), command_data_assoc_name(data.assoc));
      }
      if (!data.special_form) {
        out += std::format(",\"returns\":{},\"category\":\"{}\",\"variadic\":{},\"batch\":{},\"signature\":{},\"arguments\":[",
                           json_string(returns(data)), get_user_function_type_name(data.category), is_variadic(data), has_batch(data),
                           json_string(data.function_signature));
        for (size_t j = 0; j < data.arguments.size(); ++j) {
          const auto& a = data.arguments[j];
          if (j != 0) out += ",";
          out += std::format("{{\"name\":{},\"type\":{},\"optional\":{}", json_string(a.name), json_string(a.type), a.optional);
          if (!a.callback_input.empty()) out += std::format(",\"callback_input\":{}", json_string(a.callback_input));
          out += "}";
        }
        out += "]";
      }
      out += "}";
    }
    out += "\n]}\n";
    return out;
  }

  out += std::format("registered functions: {}\n", entries.size());
  for (const command_data* data : entries) {
    out += std::format("{} '{}'", command_data_ftype_name(data->type), data->name);
    out += has_scope(*data) ? std::format(" scope='{}'", data->expected_scope) : std::string(" scope=none");
    if (data->type == command_data::ftype::operator_t) {
      out += std::format(" position={} priority={} assoc={}", operator_position_name(data->arg_count), data->priority, command_data_assoc_name(data->assoc));
    }
    if (data->special_form) {
      out += std::format(" form=special kind={}\n", description_kind_name(data->description_kind));
      continue;
    }
    out += std::format(" returns='{}' arguments=({}){} category={} kind={} batch={} signature='{}'\n",
                       returns(*data), argument_list(*data), is_variadic(*data) ? " variadic" : "", get_user_function_type_name(data->category),
                       description_kind_name(data->description_kind), has_batch(*data) ? "yes" : "no", data->function_signature);
  }

  return out;
}

bool system::is_arithmetic_type(const std::string_view& type) const noexcept {
  return arithmetic_types.find(std::string(type)) != arithmetic_types.end();
}

std::string_view system::arithmetic_block_for(const std::string_view& type) const noexcept {
  const auto itr = arithmetic_types.find(std::string(type));
  if (itr == arithmetic_types.end()) return std::string_view();
  return itr->second.block_name;
}

std::optional<system::conversion_path> system::find_conversion_path(std::string_view from, std::string_view to) const {
  struct node { std::string_view type; int64_t cost; std::vector<const conversion_data*> edges; };
  std::vector<node> open{{from, 0, {}}};
  std::unordered_map<std::string_view, int64_t> best{{from, 0}};
  while (!open.empty()) {
    // Stable minimum selection: equal-cost alternatives keep registration/discovery order.
    auto it = std::min_element(open.begin(), open.end(), [](const node& a, const node& b) { return a.cost < b.cost; });
    node cur = std::move(*it);
    open.erase(it);
    if (cur.cost != best.at(cur.type)) continue;
    if (cur.type == to) {
      if (cur.cost > INT32_MAX) raise_error("Implicit conversion path cost exceeds INT32_MAX");
      return conversion_path{int32_t(cur.cost), std::move(cur.edges)};
    }
    const auto next = implicit_conversions.find(std::string(cur.type));
    if (next == implicit_conversions.end()) continue;
    for (const auto& edge : next->second) {
      // A path already beyond the public cost range need only propagate an overflow sentinel.
      const int64_t cost = std::min(int64_t(INT32_MAX) + 1, cur.cost + edge.cost);
      auto [known, inserted] = best.emplace(edge.to, cost);
      if (!inserted && known->second <= cost) continue;
      known->second = cost;
      auto path = cur.edges;
      path.push_back(&edge);
      open.push_back({edge.to, cost, std::move(path)});
    }
  }
  return std::nullopt;
}

std::optional<int32_t> system::implicit_conversion_cost(const std::string_view& from, const std::string_view& to) const {
  auto path = find_conversion_path(from, to);
  return path ? std::optional<int32_t>(path->cost) : std::nullopt;
}

bool system::can_convert_implicitly(const std::string_view& from, const std::string_view& to) const {
  return find_conversion_path(from, to).has_value();
}

std::string_view system::slot_value_type(parse_ctx* ctx, container* scr, const std::string_view& slot_type, const std::string_view& value_type,
                                         const bool value_on_top, const std::string_view& slot) const {
  if (slot_type.empty() || type_is_any_type(slot_type) || slot_type == value_type) return value_type;
  if (value_on_top && can_convert_implicitly(value_type, slot_type)) {
    setup_type_conversion(ctx, scr, value_type, slot_type);
    return slot_type;
  }
  raise_error(std::format("{} already holds '{}', it cannot store '{}'", slot, slot_type, value_type));
}

void system::reject_ignored_condition(const command_block& arg_block, const std::string_view& function) const {
  if (arg_block.name() == "condition" || arg_block.args_count() == 0) return;
  if (!arg_block.find("condition").empty())
    raise_error(std::format("'condition' in an argument of '{}' is never evaluated; use a conditional term of ADD/MUL or 'select'", function));
}

void system::check_named_arguments(const command_block& args, const std::string_view& function, const std::vector<std::string>& names) const {
  std::vector<std::string_view> seen;
  for (const auto& child : args.children()) {
    const auto n = child.name();
    if (n == "condition") continue;   // the call's own guard, consumed by the enclosing block
    if (child.args_count() == 0)
      raise_error(std::format("Function '{}' takes named arguments in braces, got a positional value '{}'; pass arguments by position as '{}(...)'", function, n, function));
    if (std::find(names.begin(), names.end(), n) == names.end()) {
      std::string known;
      for (const auto& a : names) known += (known.empty() ? "'" : ", '") + a + "'";
      raise_error(std::format("Function '{}' has no argument '{}' (expected {})", function, n, known));
    }
    if (std::find(seen.begin(), seen.end(), n) != seen.end())
      raise_error(std::format("Argument '{}' of '{}' is given more than once", n, function));
    seen.push_back(n);
  }
}

void system::convert_top_to(parse_ctx* ctx, container* scr, const std::string_view& to, const std::string_view& what) const {
  if (type_is_any_type(to) || ctx->top() == to) return;
  if (!can_convert_implicitly(ctx->top(), to)) raise_error(std::format("{} returns '{}', but '{}' is expected", what, ctx->top(), to));
  setup_type_conversion(ctx, scr, ctx->top(), to);
}

void system::convert_top_to_number(parse_ctx* ctx, container* scr, const std::string_view& what) const {
  if (ctx->is<bool>()) setup_type_conversion<bool, double>(ctx, scr);
  else convert_top_to(ctx, scr, utils::type_name<script_float_t>(), what);
}

void system::setup_type_conversion(parse_ctx* ctx, container* scr, const std::string_view& from, const std::string_view& to) const {
  if (from == to) return;
  const auto path = find_conversion_path(from, to);
  if (!path) raise_error(std::format("Could not convert from '{}' to '{}'", from, to));
  if (ctx->stack_types.empty() || ctx->stack_types.back() != from)
    raise_error(std::format("Wrong FROM type '{}' - stack last type is '{}'", from, ctx->stack_types.empty() ? std::string_view("empty stack") : ctx->stack_types.back()));
  for (const auto* edge : path->edges) {
    const auto fp = safety() ? edge->safe : edge->unsafe;
    scr->cmds.emplace_back(fp, INT64_C(0));
    scr->note_conversion(fp, edge->from, edge->to);
    ctx->stack_types.back() = edge->to;
  }
  ctx->conversion_cost += path->cost;
}

namespace {
template <typename Failure>
[[noreturn]] void raise_resolution_failure(const std::vector<Failure>& failures, const std::string_view name, const std::string_view current_scope) {
  if (failures.empty()) throw parse_rejected(std::format("Could not find function '{}' for scope type '{}'", name, current_scope));
  // The most telling failure: the highest kind, then the one that got furthest into the source.
  const auto rank = [](const parse_rejected& e) { return std::make_tuple(e.kind, e.positioned(), e.line, e.column); };
  const Failure* chosen = &failures.front();
  for (const auto& f : failures) if (rank(f.error) > rank(chosen->error)) chosen = &f;

  if (chosen->error.kind == rejection::return_type && !chosen->error.positioned()) {
    if (failures.size() == 1) throw chosen->error;
    std::string reasons;
    for (const auto& f : failures) reasons += std::format("{}candidate '{}': {}", reasons.empty() ? "" : "; ", f.signature, f.error.what());
    throw parse_rejected(std::format("Could not resolve function '{}' for scope type '{}': {}", name, current_scope, reasons), rejection::return_type);
  }

  // Other candidates that failed on an error of their own are worth listing; overloads of the
  // wrong type are not.
  std::string others;
  if (chosen->error.kind == rejection::error) {
    for (const auto& f : failures) {
      if (&f == chosen || f.error.kind != rejection::error) continue;
      if (f.error.reason == chosen->error.reason && f.error.line == chosen->error.line && f.error.column == chosen->error.column) continue;
      others += std::format("{}'{}': {}", others.empty() ? "" : "; ", f.signature, f.error.what());
    }
  }
  if (others.empty()) throw chosen->error;
  const auto& e = chosen->error;
  const auto full = std::format("{} (other candidates of '{}': {})", e.what(), name, others);
  if (!e.positioned()) throw parse_rejected(full, e.kind);
  throw parse_rejected(e.reason, e.line, e.column, full, e.kind);
}

// Undoes compilation back to a point. Compiling only appends; the slot tables may also be retyped.
struct compile_checkpoint {
  using parse_ctx = system::parse_context;
  size_t cmds, locs, block_descs, string_pool, conversions, calls, data_slots, cmd_index_fields, dead_context_pushes, warnings;
  std::vector<script_container::argument_data> args, saved, lists;
  std::vector<std::string_view> types, stack_types;
  std::vector<int64_t> scope_stack;
  std::string_view scope_type_upvalue;
  size_t unlimited_func_index;
  // Resource peaks: rejected code must not leave its stack depth behind.
  size_t max_stack_depth, max_child_saved, max_child_lists, max_child_args;
  int64_t conversion_cost;
  // The parse PRNG: rejected code must not shift the states of the chance sites after it.
  prng::xoshiro256starstar::state prng_s;

  compile_checkpoint(const container& c, const parse_ctx& x) :
    cmds(c.cmds.size()), locs(c.locs.size()), block_descs(c.block_descs.size()), string_pool(c.string_pool.size()), conversions(c.conversions.size()), calls(c.calls.size()),
    data_slots(x.data_slots.size()), cmd_index_fields(x.cmd_index_fields.size()), dead_context_pushes(x.dead_context_pushes.size()), warnings(x.warnings.size()),
    args(c.args), saved(c.saved), lists(c.lists), types(c.types), stack_types(x.stack_types), scope_stack(x.scope_stack),
    scope_type_upvalue(x.scope_type_upvalue), unlimited_func_index(x.unlimited_func_index),
    max_stack_depth(x.max_stack_depth), max_child_saved(x.max_child_saved), max_child_lists(x.max_child_lists), max_child_args(x.max_child_args),
    conversion_cost(x.conversion_cost), prng_s(x.prng_s) {}

  void restore(container& c, parse_ctx& x) const {
    c.cmds.resize(cmds);
    c.locs.resize(std::min(locs, c.locs.size()));
    c.block_descs.resize(block_descs);
    c.string_pool.resize(string_pool);
    c.conversions.resize(conversions);
    c.calls.resize(calls);
    c.args = args; c.saved = saved; c.lists = lists; c.types = types;
    x.data_slots.resize(data_slots);
    x.cmd_index_fields.resize(cmd_index_fields);
    x.dead_context_pushes.resize(dead_context_pushes);
    x.warnings.resize(std::min(warnings, x.warnings.size()));
    x.stack_types = stack_types;
    x.scope_stack = scope_stack;
    x.scope_type_upvalue = scope_type_upvalue;
    x.unlimited_func_index = unlimited_func_index;
    x.max_stack_depth = max_stack_depth; x.max_child_saved = max_child_saved;
    x.max_child_lists = max_child_lists; x.max_child_args = max_child_args;
    x.conversion_cost = conversion_cost;
    x.prng_s = prng_s;
  }
};

// Everything the choice of an overload depends on besides the call itself.
std::string resolution_key(const system::parse_context& x, const container& c, const system::command_block& block, const std::string_view& name) {
  std::string key;
  const auto text = [&](const std::string_view v) { const size_t n = v.size(); key.append(reinterpret_cast<const char*>(&n), sizeof(n)); key.append(v); };
  const auto number = [&](const uint64_t v) { key.append(reinterpret_cast<const char*>(&v), sizeof(v)); };
  text(name); text(x.expected_type); text(x.scope_type_upvalue);
  number(uint64_t(x.ftype)); number(x.prev_chaining); number(x.list_index_upvalue);
  number(x.iterated_lists.size()); for (const auto id : x.iterated_lists) number(id);
  number(x.scope_stack.size()); for (const auto id : x.scope_stack) text(x.stack_types[size_t(id)]);
  const auto claimed = [&](const std::vector<const void*>& list) {
    const auto cond = list.empty() ? system::command_block() : block.find("condition");
    return !cond.empty() && std::find(list.begin(), list.end(), cond.data.data()) != list.end();
  };
  number(uint64_t(claimed(x.consumed_conditions)) | uint64_t(claimed(x.delegated_conditions)) << 1);
  for (const auto* table : { &c.args, &c.saved, &c.lists }) {
    number(table->size());
    for (const auto& slot : *table) { text(c.get_string(slot.name)); text(slot.type); }
  }
  return key;
}
}

const system::command_data* system::resolve_function(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& name) const {
  const auto itr = mfuncs.find(std::string(name));
  if (itr == mfuncs.end()) raise_error(std::format("Could not find function '{}'", name));

  const auto current_scope = ctx->current_scope_type();
  const auto void_scope = scope_type_name<void>();
  bool has_exact_scope = false;
  for (const auto& data : itr->second) {
    if (data.expected_scope == current_scope) {
      has_exact_scope = true;
      break;
    }
  }

  struct failure {
    std::string_view signature;
    parse_rejected error;
  };
  std::vector<failure> failures;
  struct candidate { const command_data* data; int64_t return_cost; };
  std::vector<candidate> candidates;

  // Try scoped candidates too. The winning one establishes the scope's type.
  const bool untyped_scope = type_is_element_view(current_scope);
  for (const auto& data : itr->second) {
    if (has_exact_scope) {
      if (data.expected_scope != current_scope) continue;
    } else if (data.expected_scope != void_scope && !untyped_scope) {
      continue;
    }

    int64_t return_conversion_cost = 0;
    const bool boolean_block = data.name == "AND" || data.name == "OR" || data.name == "NAND" || data.name == "NOR";
    const bool return_is_scalar = !boolean_block && (type_is_bool(data.return_type) || type_is_fundamental(data.return_type) || is_arithmetic_type(data.return_type) || type_is_string(data.return_type));
    if (return_is_scalar && !type_is_void(ctx->expected_type) && !type_is_any_type(ctx->expected_type) && !type_is_element_view(ctx->expected_type) && data.return_type != ctx->expected_type) {
      const auto ret_cost = implicit_conversion_cost(data.return_type, ctx->expected_type);
      if (!ret_cost.has_value()) {
        const auto msg = std::format("'{}' returns '{}', which cannot be converted to expected type '{}'", name, data.return_type, ctx->expected_type);
        failures.push_back({ data.function_signature, parse_rejected(msg, rejection::return_type) });
        continue;
      }
      return_conversion_cost = *ret_cost;
    }
    candidates.push_back({ &data, return_conversion_cost });
  }

  const auto compile = [&](const command_data* data) {
    ctx->conversion_cost = 0;
    emitter e{ this, ctx, scr };
    std::invoke(data->init, e, block);
  };

  // A single candidate leaves nothing to choose.
  if (candidates.size() == 1 && failures.empty()) {
    try { compile(candidates.front().data); }
    catch (const parse_rejected&) { throw; }
    catch (const std::exception& ex) { throw parse_rejected(ex.what()); }
    return candidates.front().data;
  }

  const void* const node = block.data.data();
  const bool cacheable = node >= ctx->blocks_begin && node < ctx->blocks_end;
  std::string key;
  if (cacheable) {
    key = resolution_key(*ctx, *scr, block, name);
    if (const auto known = ctx->resolved_calls.find(node); known != ctx->resolved_calls.end()) {
      for (const auto& r : known->second) {
        if (r.key != key) continue;
        if (r.error) std::rethrow_exception(r.error);
        const auto* data = static_cast<const command_data*>(r.data);
        compile(data);
        return data;
      }
    }
  }

  const command_data* best = nullptr;
  int64_t best_cost = 0, best_rank = 0;
  bool best_exact = false, ambiguous = false;
  bool compiled = false;   // the container holds the best candidate's code

  const compile_checkpoint start(*scr, *ctx);
  for (const auto& [data, return_cost] : candidates) {
    if (compiled) { start.restore(*scr, *ctx); compiled = false; }
    try {
      compile(data);
    } catch (const parse_rejected& ex) {
      failures.push_back({ data->function_signature, ex });
      start.restore(*scr, *ctx);
      continue;
    } catch (const std::exception& ex) {
      failures.push_back({ data->function_signature, parse_rejected(ex.what()) });
      start.restore(*scr, *ctx);
      continue;
    }
    // Charge more for converting arguments to keep integer arithmetic intact.
    const int64_t cost = 2 * ctx->conversion_cost + return_cost;
    int64_t rank = 0;
    for (const auto arg_type : data->argument_types) {
      const auto arith = arithmetic_types.find(std::string(arg_type));
      rank += arith == arithmetic_types.end() ? 1000 : arith->second.priority;
    }
    // Break ties on the expected return type before arithmetic rank.
    const bool exact_return = !type_is_void(ctx->expected_type) && data->return_type == ctx->expected_type;
    const auto better = [&] {
      if (cost != best_cost) return cost < best_cost;
      if (exact_return != best_exact) return exact_return;
      return rank < best_rank;
    };
    if (best == nullptr || better()) {
      best = data; best_cost = cost; best_rank = rank; best_exact = exact_return;
      ambiguous = false;
      compiled = true;
    } else {
      if (cost == best_cost && exact_return == best_exact && rank == best_rank) ambiguous = true;
      start.restore(*scr, *ctx);
    }
  }

  const auto remember = [&](const command_data* data, std::exception_ptr error) {
    if (cacheable) ctx->resolved_calls[node].push_back({ std::move(key), data, std::move(error) });
  };

  if (best == nullptr) {
    try {
      raise_resolution_failure(failures, name, current_scope);
    } catch (...) {
      remember(nullptr, std::current_exception());
      throw;
    }
  }

  if (ambiguous) {
    try {
      raise_error(std::format("Ambiguous overload for function '{}' in scope type '{}'", name, current_scope));
    } catch (...) {
      remember(nullptr, std::current_exception());
      throw;
    }
  }

  remember(best, nullptr);
  if (!compiled) compile(best);
  return best;
}

void system::scope_exit(parse_ctx* ctx, container* scr, const size_t count) const {
  for (size_t i = 0; i < count; ++i) {
    const int64_t index = ctx->scope_stack.back();
    ctx->scope_stack.pop_back();
    push_basic_function(ctx, scr, basicf::erase, index);
    ctx->erase(index);
  }
}

void system::register_function(command_data data) {
  if (data.type == command_data::ftype::invalid) raise_error(std::format("Cannot register '{}' with function type 'invalid'", data.name));

  if (data.type == command_data::ftype::function_t) {
    if (!text::is_valid_function_name(data.name)) raise_error(std::format("'{}' is not valid function name", data.name));
  } else {
    if (!text::is_valid_operator_name(data.name)) raise_error(std::format("'{}' is not valid function name", data.name));
    if (text::has_common_symbols(data.name) && text::has_special_symbols(data.name))
      raise_error(std::format("Do not mix math operator symbols and common function name"));
  }

  auto itr = mfuncs.find(data.name);
  if (itr == mfuncs.end()) {
    itr = mfuncs.emplace(std::make_pair(data.name, std::vector<command_data>{})).first;
  } else {
    if (itr->second.empty()) raise_error(std::format("'{}' empty?", data.name));
    if (data.type != itr->second.front().type) 
      raise_error(std::format("Cannot register several functions '{}' with defferent types", data.name));
    if (data.type == command_data::ftype::operator_t) {
      const auto& another = itr->second.front();
      const bool invalid_state = 
        data.priority != another.priority || 
        data.arg_count != another.arg_count ||
        data.assoc != another.assoc;

      if (invalid_state) 
        raise_error(std::format("Operators props must be the same for all overloaded operators ({},{},{}) != ({},{},{})", data.priority, data.arg_count, static_cast<uint32_t>(data.assoc), another.priority, another.arg_count, static_cast<uint32_t>(another.assoc)));
    }
  }

  for (const auto& overload : itr->second) {
    if (overload.expected_scope == data.expected_scope && overload.argument_types == data.argument_types) {
      raise_error(std::format("'{}' is already registered for scope '{}' and signature '{}'", data.name, data.expected_scope, data.function_signature));
    }
  }

  data.builtin = registering_builtins;
  itr->second.push_back(std::move(data));
}

bool system::is_builtin_function(const std::string_view& name) const {
  const auto itr = mfuncs.find(std::string(name));
  if (itr == mfuncs.end()) return false;
  for (const auto& overload : itr->second) {
    if (!overload.builtin) return false;
  }
  return true;
}

void system::reserve_from_hint(container* scr, const size_t block_count, const size_t token_bytes) const {
  // Reserve extra command and location slots for lowering and conversions.
  scr->block_descs.reserve(scr->block_descs.size() + block_count);
  const size_t cmd_hint = scr->cmds.size() + block_count + block_count / 2;
  scr->cmds.reserve(cmd_hint);
  scr->locs.reserve(cmd_hint);
  scr->string_pool.reserve(scr->string_pool.size() + token_bytes);
}

auto system::begin_description(const parse_ctx* ctx, const container* scr, const command_block& block) const -> description_start {
  const bool has_position = !block.empty() && block.line() != 0;
  return { scr->block_descs.size(), scr->cmds.size(), ctx->stack_types.size(),
           has_position ? block.line() : ctx->source_line, has_position ? block.column() : ctx->source_column };
}

void system::setup_block_description(
  parse_ctx* ctx,
  container* scr,
  const std::string_view& token,
  const std::string_view& custom_desc,
  const description_start& start,
  const container::description_node_kind explicit_kind,
  const command_data* resolved
) const {
  using sv_t = script_container::string_ref;
  sv_t tok{};
  sv_t cd{};
  auto kind = explicit_kind;

  if (token == "__empty_lvalue") {
    tok = { SIZE_MAX, SIZE_MAX };
  } else {
    basicf id = basicf::invalid;
    if (token == "__object_block") id = basicf::object_block;
    else if (token == "__string_block") id = basicf::string_block;
    else if (token == "__effect_block") id = basicf::effect_block;
    else id = find_basicf(token);
    if (id == basicf::invalid) tok = store_string(scr, token);
    else tok = { static_cast<size_t>(id), SIZE_MAX };
  }

  if (custom_desc.empty()) {
    cd = { SIZE_MAX, SIZE_MAX };
  } else {
    const basicf id = find_basicf(custom_desc);
    if (id == basicf::invalid) cd = store_string(scr, custom_desc);
    else cd = { static_cast<size_t>(id), SIZE_MAX };
  }

  const int64_t scope_index = ctx->scope_stack.empty() ? -1 : ctx->scope_stack.back();
  const size_t size = scr->block_descs.size() - start.node + 1;
  const size_t index = scr->cmds.size()-1;
  if (kind == container::description_node_kind::unknown) {
    script_float_t number = 0;
    script_int_t integer = 0;
    if (text::is_bool(token) || parse_integer_literal(token, integer) == integer_literal::valid || text::is_number(token, number)) {
      kind = container::description_node_kind::literal;
    } else if (token == "condition" || token == "value" || token == "weight") {
      kind = container::description_node_kind::argument;
    } else if (token == "select" || token == "sequence" || token == "switch" || token == "random" || token == "value_or") {
      kind = container::description_node_kind::control_flow;
    } else if (
      token == "AND" || token == "OR" || token == "NAND" || token == "NOR" ||
      token == "__effect_block" || token == "__string_block" || token == "__object_block" ||
      token == to_string(basicf::AND) || token == to_string(basicf::OR) || token == to_string(basicf::ADD) ||
      token == to_string(basicf::MUL) || token == to_string(basicf::effect_block) ||
      token == to_string(basicf::string_block) || token == to_string(basicf::object_block)
    ) {
      kind = container::description_node_kind::block;
    } else if (resolved != nullptr) {
      kind = resolved->description_kind;
    } else if (!token.empty()) {
      kind = container::description_node_kind::literal;
    }
  }

  const bool has_value = ctx->stack_types.size() > start.stack && !ctx->is_ignore();
  scr->block_descs.push_back({
    tok, cd, size, 0, index, start.cmd, scr->cmds.size(), scope_index, start.stack, has_value ? ctx->top() : std::string_view(), kind,
    uint32_t(start.line), uint32_t(start.column)
  });

  const size_t current_index = scr->block_descs.size() - 1;
  size_t offset = 1;
  size_t counter = 0;
  while (offset < size) {
    offset += scr->block_descs[current_index - offset].size;
    counter += 1;
  }

  scr->block_descs[current_index].args_count = counter;

  // Children already own their locations. Stamp this node's trailing commands.
  const script_container::src_loc loc{ static_cast<uint32_t>(ctx->source_line), static_cast<uint32_t>(ctx->source_column) };
  if (scr->locs.size() < scr->cmds.size()) scr->locs.resize(scr->cmds.size(), loc);
}

namespace {

// The pushed type may be static or come from the current frame.
enum class push_kind : uint8_t {
  none, b_bool, b_double, b_int64, b_string,
  root,           // scr->args[0].type   (pushroot)
  arg_indexed,    // scr->args[arg].type  (pusharg / pushargvalue)
  saved_indexed,  // scr->saved[arg].type (pushctxvalue)
  same_as_top,    // duplicate the current stack top (current)
  thisarg, thisctx, thisctxlist,
};

// The instruction table defines handlers and stack effects. A null handler marks a structural op.
struct insn_info {
  function_t safe = nullptr;
  function_t unsafe = nullptr;
  uint8_t   pops = 0;            // type-slots popped before the push
  push_kind pushes = push_kind::none;
  bool      has_return = false;  // currently unused (was a command_description flag; left for the table's completeness)
  uint8_t   arg_count = 0;       // currently unused (was a command_description flag)
};

constexpr size_t basicf_count = static_cast<size_t>(basicf::invalid) + 1;

constexpr std::array<insn_info, basicf_count> make_insn_table() {
  std::array<insn_info, basicf_count> t{};
  using pk = push_kind;
  auto row = [&](basicf id, function_t s, function_t u, uint8_t pops, pk pushes, bool ret, uint8_t ac) {
    t[static_cast<size_t>(id)] = insn_info{ s, u, pops, pushes, ret, ac };
  };
  //  basicf                  safe              unsafe                 pops  pushes           ret    args
  row(basicf::jump,          &jump,            &jump,                  0,    pk::none,        false, 0);
  row(basicf::andbin,        &andbin,          &andbin_unsafe,         2,    pk::b_bool,      true,  2);
  row(basicf::sum,           &sum,             &sum_unsafe,            2,    pk::b_double,    true,  2);
  row(basicf::sumi,          &sumi,            &sumi_unsafe,           2,    pk::b_int64,     true,  2);
  row(basicf::mul,           &mul,             &mul_unsafe,            2,    pk::b_double,    true,  2);
  row(basicf::sumsetstack,   &sumsetstack,     &sumsetstack_unsafe,    0,    pk::none,        false, 0);
  row(basicf::mulsetstack,   &mulsetstack,     &mulsetstack_unsafe,    0,    pk::none,        false, 0);
  row(basicf::cmpeq2,        &cmpeq2,          &cmpeq2_unsafe,         0,    pk::b_bool,      true,  0);
  row(basicf::cmplesseqd2,   &cmplesseqd2,     &cmplesseqd2_unsafe,    0,    pk::b_bool,      true,  0);
  row(basicf::notfn,         &invb,            &invb_unsafe,           1,    pk::b_bool,      true,  1);
  row(basicf::unary_plus,    &pos,             &pos_unsafe,            1,    pk::b_double,    true,  1);
  row(basicf::unary_minus,   &neg,             &neg_unsafe,            1,    pk::b_double,    true,  1);
  row(basicf::andjump,       &andjump,         &andjump_unsafe,        2,    pk::b_bool,      true,  2);
  row(basicf::orjump,        &orjump,          &orjump_unsafe,         2,    pk::b_bool,      false, 2);
  row(basicf::condjump,      &condjump,        &condjump_unsafe,       1,    pk::none,        false, 1);
  row(basicf::condjump_get,  &condjump_get,    &condjump_get_unsafe,   0,    pk::none,        false, 0);
  row(basicf::condjumpt_get, &condjumpt_get,   &condjumpt_get_unsafe,  0,    pk::none,        false, 0);
  row(basicf::pushbool,      &pushbool,        &pushbool,              0,    pk::b_bool,      true,  0);
  row(basicf::pushvalue,     &pushvalue,       &pushvalue,             0,    pk::b_double,    true,  0);
  row(basicf::chance,        &pushchance,      &pushchance,            0,    pk::b_double,    true,  0);
  row(basicf::pushint,       &pushint,         &pushint,               0,    pk::b_int64,     true,  0);
  row(basicf::pushstring,    &pushstring,      &pushstring,            0,    pk::b_string,    true,  0);
  row(basicf::pushroot,      &pushroot,        &pushroot,              0,    pk::root,        true,  0);
  row(basicf::pushthis,      &pushthis,        &pushthis,              0,    pk::none,        true,  0); // pushes outside this fn
  row(basicf::pushprev,      &pushprev,        &pushprev,              0,    pk::none,        true,  0); // pushes outside this fn
  row(basicf::pushreturn,    &pushreturn,      &pushreturn,            1,    pk::none,        false, 1);
  row(basicf::pusharg,       &pusharg,         &pusharg,               0,    pk::arg_indexed, true,  0);
  row(basicf::pushinvalid,   &pushinvalid,     &pushinvalid,           0,    pk::none,        true,  0);
  row(basicf::argcontext,    &pushargcontext,  &pushargcontext,        0,    pk::thisarg,     true,  0);
  row(basicf::context,       &pushcontext,     &pushcontext,           0,    pk::thisctx,     true,  0);
  row(basicf::erase,         &erase,           &erase,                 0,    pk::none,        false, 0);
  row(basicf::erase_range,   &erase_range,     &erase_range,           0,    pk::none,        false, 0);
  row(basicf::current,       &pushcurrent,     &pushcurrent,           0,    pk::same_as_top, true,  0);
  row(basicf::pushargvalue,  &pushargvalue,    &pushargvalue,          0,    pk::arg_indexed, true,  0);
  row(basicf::setargrvalue,  &setargrvalue,    &setargrvalue,          1,    pk::none,        false, 0);
  row(basicf::setarglvalue,  &setarglvalue,    &setarglvalue,          0,    pk::none,        false, 0);
  row(basicf::pushctxvalue,  &pushctxvalue,    &pushctxvalue,          0,    pk::saved_indexed,true,0);
  row(basicf::savectxrvalue, &savectxrvalue,   &savectxrvalue,         1,    pk::none,        false, 0);
  row(basicf::savectxlvalue, &savectxlvalue,   &savectxlvalue,         0,    pk::none,        false, 0);
  row(basicf::pushlist,      &pushlist,        &pushlist,              0,    pk::thisctxlist, true,  0);
  return t;
}

constexpr auto insn_table = make_insn_table();

}  // namespace

basicf find_basicf_by_fp(function_t fp) noexcept {
  if (fp == nullptr) return basicf::invalid;
  for (size_t k = 0; k < basicf_count; ++k) {
    if (insn_table[k].safe == fp || insn_table[k].unsafe == fp) return static_cast<basicf>(k);
  }
  // `jumpinvalid` is emitted for nullable object-block children but labelled as a condjump.
  if (fp == &jumpinvalid) return basicf::condjump;
  return basicf::invalid;
}

detail::stack_effect detail::basic_stack_effect(const basicf id) noexcept {
  const auto& info = insn_table[static_cast<size_t>(id)];
  return { info.pops, info.pushes != push_kind::none || id == basicf::pushthis || id == basicf::pushprev || id == basicf::pushinvalid };
}

size_t system::push_basic_function(parse_ctx* ctx, container* scr, const basicf id, const int64_t arg) const {
  function_name_changer fnc(ctx, to_string(id));

  const auto& info = insn_table[static_cast<size_t>(id)];
  if (info.safe == nullptr) raise_error(std::format("'{}' is not supported here", to_string(id)));

  scr->cmds.push_back(container::command(safety() ? info.safe : info.unsafe, arg));

  for (uint8_t i = 0; i < info.pops; ++i) ctx->pop();
  switch (info.pushes) {
    case push_kind::none:                                              break;
    case push_kind::b_bool:        ctx->push<bool>();                  break;
    case push_kind::b_double:      ctx->push<double>();                break;
    case push_kind::b_int64:       ctx->push<int64_t>();               break;
    case push_kind::b_string:      ctx->push<std::string_view>();      break;
    case push_kind::root:          ctx->push(scr->args[0].type);       break;
    case push_kind::arg_indexed:   ctx->push(scr->args[arg].type);     break;
    case push_kind::saved_indexed: ctx->push(scr->saved[arg].type);    break;
    case push_kind::same_as_top:
      if (ctx->stack_types.empty()) raise_error(std::format("Trying to use 'pushcurrent' function on an empty stack"));
      ctx->push(ctx->stack_types.back());
      break;
    case push_kind::thisarg:       ctx->push<internal::thisarg>();     break;
    case push_kind::thisctx:       ctx->push<internal::thisctx>();     break;
    case push_kind::thisctxlist:   ctx->push<internal::thisctxlist>(); break;
  }

  return scr->cmds.size()-1;
}

size_t system::emitter::emit(const basicf op, const int64_t arg) const { return sys->push_basic_function(ctx, scr, op, arg); }
size_t system::emitter::emit_string(const std::string_view& str) const { return sys->push_string(ctx, scr, str); }
void system::emitter::warn(std::string msg) const { ctx->warnings.push_back(std::move(msg)); }
system::emitter::label system::emitter::make_label() const { return label{}; }
void system::emitter::jump_to(const basicf op, label& l) const { l.sites.push_back(emit(op, 0)); }
void system::emitter::mark(label& l, const size_t cmd_index) const { l.sites.push_back(cmd_index); }
void system::emitter::bind(label& l) const {
  const size_t target = scr->cmds.size();
  for (const size_t site : l.sites) {
    scr->cmds[site].arg = target;
    sys->record_cmd_index(ctx, site);
  }
}

size_t system::push_string(parse_ctx* ctx, container* scr, const std::string_view& str) const {
  const auto stored = store_string(scr, str);
  push_basic_function(ctx, scr, basicf::pushstring, packstrid(uint32_t(stored.start), uint32_t(stored.count)));
  return 1;
}

auto system::store_string(container* scr, const std::string_view& str) const -> script_container::string_ref {
  using sv_t = script_container::string_ref;
  if (str.empty()) return sv_t{ 0, 0 };

  // Reuse a matching byte range or append to the pool.
  if (!check_value(str.size(), packed_size_bit_size))
    raise_error(std::format("String '{}' size in script string cannot be packed in {} bits", str, packed_size_bit_size));

  size_t pos = scr->string_pool.find(str.data(), 0, str.size());
  if (pos == std::string::npos) {
    pos = scr->string_pool.size();
    if (!check_value(pos, packed_pos_bit_size)) raise_error(std::format("String '{}' position in script string pool cannot be packed in {} bits", str, packed_pos_bit_size));
    scr->string_pool.append(str);
  } else if (!check_value(pos, packed_pos_bit_size)) {
    raise_error(std::format("String '{}' position in script string pool cannot be packed in {} bits", str, packed_pos_bit_size));
  }
  return sv_t{ pos, str.size() };
}

void system::compact_source_storage(container* scr) const {
  if (scr == nullptr) return;

  // Release the string pool's spare capacity.
  scr->string_pool.shrink_to_fit();
}

std::string_view system::static_string_arg(const command_block& block, const std::string_view& name) const {
  if (block.empty()) return std::string_view();
  if (block.braced_args()) {
    raise_error(std::format("'{}' expects a static string token, not a script block", name));
  }
  if (block.args_count() == 0 && block.size() == 1 && !block.nullable()) return block.name();
  if (block.args_count() != 1 || block.size() != 2) {
    raise_error(std::format("'{}' expects exactly one static string token", name));
  }

  const auto arg = command_block(block, 1);
  if (arg.empty() || arg.args_count() != 0 || arg.size() != 1 || arg.nullable()) {
    raise_error(std::format("'{}' expects a static string token, not a script block", name));
  }

  return arg.name();
}

std::optional<int64_t> system::resolve_enum(const std::string_view& enum_type, const std::string_view& value) const {
  const auto itr = enums.find(std::string(enum_type));
  if (itr == enums.end()) return std::nullopt;
  return std::invoke(itr->second, value);
}

std::optional<int64_t> system::resolve_enum(const std::string_view& value) const {
  std::optional<int64_t> result;
  for (const auto& [_, fn] : enums) {
    const auto val = std::invoke(fn, value);
    if (!val.has_value()) continue;
    if (result.has_value() && *result != *val) raise_error(std::format("Enum literal '{}' is ambiguous", value));
    result = val;
  }
  return result;
}

size_t system::push_enum_literal(parse_ctx* ctx, container* scr, const std::string_view& enum_type, const std::string_view& value) const {
  const auto val = enum_type.empty() ? resolve_enum(value) : resolve_enum(enum_type, value);
  if (!val.has_value()) {
    if (enum_type.empty()) raise_error(std::format("Could not find enum value '{}'", value));
    raise_error(std::format("Could not find value '{}' in registered enum type '{}'", value, enum_type));
  }

  push_basic_function(ctx, scr, basicf::pushint, *val);
  return 1;
}

namespace {

// A constant retains its script type until codegen applies a conversion.
struct const_value {
  enum class kind { boolean, integer, number };
  kind type;
  bool b = false;
  script_int_t i = 0;
  script_float_t n = 0;

  static const_value boolean(const bool v) noexcept { return { kind::boolean, v, 0, 0 }; }
  static const_value integer(const script_int_t v) noexcept { return { kind::integer, false, v, 0 }; }
  static const_value number(const script_float_t v) noexcept { return { kind::number, false, 0, v }; }

  bool is_bool() const noexcept { return type == kind::boolean; }
  bool is_integer() const noexcept { return type == kind::integer; }
  bool is_number() const noexcept { return type == kind::number; }
  bool is_numeric() const noexcept { return type != kind::boolean; }
  // Use the same widening conversion as runtime codegen.
  script_float_t as_float() const noexcept { return type == kind::integer ? script_float_t(i) : n; }
};

// Use unsigned arithmetic to match runtime wrapping.
using script_uint_t = std::make_unsigned_t<script_int_t>;
script_int_t wrap_add(const script_int_t a, const script_int_t b) noexcept { return script_int_t(script_uint_t(a) + script_uint_t(b)); }
script_int_t wrap_sub(const script_int_t a, const script_int_t b) noexcept { return script_int_t(script_uint_t(a) - script_uint_t(b)); }
script_int_t wrap_mul(const script_int_t a, const script_int_t b) noexcept { return script_int_t(script_uint_t(a) * script_uint_t(b)); }

// Fold literal expressions over built-in operators before overload resolution.
std::optional<const_value> try_eval_const(const system& sys, const system::command_block& block) {
  if (block.empty()) return std::nullopt;

  const auto name = block.name();
  if (block.args_count() == 0 && block.size() == 1) {
    if (block.string_literal()) return std::nullopt;
    if (text::is_bool(name)) return const_value::boolean(text::as_bool(name));
    // Parse integers before floating-point literals, as in dispatch_node.
    script_int_t i = 0;
    switch (parse_integer_literal(name, i)) {
      case integer_literal::valid: return const_value::integer(i);
      case integer_literal::out_of_range: return std::nullopt;   // dispatch_node rejects it
      case integer_literal::none: break;
    }
    if (script_float_t v = 0; text::is_number(name, v)) return const_value::number(v);
    return std::nullopt;
  }

  // Leave names with consumer overloads to normal codegen.
  if (!sys.is_builtin_function(name)) return std::nullopt;

  std::vector<const_value> args;
  args.reserve(block.args_count());
  for (const auto& child : block.children()) {
    auto v = try_eval_const(sys, child);
    if (!v) return std::nullopt;
    args.push_back(*v);
  }
  if (args.empty()) return std::nullopt;

  const bool all_numeric = std::all_of(args.begin(), args.end(), [](const const_value& v) { return v.is_numeric(); });
  const bool all_integer = std::all_of(args.begin(), args.end(), [](const const_value& v) { return v.is_integer(); });
  const bool all_bool = std::all_of(args.begin(), args.end(), [](const const_value& v) { return v.is_bool(); });

  // Start with the first operand to match runtime association and preserve signed zero.
  if (name == "ADD" || name == "MUL") {
    if (!all_numeric) return std::nullopt;
    const bool product = name == "MUL";
    if (all_integer) {
      script_int_t r = args[0].i;
      for (size_t k = 1; k < args.size(); ++k) r = product ? wrap_mul(r, args[k].i) : wrap_add(r, args[k].i);
      return const_value::integer(r);
    }
    script_float_t r = args[0].as_float();
    for (size_t k = 1; k < args.size(); ++k) r = product ? r * args[k].as_float() : r + args[k].as_float();
    return const_value::number(r);
  }

  if (name == "AND" || name == "NAND" || name == "OR" || name == "NOR") {
    if (!all_bool) return std::nullopt;
    const bool disjunction = name == "OR" || name == "NOR";
    const bool negated = name == "NAND" || name == "NOR";
    bool r = args[0].b;
    for (size_t k = 1; k < args.size(); ++k) r = disjunction ? (r || args[k].b) : (r && args[k].b);
    return const_value::boolean(negated ? !r : r);
  }

  if (args.size() == 1) {
    if (args[0].is_integer()) {
      if (name == "unary_plus") return const_value::integer(args[0].i);
      if (name == "unary_minus") return const_value::integer(wrap_sub(0, args[0].i));
    }
    if (args[0].is_number()) {
      if (name == "unary_plus") return const_value::number(+args[0].n);
      if (name == "unary_minus") return const_value::number(-args[0].n);
    }
    if (args[0].is_bool() && name == "not") return const_value::boolean(!args[0].b);
    return std::nullopt;
  }

  if (args.size() != 2) return std::nullopt;

  if (all_integer) {
    const auto l = args[0].i;
    const auto r = args[1].i;
    if (name == "+") return const_value::integer(wrap_add(l, r));
    if (name == "-") return const_value::integer(wrap_sub(l, r));
    if (name == "*") return const_value::integer(wrap_mul(l, r));
    // Both cases raise at runtime, so folding them would turn a script error into a compile error.
    if (name == "%") return r == 0 ? std::nullopt : std::optional(const_value::integer(r == -1 ? 0 : l % r));
    if (name == ">") return const_value::boolean(l > r);
    if (name == "<") return const_value::boolean(l < r);
    if (name == ">=") return const_value::boolean(l >= r);
    if (name == "<=") return const_value::boolean(l <= r);
    if (name == "==") return const_value::boolean(l == r);
    if (name == "!=") return const_value::boolean(l != r);
    // `/` has no integer overload: fall through to the floating-point rules below.
    if (name != "/") return std::nullopt;
  }

  if (all_numeric) {
    const auto l = args[0].as_float();
    const auto r = args[1].as_float();
    if (name == "+") return const_value::number(l + r);
    if (name == "-") return const_value::number(l - r);
    if (name == "*") return const_value::number(l * r);
    if (name == "/") return const_value::number(l / r);
    if (name == "%") return const_value::number(std::fmod(l, r));
    if (name == ">") return const_value::boolean(l > r);
    if (name == "<") return const_value::boolean(l < r);
    if (name == ">=") return const_value::boolean(l >= r);
    if (name == "<=") return const_value::boolean(l <= r);
    // Matches the runtime double comparison (raweqd), which is tolerance-based.
    if (name == "==") return const_value::boolean(std::abs(l - r) < EPSILON);
    // The runtime computes `!=` as `!raweqd`; `abs(l - r) >= EPSILON` would be false for NaN.
    if (name == "!=") return const_value::boolean(!(std::abs(l - r) < EPSILON));
    return std::nullopt;
  }

  if (all_bool) {
    if (name == "and") return const_value::boolean(args[0].b && args[1].b);
    if (name == "or") return const_value::boolean(args[0].b || args[1].b);
    if (name == "==") return const_value::boolean(args[0].b == args[1].b);
    if (name == "!=") return const_value::boolean(args[0].b != args[1].b);
  }

  return std::nullopt;
}

}  // namespace

size_t system::dispatch_node(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_lvalue) const {
  try {
    return dispatch_node_impl(ctx, scr, block, override_lvalue);
  } catch (const parse_rejected& e) {
    if (e.positioned() || block.empty() || block.line() == 0) throw;
    throw positioned_error(e.reason, block.line(), block.column(), e.what(), e.kind);
  }
}

size_t system::dispatch_node_impl(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_lvalue) const {
  if (block.empty()) return 0;

  // Locate the parent's commands before dispatching the child.
  if (scr->locs.size() < scr->cmds.size())
    scr->locs.resize(scr->cmds.size(), script_container::src_loc{ uint32_t(ctx->source_line), uint32_t(ctx->source_column) });
  // A synthetic block (the root, an implicit combinator) has no position of its own.
  const bool has_position = block.line() != 0;
  source_position_changer spc(ctx, has_position ? block.line() : ctx->source_line, has_position ? block.column() : ctx->source_column);

  const auto node = begin_description(ctx, scr, block);

  const auto exp_t = ctx->expected_type;
  const bool any_type_expected = type_is_any_type(exp_t);

  if (override_lvalue.empty()) {
    if (auto v = try_eval_const(*this, block)) {
      // Only fold into a compatible context, charging for any widening conversion.
      const auto int_to_float = v->is_integer() && !any_type_expected && type_is_floating_point(exp_t)
        ? find_conversion_path(utils::type_name<script_int_t>(), exp_t) : std::nullopt;
      const bool as_float = int_to_float.has_value();
      const bool fits =
        v->is_bool()    ? any_type_expected || type_is_bool(exp_t) :
        v->is_integer() ? any_type_expected || type_is_integral(exp_t) || as_float :
                          any_type_expected || type_is_floating_point(exp_t);
      if (fits) {
        set_function_type sft(ctx, function_type::rvalue);
        if (v->is_bool()) push_basic_function(ctx, scr, basicf::pushbool, v->b);
        else if (v->is_integer() && !as_float) push_basic_function(ctx, scr, basicf::pushint, v->i);
        else if (as_float) {
          push_basic_function(ctx, scr, basicf::pushvalue, pack_float(script_float_t(v->i)));
          ctx->conversion_cost += int_to_float->cost;
        }
        else push_basic_function(ctx, scr, basicf::pushvalue, pack_float(v->n));
        setup_block_description(ctx, scr, block.name(), std::string_view(), node);
        return block.size();
      }
    }
  }
  
  auto funcname = block.name();
  if (block.args_count() == 0 && block.size() == 1) { // rvalue
    if (funcname == "condition") raise_error(std::format("'condition' is not allowed here"));

    if (block.string_literal()) {
      set_function_type sft(ctx, function_type::rvalue);
      push_string(ctx, scr, block.name());
      setup_block_description(ctx, scr, block.name(), std::string_view(), node);
      return 1;
    }

    // A bare synthetic name denotes an empty block.
    if (funcname == "__effect_block" || funcname == "__string_block" || funcname == "__object_block" || funcname == "__empty_lvalue") {
      if (!type_is_void(exp_t)) raise_error("An empty block produces no value");
      ctx->push<ignore_value>();
      return 1;
    }

    if (text::is_bool(funcname)) {
      set_function_type sft(ctx, function_type::rvalue);
      push_basic_function(ctx, scr, basicf::pushbool, text::as_bool(funcname));
      setup_block_description(ctx, scr, block.name(), std::string_view(), node);
      return 1;
    }

    // Integer syntax stays integer, even in a floating-point context.
    script_int_t val = 0;
    const auto literal = parse_integer_literal(funcname, val);
    if (literal == integer_literal::out_of_range) raise_error(integer_literal_out_of_range_message(funcname));
    if (literal == integer_literal::valid) {
      set_function_type sft(ctx, function_type::rvalue);
      push_basic_function(ctx, scr, basicf::pushint, val);
      setup_block_description(ctx, scr, block.name(), std::string_view(), node);
      return 1;
    }

    if (script_float_t val; text::is_number(funcname, val)) {
      set_function_type sft(ctx, function_type::rvalue);
      push_basic_function(ctx, scr, basicf::pushvalue, pack_float(val));
      setup_block_description(ctx, scr, block.name(), std::string_view(), node);
      return 1;
    }

    {
      set_function_type sft(ctx, function_type::lvalue);

      std::array<rpn_conversion_ctx::block, 16 * 3+1> arr;
      auto [local_fname, count] = ctx->rpn_ctx.convert_scope(funcname, arr.data(), arr.size(), ctx->source_line, ctx->source_column);
      funcname = ctx->rpn_ctx.token_text(local_fname);

      if (count == 0) {
        const auto& itr = mfuncs.find(std::string(block.name()));
        if (
          itr == mfuncs.end() &&
          !type_is_string(exp_t) &&
          (type_is_fundamental(exp_t) || any_type_expected) &&
          resolve_enum(block.name()).has_value()
        ) {
          set_function_type sft(ctx, function_type::rvalue);
          push_enum_literal(ctx, scr, std::string_view(), block.name());
          setup_block_description(ctx, scr, block.name(), std::string_view(), node);
          return 1;
        } else if (itr == mfuncs.end() && exp_t == utils::type_name<std::string_view>()) {
          set_function_type sft(ctx, function_type::rvalue);
          push_string(ctx, scr, block.name());
          setup_block_description(ctx, scr, block.name(), std::string_view(), node);
          return 1;
        } else if (itr == mfuncs.end() && any_type_expected) {
          set_function_type sft(ctx, function_type::rvalue);
          push_string(ctx, scr, block.name());
          setup_block_description(ctx, scr, block.name(), std::string_view(), node);
          return 1;
        } else if (itr == mfuncs.end()) raise_error(std::format("Could not find function '{}'", block.name()));

        set_function_type sft(ctx, function_type::rvalue);
        function_name_changer fnc(ctx, block.name());

        const command_data* data = resolve_function(ctx, scr, block, block.name());
        const size_t count = block.size();
        setup_block_description(ctx, scr, block.name(), std::string_view(), node, container::description_node_kind::unknown, data);
        return count;
      }

      if (local_fname.offset != SIZE_MAX) {
        for (size_t i = 0; i < count; i += rpn_block_direct_child_count(arr.data() + i, count - i) + 1) {
          arr[i].size += 1;
        }

        arr[count] = rpn_conversion_ctx::block{ local_fname, 1 };
        count += 1;
      }
      
      bool has_invalid_func_name = false;
      command_block cb(std::span(arr.data(), count), &ctx->rpn_ctx.token_storage);
      if (any_type_expected) {
        size_t curindex = 1;
        while (curindex < cb.size() && !has_invalid_func_name) {
          const auto block = command_block(cb, curindex);
          curindex += block.size();
          const auto& itr = mfuncs.find(std::string(block.name()));
          has_invalid_func_name = itr == mfuncs.end();
        }
      }

      if (has_invalid_func_name) {
        set_function_type sft(ctx, function_type::rvalue);
        push_string(ctx, scr, block.name());
        setup_block_description(ctx, scr, block.name(), std::string_view(), node);
        return 1;
      } else {
        return dispatch_node(ctx, scr, cb);
      }
    }
  }

  auto prevname = funcname;
  if (!override_lvalue.empty()) funcname = override_lvalue;

  const bool is_not_overriden = override_lvalue.empty();
  const bool is_condition = block.name() == "condition";
  if (is_condition && is_not_overriden)
    raise_error("'condition' is not allowed here; it guards an effect block, a term of ADD, MUL, AND or OR, or a body of select/sequence/switch/random");
  const bool is_subblock = funcname == "__empty_lvalue";
  if (is_subblock) {
    auto curid = basicf::object_block;
    if (type_is_bool(exp_t)) curid = basicf::AND;
    else if (type_is_fundamental(exp_t) || is_arithmetic_type(exp_t)) curid = basicf::ADD;
    else if (type_is_string(exp_t)) curid = basicf::string_block;
    else if (type_is_void(exp_t)) curid = basicf::effect_block;

    const size_t count = fold_block(ctx, scr, block, curid);
    const auto cd = block.find(custom_description_constant);
    setup_block_description(ctx, scr, to_string(curid), static_string_arg(cd, custom_description_constant), node);
    return count;
  }

  const bool is_effect_block = funcname == "__effect_block";
  const bool is_string_block = funcname == "__string_block";
  const bool is_object_block = funcname == "__object_block";
  const bool is_special_case = is_effect_block || is_string_block || is_object_block;
  if (is_special_case) {
    auto curid = basicf::effect_block;
    if (is_string_block) curid = basicf::string_block;
    if (is_object_block) curid = basicf::object_block;

    const size_t count = fold_block(ctx, scr, block, curid);
    const auto cd = block.find(custom_description_constant);
    setup_block_description(ctx, scr, funcname, static_string_arg(cd, custom_description_constant), node);
    return count;
  }

  const std::string desc_name(prevname);
  const auto cd_before_resolve = block.find(custom_description_constant);
  const std::string custom_desc_before_resolve(static_string_arg(cd_before_resolve, custom_description_constant));

  function_name_changer fnc(ctx, prevname);
  set_function_type sft(ctx, function_type::lvalue);
  const command_data* data = resolve_function(ctx, scr, block, funcname);

  if (is_subblock || is_condition || is_not_overriden) {
    setup_block_description(ctx, scr, desc_name, custom_desc_before_resolve, node, container::description_node_kind::unknown, data);
  }

  return block.size();
}

system::condition_claim::condition_claim(std::vector<const void*>& list, const command_block& cond) : list(&list), active(!cond.empty()) {
  if (active) list.push_back(cond.data.data());
}

system::condition_claim::~condition_claim() noexcept {
  if (active) list->pop_back();
}

bool system::condition_consumed(const parse_ctx* ctx, const command_block& cond) noexcept {
  const auto& list = ctx->consumed_conditions;
  return !cond.empty() && std::find(list.begin(), list.end(), cond.data.data()) != list.end();
}

bool system::child_folds_own_condition(const command_block& child) const {
  const auto name = child.name();
  if (name == "__empty_lvalue") return true;
  if (child.args_count() == 0) return false;
  if (name == "this" || name == "prev" || name == "outer") return true;
  const auto itr = mfuncs.find(std::string(name));
  if (itr == mfuncs.end() || itr->second.empty()) return false;
  // Every overload has to open a real object scope; `ctx`, `ctx:list` and `ctx:arg` are service
  // scopes whose condition stays with the object that holds them.
  return std::all_of(itr->second.begin(), itr->second.end(), [](const command_data& d) {
    const auto t = d.return_type;
    return type_is_object(t) && !type_is_any_type(t) && t != utils::type_name<internal::thisctx>() &&
           t != utils::type_name<internal::thisctxlist>() && t != utils::type_name<internal::thisarg>();
  });
}

size_t system::fold_block(parse_ctx* ctx, container* scr, const command_block& block, const basicf id) const {
  if (block.args_count() == 0 && block.size() == 1) {
    // A bare combinator is empty. Redispatch would recurse.
    if (id != basicf::invalid && block.name() == to_string(id)) raise_error(std::format("'{}' produces no value", block.name()));
    return dispatch_node(ctx, scr, block);
  }

  // The block's own `condition`, checked here - after a scope call has entered its scope, so in
  // `liege = { condition = ..., ... }` the condition sees liege - unless a parent or a clause already
  // evaluated it. Only the enclosing block can make sense of a skipped value, so a value block may be
  // skipped only where its parent delegated the condition (it then reads the invalid element pushed
  // here as "skipped").
  if (const auto cond = block.find("condition"); !cond.empty()) {
    // The effect root may hold a lone condition: a streamed script compiles it as a row of its own.
    bool guards_something = block.name() == "__effect_block";
    for (const auto& child : block.children()) guards_something = guards_something || child.name() != "condition";
    if (!guards_something) raise_error("'condition' guards an empty block; write it inside the block it should guard");

    if (!condition_consumed(ctx, cond)) {
      const auto& list = ctx->delegated_conditions;
      const bool delegated = std::find(list.begin(), list.end(), cond.data.data()) != list.end();
      const condition_claim consumed(ctx->consumed_conditions, cond);
      emitter e{this, ctx, scr};
      auto skip = e.make_label();
      auto end = e.make_label();
      const size_t before = ctx->stack_types.size();
      dispatch_node(ctx, scr, cond, "AND");
      if (!ctx->is<bool>()) raise_error(std::format("Condition '{}' must return bool, got '{}'", cond.name(), ctx->top()));
      e.jump_to(basicf::condjump, skip);
      const size_t size = fold_block(ctx, scr, block, id);
      const bool has_value = ctx->stack_types.size() > before && !ctx->is_ignore();
      if (has_value) {
        if (!delegated)
          raise_error(std::format("'condition' in '{}' would leave no value when false; a value can be skipped only inside ADD, MUL, AND, OR or a string or object block",
                                  block.name()));
        // Convert here: past the merge the slot may hold the invalid element.
        const auto exp_t = ctx->expected_type;
        if (ctx->is<bool>() && exp_t == utils::type_name<script_int_t>()) setup_type_conversion<bool, script_int_t>(ctx, scr);
        else if (ctx->is<bool>() && type_is_floating_point(exp_t)) convert_top_to_number(ctx, scr, block.name());
        else if (!type_is_any_type(exp_t) && ctx->top() != exp_t && can_convert_implicitly(ctx->top(), exp_t)) setup_type_conversion(ctx, scr, ctx->top(), exp_t);
        e.jump_to(basicf::jump, end);
        e.bind(skip);
        push_basic_function(ctx, scr, basicf::pushinvalid, 0);   // the same slot as the value; no model change
        e.bind(end);
      } else {
        e.bind(skip);
      }
      return size;
    }
  }

  if (id == basicf::NAND) { 
    const size_t size = fold_block(ctx, scr, block, basicf::AND);
    push_basic_function(ctx, scr, basicf::notfn, 0);
    return size;
  }

  if (id == basicf::NOR) {
    const size_t size = fold_block(ctx, scr, block, basicf::OR);
    push_basic_function(ctx, scr, basicf::notfn, 0);
    return size;
  }

  auto curid = id;
  if (curid == basicf::invalid) {
    const auto exp_t = ctx->expected_type;
    if (type_is_void(exp_t)) curid = basicf::effect_block;
    else if (type_is_bool(exp_t)) curid = basicf::AND;
    else if (type_is_fundamental(exp_t) || is_arithmetic_type(exp_t)) curid = basicf::ADD;
    else if (type_is_string(exp_t)) curid = basicf::string_block;
    else curid = basicf::object_block;
  }

  // The fold opcodes only know numbers. A custom arithmetic type has its own reducer.
  if ((curid == basicf::ADD || curid == basicf::MUL) && is_arithmetic_type(ctx->expected_type) && !type_is_fundamental(ctx->expected_type)) {
    resolve_function(ctx, scr, block, curid == basicf::MUL ? to_string(curid) : arithmetic_block_for(ctx->expected_type));
    return block.size();
  }

  if (curid == basicf::object_block) {
    emitter e{this, ctx, scr};
    auto end = e.make_label();
    const auto exp_t = ctx->expected_type;
    const bool any_object_expected = type_is_any_type(exp_t) || type_is_any_type_object(exp_t) || type_is_element_view(exp_t);
    std::string_view result_type = any_object_expected ? std::string_view() : exp_t;
    bool has_value = false;
    bool can_fall_through = false;   // the last child may be skipped (condition, `?=`)

    size_t offset = 1;
    while (offset < block.size()) {
      const auto child = command_block(block, offset);
      offset += child.size();
      if (text::is_in_ignore_list(child.name())) continue;

      auto skip_child = e.make_label();
      const auto cond_block = child.find("condition");
      const bool delegated = !cond_block.empty() && child_folds_own_condition(child);
      const bool has_condition = !cond_block.empty() && !delegated;
      const condition_claim claim(delegated ? ctx->delegated_conditions : ctx->consumed_conditions, cond_block);
      if (has_condition) {
        dispatch_node(ctx, scr, cond_block, "AND");
        if (!ctx->is<bool>()) raise_error(std::format("Object block condition '{}' must return bool, got '{}'", cond_block.name(), ctx->top()));
        e.jump_to(basicf::condjump, skip_child);
      }

      const size_t before = ctx->stack_types.size();
      dispatch_node(ctx, scr, child);
      if (before >= ctx->stack_types.size()) raise_error(std::format("Object block child '{}' does not push any value", child.name()));
      if (ctx->is<ignore_value>()) raise_error(std::format("Object block child '{}' returns 'ignore_value'", child.name()));

      const auto branch_type = ctx->top();
      if (!any_object_expected && branch_type != exp_t)
        raise_error(std::format("Object block expects '{}', but child '{}' returns '{}'", exp_t, child.name(), branch_type));
      if (any_object_expected && result_type.empty()) result_type = branch_type;
      const bool reachable = !has_value || can_fall_through;
      has_value = true;

      const bool may_be_invalid = child.nullable() || delegated;
      if (may_be_invalid) {
        scr->cmds.push_back(container::command(&jumpinvalid, INT64_C(0)));
        e.mark(skip_child, scr->cmds.size() - 1);
      }
      // The first child names the type of the whole block.
      if (reachable) convert_top_to(ctx, scr, result_type, std::format("Object block child '{}'", child.name()));
      ctx->pop();

      e.jump_to(basicf::jump, end);
      if (has_condition || may_be_invalid) e.bind(skip_child);
      can_fall_through = reachable && (has_condition || may_be_invalid);
    }

    // Use the skipped-clause default when no child yields a value.
    if (has_value && can_fall_through) {
      switch (nullable_guard_mode(result_type.empty() ? exp_t : result_type)) {
        case 1: push_basic_function(ctx, scr, basicf::pushbool, 0); ctx->pop(); break;
        case 2: push_basic_function(ctx, scr, basicf::pushvalue, pack_float(script_float_t(0))); ctx->pop(); break;
        case 3: push_basic_function(ctx, scr, basicf::pushint, 0); ctx->pop(); break;
        default: push_basic_function(ctx, scr, basicf::pushinvalid, 0); break;   // pushes no parse-time type
      }
    }

    e.bind(end);
    if (has_value) ctx->push(result_type.empty() ? exp_t : result_type);
    else ctx->push<ignore_value>();

    return block.size();
  }

  if (curid == basicf::string_block) {
    emitter e{this, ctx, scr};
    auto end = e.make_label();
    bool has_value = false;
    bool can_fall_through = false;

    size_t offset = 1;
    while (offset < block.size()) {
      const auto child = command_block(block, offset);
      offset += child.size();
      if (text::is_in_ignore_list(child.name())) continue;

      auto skip_child = e.make_label();
      const auto cond_block = child.find("condition");
      const bool delegated = !cond_block.empty() && child_folds_own_condition(child);
      const bool has_condition = !cond_block.empty() && !delegated;
      const condition_claim claim(delegated ? ctx->delegated_conditions : ctx->consumed_conditions, cond_block);
      if (has_condition) {
        dispatch_node(ctx, scr, cond_block, "AND");
        if (!ctx->is<bool>()) raise_error(std::format("String block condition '{}' must return bool, got '{}'", cond_block.name(), ctx->top()));
        e.jump_to(basicf::condjump, skip_child);
      }

      const size_t before = ctx->stack_types.size();
      dispatch_node(ctx, scr, child);
      if (before >= ctx->stack_types.size()) raise_error(std::format("String block child '{}' does not push any value", child.name()));
      if (ctx->is<ignore_value>()) {
        ctx->pop();
        if (has_condition) e.bind(skip_child);
        continue;
      }
      if (!ctx->is<std::string_view>()) raise_error(std::format("String block expects '{}', but child '{}' returns '{}'", utils::type_name<std::string_view>(), child.name(), ctx->top()));
      ctx->pop();
      has_value = true;

      const bool may_be_invalid = child.nullable() || delegated;
      if (may_be_invalid) {
        scr->cmds.push_back(container::command(&jumpinvalid, INT64_C(0)));
        e.mark(skip_child, scr->cmds.size() - 1);
      }

      e.jump_to(basicf::jump, end);
      if (has_condition || may_be_invalid) e.bind(skip_child);
      can_fall_through = has_condition || may_be_invalid;
    }

    // Like the object block: when every child can be skipped, the fall-through path still needs a string.
    if (has_value && can_fall_through) { push_basic_function(ctx, scr, basicf::pushstring, 0); ctx->pop(); }

    e.bind(end);
    if (has_value) ctx->push<std::string_view>();
    else ctx->push<ignore_value>();
    return block.size();
  }

  bool boolean_and_block = false;
  bool boolean_or_block = false;
  basicf opcode = basicf::invalid; // the actual fold opcode emitted per clause; resolved from the combinator id
  switch (curid) {
    case basicf::ADD:  opcode = basicf::sum;     break;
    case basicf::MUL:  opcode = basicf::mul;     break;
    case basicf::AND:  opcode = basicf::andjump; boolean_and_block = true; break;
    case basicf::OR:   opcode = basicf::orjump;  boolean_or_block  = true; break;
    case basicf::NAND: opcode = basicf::andjump; boolean_and_block = true; break;
    case basicf::NOR:  opcode = basicf::orjump;  boolean_or_block  = true; break;

    case basicf::effect_block: { break; }
    case basicf::string_block: { break; }
    case basicf::object_block: { break; }
    case basicf::string_subblock: { break; }
    case basicf::object_subblock: { break; }

    default: raise_error(std::format("Wrong place for '{}'", to_string(id)));
  }

  emitter e{this, ctx, scr};
  auto end = e.make_label();   // every short-circuit / cond jump in this block resolves to the block end

  size_t current_stack_size = ctx->stack_types.size();
  bool conditional_arithmetic = false;
  if (curid == basicf::ADD || curid == basicf::MUL) {
    size_t scan_offset = 1;
    while (scan_offset < block.size() && !conditional_arithmetic) {
      const auto child = command_block(block, scan_offset);
      scan_offset += child.size();
      conditional_arithmetic = !text::is_in_ignore_list(child.name()) && !child.find("condition").empty();
    }
  }

  if (conditional_arithmetic) {
    const auto exp_t = ctx->expected_type;
    const int64_t identity = curid == basicf::MUL ? INT64_C(1) : INT64_C(0);
    if (type_is_integral(exp_t)) {
      push_basic_function(ctx, scr, basicf::pushint, identity);
    } else {
      push_basic_function(ctx, scr, basicf::pushvalue, std::bit_cast<int64_t>(double(identity)));
      if (!type_is_floating_point(exp_t) && can_convert_implicitly(ctx->top(), exp_t)) {
        setup_type_conversion(ctx, scr, ctx->top(), exp_t);
      }
    }
  }

  size_t rows = 0;
  for (const auto& child : block.children()) rows += size_t(!text::is_in_ignore_list(child.name()));

  size_t counter = conditional_arithmetic ? 1 : 0;
  size_t offset = 1;
  while (offset < block.size()) {
    const auto child = command_block(block, offset);
    offset += child.size();
    auto skip_child = e.make_label();
    bool skip_child_used = false;
    const auto child_cond = child.find("condition");
    const bool delegated = !child_cond.empty() && child_folds_own_condition(child);
    const condition_claim claim(delegated ? ctx->delegated_conditions : ctx->consumed_conditions, child_cond);

    if (!delegated && (curid == basicf::effect_block || curid == basicf::string_subblock || curid == basicf::object_subblock)) {
      if (const auto cond_block = child_cond; !cond_block.empty()) {
        dispatch_node(ctx, scr, cond_block, "AND");
        if (current_stack_size >= ctx->stack_types.size()) raise_error(std::format("Block '{}' does not push any value", cond_block.name()));
        // A child's condition guards that child only; the siblings after it still run.
        if (curid == basicf::effect_block) {
          e.jump_to(basicf::condjump, skip_child);
          skip_child_used = true;
        } else {
          e.jump_to(basicf::condjump, end);
        }
      }
    }

    if (text::is_in_ignore_list(child.name())) {
      if (skip_child_used) e.bind(skip_child);
      continue;
    }

    if ((boolean_and_block || boolean_or_block) && !child_cond.empty() && !delegated)
      raise_error(std::format("'condition' on '{}' has no effect inside '{}'; put it in a block", child.name(), to_string(curid)));

    if (conditional_arithmetic && !delegated) {
      if (const auto cond_block = child_cond; !cond_block.empty()) {
        dispatch_node(ctx, scr, cond_block, "AND");
        if (!ctx->is<bool>()) raise_error(std::format("Arithmetic block condition '{}' must return bool, got '{}'", cond_block.name(), ctx->top()));
        e.jump_to(basicf::condjump, skip_child);
        skip_child_used = true;
      }
    }

    const size_t before_child = ctx->stack_types.size();
    dispatch_node(ctx, scr, child);
    if (curid == basicf::effect_block) {
      // Remove only this child's placeholders from the stack model.
      ctx->drop_ignore_above(before_child);
      if (skip_child_used) e.bind(skip_child);
      continue;
    }
    if (before_child >= ctx->stack_types.size()) raise_error(std::format("Block '{}' does not push any value", child.name()));
    if (ctx->is<ignore_value>()) {
      ctx->pop();
      if (skip_child_used) e.bind(skip_child);
      continue;
    }
    // A child that checked its own condition leaves an invalid element when it was false.
    if (delegated) {
      if (boolean_and_block || boolean_or_block) {
        // The fold's identity in its place: AND goes on with true, OR with false.
        scr->cmds.push_back(container::command(&invalid_to_bool, int64_t(boolean_and_block)));
      } else if (curid == basicf::ADD || curid == basicf::MUL) {
        scr->cmds.push_back(container::command(&jumpinvalid, INT64_C(0)));
        e.mark(skip_child, scr->cmds.size() - 1);
        skip_child_used = true;
      }
    }
    if ((child.nullable() || delegated) && (curid == basicf::string_block || curid == basicf::string_subblock || curid == basicf::object_subblock)) {
      auto skip_invalid = e.make_label();
      scr->cmds.push_back(container::command(&jumpinvalid, INT64_C(0)));
      e.mark(skip_invalid, scr->cmds.size() - 1);
      e.bind(skip_invalid);
    }
    if (curid == basicf::string_block) continue;
    if (curid == basicf::object_block) continue;

    const size_t curarg = counter;
    counter += 1;

    // Convert every operand of a numeric fold, including the first.
    if (curid == basicf::ADD || curid == basicf::MUL) {
      const auto what = std::format("'{}' in '{}'", child.name(), to_string(curid));
      // A lone bool stays a bool: nothing is folded, and the parent may want to reject it.
      if (curarg == 0 && ctx->is<bool>() && rows == 1) {}
      else if (type_is_floating_point(ctx->expected_type)) convert_top_to_number(ctx, scr, what);
      else if (!ctx->is_fundamental() && !ctx->is<bool>()) raise_error(std::format("{} returns '{}', but a number is expected", what, ctx->top()));
    }

    // Require a bool for every operand that feeds a short-circuit jump.
    if ((boolean_and_block || boolean_or_block) && !ctx->is<bool>())
      raise_error(std::format("'{}' expects 'bool' children, but '{}' returns '{}'", to_string(curid), child.name(), ctx->top()));

    if (curarg == 0) {
      if (boolean_and_block) e.jump_to(basicf::condjump_get, end);
      else if (boolean_or_block) e.jump_to(basicf::condjumpt_get, end);

      continue;
    }

    // Use emit() for the fold instruction and its stack effect.
    const size_t op_index = e.emit(opcode, 0);
    if (boolean_and_block || boolean_or_block) e.mark(end, op_index); // andjump / orjump is itself a short-circuit site
    if (skip_child_used) e.bind(skip_child);
  }

  e.bind(end);
  if (current_stack_size == ctx->stack_types.size()) ctx->push<ignore_value>(); // no value

  return block.size();
}

void system::configure_parser(tavl::parser& p) const {
  p.clear_operators();
  // Treat all blocks as data so the script AST supplies their structure.
  constexpr auto data = tavl::parse_mode::data_driven;
  p.set_default_block_modes(data, data, data);
  // Call operators are right-associative and bind below math.
  p.add_operator("=",  tavl::op_fixity::binary, 1, tavl::op_assoc::right);
  p.add_operator("?=", tavl::op_fixity::binary, 1, tavl::op_assoc::right);

  for (const auto& [name, overloads] : mfuncs) {
    if (overloads.empty()) continue;
    const auto& cd = overloads.front();        // operator syntax metadata is shared by all overloads
    if (cd.type != command_data::ftype::operator_t) continue;

    // TAVL distinguishes unary and binary +/- by fixity.
    std::string_view sym = name;
    if (name == "unary_minus") sym = "-";
    else if (name == "unary_plus") sym = "+";

    tavl::op_fixity fixity;
    switch (static_cast<command_data::math_ftype>(cd.arg_count)) {
      case command_data::math_ftype::prefix:  fixity = tavl::op_fixity::prefix;  break;
      case command_data::math_ftype::postfix: fixity = tavl::op_fixity::postfix; break;
      default:                                fixity = tavl::op_fixity::binary;  break;
    }
    const auto assoc = (cd.assoc == command_data::associativity::right)
      ? tavl::op_assoc::right : tavl::op_assoc::left;

    if (text::is_special_operator(sym)) p.add_operator(sym, fixity, cd.priority, assoc);
    else p.add_litteral_operator(sym, fixity, cd.priority, assoc);
  }
}

void system::emit_command_name(parse_ctx* ctx, container* scr, const std::string_view& name) const {
  const auto ref = store_string(scr, name);
  scr->cmds.push_back(container::command(&push_command_name, packstrid(uint32_t(ref.start), uint32_t(ref.count))));
  ctx->push<std::string_view>();
}

void system::finalize_resource_usage(parse_context& ctx, container& c) const {
  // Saved slots peak at this frame plus the deepest callee subtree.
  c.max_stack = ctx.max_stack_depth;
  c.max_saved = c.saved.size() + ctx.max_child_saved;
  // Peak ctx->lists size = own lists + deepest nested execute list-frame; create_lists reserves it.
  c.max_lists = c.lists.size() + ctx.max_child_lists;
  c.max_args = c.args.size() + ctx.max_child_args;
  if (c.max_stack > ctx.max_stack_limit)
    raise_error(std::format("Script '{}' needs a stack of {}, exceeding the limit of {}", c.get_name(), c.max_stack, ctx.max_stack_limit));
  if (c.max_saved > ctx.max_saved_limit)
    raise_error(std::format("Script '{}' needs {} saved-value slots, exceeding the limit of {}", c.get_name(), c.max_saved, ctx.max_saved_limit));
  // Check the fixed argument stack bound at compile time.
  if (c.max_args > context::script_arguments_size)
    raise_error(std::format("Script '{}' needs {} argument slots with its executed scripts, exceeding the limit of {}", c.get_name(), c.max_args, context::script_arguments_size));
}

namespace {
// The bytes [from, to) of the stream, from what the parser still holds; released bytes read as spaces.
std::string stream_bytes(const tavl::parser& p, const size_t from, const size_t to) {
  std::string out;
  out.reserve(to > from ? to - from : 0);
  const size_t released = p.released_offset();
  const auto live = p.live_source();
  for (size_t i = from; i < to; ++i) out += i >= released && i - released < live.size() ? live[i - released] : ' ';
  return out;
}

// A rejected row stays in the accepted text as whitespace, so later positions do not move.
std::string blank_row(std::string text) {
  for (auto& ch : text) if (ch != '\n' && ch != '\r') ch = ' ';
  return text;
}
}

namespace {
// A streamed row also finishes the container, so its limits go back too.
struct row_checkpoint : compile_checkpoint {
  size_t c_max_stack, c_max_saved, c_max_lists, c_max_args;

  row_checkpoint(const container& c, const system::parse_context& ctx) : compile_checkpoint(c, ctx),
    c_max_stack(c.max_stack), c_max_saved(c.max_saved), c_max_lists(c.max_lists), c_max_args(c.max_args) {}

  void restore(container& c, system::parse_context& ctx) const {
    compile_checkpoint::restore(c, ctx);
    c.max_stack = c_max_stack; c.max_saved = c_max_saved; c.max_lists = c_max_lists; c.max_args = c_max_args;
  }
};
}

// One row compiled onto the container built so far (see system::parse below).
std::tuple<tavl::event, tavl::error> system::parse_streamed_row(tavl::parser& p, parse_context& ctx, container& c, const tavl::event ev, const tavl::error err) const {
  if (!err.no_error()) {
    // A syntax error rejects the row like a semantic one below: report it, then return it.
    try { error(ctx.script_ast_ctx.error_message); } catch (...) {}
    return {ev, err};
  }
  // Keep the root scope open from init() through the last row.
  const size_t root_slots = ctx.root_type.empty() ? 0 : 1;
  const auto close_root = [&] {
    if (root_slots == 0 || ctx.scope_stack.size() != 1) return;
    scope_exit(&ctx, &c, 1);
    c.build_description_index();
  };

  if (ev.type == tavl::event_type::not_enought_data) return {ev, err};
  if (ctx.script_ast_nodes.empty()) {
    if (ev.type == tavl::event_type::eof) close_root();
    return {ev, err};
  }

  const row_checkpoint checkpoint(c, ctx);

  // Pad temporary source to keep streamed token offsets absolute.
  const size_t released_size = p.released_offset();
  std::string raw_src(released_size, ' ');
  raw_src.append(p.live_source());

  try {
    ctx.rpn_ctx.normalize(ctx.script_ast_nodes, std::string_view(raw_src));
    auto output = ctx.rpn_ctx.output;
    ctx.script_ast_nodes.clear();

    const std::string_view root_block = !ctx.root_block_name.empty() ? ctx.root_block_name : std::string_view("__effect_block");
    output.emplace(output.begin(), rpn_conversion_ctx::block{ ctx.rpn_ctx.store_token(root_block), output.size() + 1 });

    reserve_from_hint(&c, output.size(), ctx.rpn_ctx.token_storage.bytes);

    command_block script_cmds{std::span<rpn_conversion_ctx::block>(output), &ctx.rpn_ctx.token_storage};
    ctx.resolved_calls.clear();
    ctx.blocks_begin = output.data();
    ctx.blocks_end = output.data() + output.size();
    {
      set_expected_type set(&ctx, ctx.return_type);
      dispatch_node(&ctx, &c, script_cmds);
    }
    if (const auto cd = static_string_arg(script_cmds.find(custom_description_constant), custom_description_constant); !cd.empty() && !c.block_descs.empty()) {
      c.block_descs.back().custom_description = store_string(&c, cd);
    }
    ctx.rpn_ctx.clear();

    while (ctx.pop_while_ignore()) {}

    if (root_slots != 0 && ctx.scope_stack.size() != 1)
      raise_error(std::format("There is not closed scope of type '{}' on stack", ctx.scope_stack.empty() ? std::string_view() : ctx.stack_types[ctx.scope_stack.back()]));

    if (!type_is_void(ctx.return_type)) {
      if (!ctx.stack_types.empty() && ctx.stack_types.back() != ctx.return_type && can_convert_implicitly(ctx.stack_types.back(), ctx.return_type)) {
        setup_type_conversion(&ctx, &c, ctx.stack_types.back(), ctx.return_type);
      }
      if (ctx.stack_types.empty() || ctx.stack_types.back() != ctx.return_type) {
        const auto actual = ctx.stack_types.empty() ? std::string_view("empty stack") : ctx.stack_types.back();
        raise_error(std::format("Invalid return type '{}' expected '{}', stack size {}", actual, ctx.return_type, ctx.stack_types.size()));
      }
      push_basic_function(&ctx, &c, basicf::pushreturn, 0);
    }

    if (ctx.stack_types.size() != root_slots) raise_error(std::format("Script is not properly ended, {} values on stack", ctx.stack_types.size() - root_slots));

    finalize_resource_usage(ctx, c);
    optimize_commands(ctx, c);
    c.prepare_batch_regions(batch_folds);
  } catch (const std::exception& ex) {
    checkpoint.restore(c, ctx);
    ctx.rpn_ctx.clear();
    ctx.script_ast_nodes.clear();
    ctx.warnings.clear();
    // Return an error even if the reporting callback throws.
    try { error(ex.what()); } catch (...) {}
    return {ev, tavl::error{tavl::error_type::err_misplaced_operator, ev.token.span}};
  }

  for (auto& msg : ctx.warnings) {
    raise_warning(msg);
    ctx.stream_warnings.push_back(std::move(msg));
  }
  ctx.warnings.clear();
  c.build_description_index();
  if (ev.type == tavl::event_type::eof) close_root();
  return {ev, err};
}


std::tuple<tavl::event, tavl::error> system::parse(std::string_view name, tavl::parser& p, parse_context& ctx, container& c) const {
  if (!ctx.initialized || ctx.whole_compile == nullptr) raise_error("parse_context is not initialized: call parse_context::init<RETURN_T, ROOT_T>() first");
  if (c.name.count == 0 && c.name.start == 0) {
    c.name = store_string(&c, name);
    // The row-by-row build and the final whole-text compile draw the same script state.
    if (!ctx.fixed_script_state) ctx.fixed_script_state = next_script_state();
    ctx.seed_script(*this, c);
  }

  auto [ev, err] = make_script_ast(p, ctx.script_ast_ctx, ctx.script_ast_nodes);
  if (ev.type == tavl::event_type::not_enought_data && err.no_error()) return {ev, err};

  // This row's bytes run from the end of the previous row through its own terminator.
  size_t row_end = ctx.stream_consumed;
  for (const auto& n : ctx.script_ast_nodes)
    if (n.token.span.offset != SIZE_MAX) row_end = std::max(row_end, n.token.span.offset + n.token.span.size);
  if (ev.token.span.offset != SIZE_MAX) row_end = std::max(row_end, ev.token.span.offset + ev.token.span.size);
  const std::string row_text = stream_bytes(p, ctx.stream_consumed, row_end);
  const bool has_row = !ctx.script_ast_nodes.empty();
  ctx.stream_consumed = row_end;

  // Rows are compiled one by one as they arrive: that reports and rolls back each bad row, and keeps
  // the container runnable while the stream goes on.
  auto result = parse_streamed_row(p, ctx, c, ev, err);
  const bool rejected = !std::get<1>(result).no_error();
  ctx.stream_source += rejected ? blank_row(row_text) : row_text;
  if (has_row && !rejected) ctx.stream_rows += 1;
  // At the end the accepted text is compiled once more, as a whole: the result is exactly what
  // parse(name, text) makes of it. Row by row is only close - the root fold's overload is chosen
  // per row, a top-level `condition` row cannot guard the rows before it.
  if (ev.type == tavl::event_type::eof && ctx.stream_rows != 0) {
    std::string text = ctx.stream_source;
    // A ',' ending the last row would leave an empty row at the end.
    const auto last = text.find_last_not_of(" \t\r\n");
    if (last != std::string::npos && text[last] == ',') text[last] = ' ';
    try {
      container whole;
      std::vector<std::string> warnings;
      ctx.whole_compile(*this, name, text, ctx, whole, warnings);
      c = std::move(whole);
      // The rows already reported their warnings.
      for (const auto& msg : warnings)
        if (std::find(ctx.stream_warnings.begin(), ctx.stream_warnings.end(), msg) == ctx.stream_warnings.end()) raise_warning(msg);
    } catch (const std::exception& ex) {
      try { error(ex.what()); } catch (...) {}
      return {ev, tavl::error{tavl::error_type::err_misplaced_operator, ev.token.span}};
    }
  }
  return result;
}

system::command_data::ftype system::get_token_type(const std::string_view& name) const {
  const auto itr = mfuncs.find(std::string(name));
  if (itr == mfuncs.end()) return command_data::ftype::invalid;
  if (itr->second.empty()) return command_data::ftype::invalid;
  return itr->second.front().type;
}

std::tuple<int32_t, int32_t, system::command_data::associativity, system::command_data::ftype> system::get_token_caps(const std::string_view& name) const {
  const auto itr = mfuncs.find(std::string(name));
  if (itr == mfuncs.end()) return std::make_tuple(0, 0, system::command_data::associativity::left, command_data::ftype::invalid);
  if (itr->second.empty()) return std::make_tuple(0, 0, system::command_data::associativity::left, command_data::ftype::invalid);

  int32_t args_count = 0;
  for (auto it = itr->second.begin(); it != itr->second.end(); ++it) {
    args_count = std::max(args_count, it->arg_count);
  }

  auto it = itr->second.begin();
  return std::make_tuple(it->priority, args_count, it->assoc, it->type);
}

system::parse_context::parse_context() noexcept :
  ftype(function_type::lvalue), nest_level(0), source_line(0), source_column(0), unlimited_func_index(SIZE_MAX), list_index_upvalue(SIZE_MAX), prev_chaining(0),
  max_stack_depth(0), max_child_saved(0), max_child_lists(0), max_child_args(0), max_stack_limit(context::stack_size), max_saved_limit(context::local_vars_size), conversion_cost(0), initialized(false)
{}

bool system::parse_context::is_func_subblock() const {
  if (function_names.size() < 2) return false;
  return function_names[function_names.size() - 2] == function_names.back();
}

void system::parse_context::push_func(const std::string_view& name) {
  function_names.push_back(name);
}

void system::parse_context::pop_func() {
  function_names.pop_back();
}

size_t system::parse_context::current_scope_index() const {
  if (scope_stack.empty()) return SIZE_MAX;
  return scope_stack.back();
}

std::string_view system::parse_context::current_scope_type() const {
  if (scope_stack.empty()) return std::string_view();
  return stack_types[scope_stack.back()];
}

bool system::parse_context::is_ignore() const { return type_is_ignore(top()); }
bool system::parse_context::is_bool() const { return type_is_bool(top()); }
bool system::parse_context::is_integral() const { return type_is_integral(top()); }
bool system::parse_context::is_number() const { return type_is_floating_point(top()); }
bool system::parse_context::is_fundamental() const { return type_is_fundamental(top()); }
bool system::parse_context::is_string() const { return type_is_string(top()); }
bool system::parse_context::is_object() const { return type_is_object(top()); }
bool system::parse_context::pop_while_ignore() { if (!stack_types.empty() && is_ignore()) { pop(); return true; } return false; }
void system::parse_context::drop_ignore_above(const size_t size) { while (stack_types.size() > size && is_ignore()) pop(); }
void system::parse_context::push(const std::string_view& type) {
  stack_types.push_back(type);
  if (stack_types.size() > max_stack_depth) max_stack_depth = stack_types.size();
}
void system::parse_context::pop() {
  if (stack_types.empty()) throw std::runtime_error(std::format("Trying to remove value from empty stack, current function '{}'", function_names.back()));
  stack_types.pop_back();
}

void system::parse_context::erase(const size_t index) {
  if (index >= stack_types.size()) throw std::runtime_error(std::format("Trying to remove value #{} from stack with {} values, current function '{}'", index, stack_types.size(), function_names.back()));
  stack_types.erase(stack_types.begin() + index);
}

// Type queries return false for an empty stack.
std::string_view system::parse_context::top() const { return stack_types.empty() ? std::string_view() : stack_types.back(); }

}
