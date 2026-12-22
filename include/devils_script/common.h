#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <array>
#include <bit>
#include <string_view>
#include <string>
#include <format>
#include "devils_script/type_traits.h"

// Shared low-level types used by the compiler and runtime.
//
// The VM stores small trivially copyable values in fixed-size slots. Owning stacks and views
// keep the type names separately so safe-mode checks and descriptions can recover the type
// without adding RTTI or allocations to each slot.
//
// script_int_t and script_float_t define the language's numeric widths. DEVILS_SCRIPT_32BIT
// changes the public value representation and must match between the library and its consumers.
// CMake propagates the setting publicly. The 64-bit command argument can still hold packed
// command indices in either build.
//
// This header also defines the built-in opcode IDs, scope validity checks and type-erased
// value wrappers used for saved values, arguments, iterators and descriptions.
//
// Object values are compared (`==`, `switch`, `is_in`, `remove_from`) with the type's operator==
// when it has one, otherwise by their bytes, padding included. Types in the signatures of registered
// functions, operators and iterators are recorded on registration; register_equality covers a type
// that reaches scripts only as a context argument. The table is process-wide, keyed by type name.

namespace devils_script {
namespace detail {
template <typename T>
T load_stack_bytes(const char* mem) noexcept {
  std::array<std::byte, sizeof(T)> bytes;
  std::memcpy(bytes.data(), mem, sizeof(T));
  return std::bit_cast<T>(bytes);
}
// Small values are widened to whole 8-byte words: a slot written in narrower pieces stalls store
// forwarding when it is next copied as a whole.
template <typename T>
void store_stack_bytes(char* mem, const T& value) noexcept {
  constexpr size_t size = sizeof(T);
  if constexpr (std::endian::native == std::endian::little && (size == 1 || size == 2 || size == 4 || size == 8)) {
    using bits = std::conditional_t<size == 1, uint8_t, std::conditional_t<size == 2, uint16_t, std::conditional_t<size == 4, uint32_t, uint64_t>>>;
    const uint64_t words[2] = {uint64_t(std::bit_cast<bits>(value)), 0};
    std::memcpy(mem, words, 16);
  } else {
    std::memcpy(mem, &value, size);
    std::memset(mem + size, 0, 16 - size);
  }
}
}

#ifndef DEVILS_SCRIPT_32BIT
#define DEVILS_SCRIPT_32BIT 0
#endif

#if DEVILS_SCRIPT_32BIT
using script_int_t = int32_t;
using script_float_t = float;
#else
using script_int_t = int64_t;
using script_float_t = double;
#endif

// Round-trip the float bit pattern through an unsigned value of the same width.
using script_float_bits_t = std::conditional_t<sizeof(script_float_t) == sizeof(int64_t), int64_t, int32_t>;
using script_float_ubits_t = std::make_unsigned_t<script_float_bits_t>;

constexpr int64_t pack_float(const script_float_t val) noexcept {
  return int64_t(uint64_t(script_float_ubits_t(std::bit_cast<script_float_bits_t>(val))));
}
constexpr script_float_t unpack_float(const int64_t arg) noexcept {
  return std::bit_cast<script_float_t>(script_float_bits_t(script_float_ubits_t(uint64_t(arg))));
}

// Floating-point equality, folding and switch share this tolerance.
inline constexpr script_float_t float_equality_epsilon = script_float_t(0.000001);

// Skipped value: 0 invalid handle, 1 false, 2 float zero, 3 integer zero; nullable_guard_none when
// the skipped body yields no value.
inline constexpr int32_t nullable_guard_none = 4;
int32_t nullable_guard_mode(const std::string_view expected_type) noexcept;

// Parse decimal and 0x/0o/0b integers. Overflow remains an integer error.
enum class integer_literal { none, valid, out_of_range };
integer_literal parse_integer_literal(const std::string_view text, script_int_t& value) noexcept;
std::string integer_literal_out_of_range_message(const std::string_view text);

#ifndef DEVILS_SCRIPT_VERSION_MAJOR
#define DEVILS_SCRIPT_VERSION_MAJOR 0
#endif
#ifndef DEVILS_SCRIPT_VERSION_MINOR
#define DEVILS_SCRIPT_VERSION_MINOR 0
#endif
#ifndef DEVILS_SCRIPT_VERSION_PATCH
#define DEVILS_SCRIPT_VERSION_PATCH 0
#endif
#ifndef DEVILS_SCRIPT_VERSION
#define DEVILS_SCRIPT_VERSION "0.0.0"
#endif

constexpr int devils_script_version_major = DEVILS_SCRIPT_VERSION_MAJOR;
constexpr int devils_script_version_minor = DEVILS_SCRIPT_VERSION_MINOR;
constexpr int devils_script_version_patch = DEVILS_SCRIPT_VERSION_PATCH;
constexpr std::string_view devils_script_version = DEVILS_SCRIPT_VERSION;

#define DEVILS_SCRIPT_BASIC_FUNCTIONS_LIST \
  X(jump) \
  X(root) \
  X(conversion) \
  X(compute_count) \
  X(effect_block) \
  X(string_block) \
  X(object_block) \
  X(string_subblock) \
  X(object_subblock) \
  X(AND) \
  X(OR) \
  X(NAND) \
  X(NOR) \
  X(ADD) \
  X(MUL) \
  X(andbin) \
  X(sum) \
  X(sumi) \
  X(mul) \
  X(sumsetstack) \
  X(mulsetstack) \
  X(cmpeq2) \
  X(cmplesseqd2) \
  X(notfn) \
  X(unary_plus) \
  X(unary_minus) \
  X(andjump) \
  X(orjump) \
  X(condjump) \
  X(condjump_get) \
  X(condjumpt_get) \
  X(pushbool) \
  X(pushvalue) \
  X(pushint) \
  X(pushstring) \
  X(pushroot) \
  X(pushthis) \
  X(pushprev) \
  X(pushreturn) \
  X(pusharg) \
  X(pushinvalid) \
  X(erase) \
  X(erase_range) \
  X(current) \
  X(chance) \
  X(argcontext) \
  X(context) \
  X(pushargvalue) \
  X(setargrvalue) \
  X(setarglvalue) \
  X(pushctxvalue) \
  X(savectxrvalue) \
  X(savectxlvalue) \
  X(pushlist) \




// Normalize registered C++ numbers to the script numeric widths.
template <typename T>
using final_stack_el_t = std::conditional_t<
  utils::is_void_v<T>, utils::void_t,
  std::conditional_t<
    std::is_same_v<bool, std::remove_cvref_t<T>>, bool,      // `const bool` too, not the integer branch
    std::conditional_t<
      std::is_integral_v<T>, script_int_t,
      std::conditional_t<
        std::is_floating_point_v<T>, script_float_t,
  // Ignore pointee constness for stack tags, matching scope signatures.
  std::conditional_t<
    std::is_pointer_v<std::remove_cvref_t<T>>, std::remove_cv_t<std::remove_pointer_t<std::remove_cvref_t<T>>>*,
  std::remove_cvref_t<T>
>>>>>;

template <typename T>
using script_stack_el_t = std::conditional_t<
  std::is_enum_v<std::remove_cvref_t<T>>,
  script_int_t,
  final_stack_el_t<T>
>;

size_t compute_count1();
template <typename T>
size_t compute_count2(T) { return 0; }
template <typename F>
using compute_count_t = std::conditional_t<utils::is_function_v<utils::function_argument_type<F, 0>>, decltype(&compute_count1), decltype(&compute_count2<utils::function_argument_type<utils::function_argument_type<F, 1>, 0>>)>;

template<typename T>
concept has_valid_member_func = requires {
  { std::declval<T>().valid() } -> std::same_as<bool>;
};

template<typename T>
concept has_is_valid_member_func = requires {
  { std::declval<T>().is_valid() } -> std::same_as<bool>;
};

template<typename T>
concept has_not_valid_member_func = requires {
  { std::declval<T>().not_valid() } -> std::same_as<bool>;
};

template<typename T>
concept has_invalid_member_func = requires {
  { std::declval<T>().invalid() } -> std::same_as<bool>;
};

template<typename T>
concept has_operator_bool_func = requires {
  { std::declval<T>().operator bool() } -> std::same_as<bool>;
};

template <typename T> requires(has_valid_member_func<T>)
bool is_valid_detail(const T& arg) { return arg.valid(); }
template <typename T> requires(has_is_valid_member_func<T>)
bool is_valid_detail(const T& arg) { return arg.is_valid(); }
template <typename T> requires(has_not_valid_member_func<T>)
bool is_valid_detail(const T& arg) { return !arg.not_valid(); }
template <typename T> requires(has_invalid_member_func<T>)
bool is_valid_detail(const T& arg) { return !arg.invalid(); }
template <typename T> requires(has_operator_bool_func<T>)
bool is_valid_detail(const T& arg) { return bool(arg); }

template <typename T> requires (std::same_as<std::remove_cvref_t<T>, void> || std::same_as<std::remove_cvref_t<T>, utils::void_t>)
bool is_valid() { return true; }

template <typename T> requires (!std::same_as<std::remove_cvref_t<T>, void> && !std::same_as<std::remove_cvref_t<T>, utils::void_t>)
bool is_valid(const T& arg);

template <typename T>
using is_valid_t = decltype(&is_valid<T>);

struct context;
struct script_container;
struct container;
int64_t default_command_f(int64_t, context*, const script_container*);
using function_t = decltype(&default_command_f);

void assert_msg_fn(context*, const script_container*, const std::string_view&, const size_t);
using assert_fn_t = decltype(&assert_msg_fn);

constexpr std::string_view custom_description_constant = "custom_description";

#define MAXIMUM_STACK_VAL_SIZE 16

template <typename T>
constexpr bool valid_stack_el_type_v = (sizeof(utils::void_or_t<std::remove_cvref_t<T>>) <= MAXIMUM_STACK_VAL_SIZE && std::is_trivially_copyable_v<utils::void_or_t<std::remove_cvref_t<T>>>);

// `f != nullptr` for a function-pointer template argument. GCC under -fsanitize does not fold that
// comparison for an inline function; comparing template arguments for identity it does.
template <auto f>
inline constexpr bool fn_is_set = !std::is_same_v<std::integral_constant<decltype(f), f>, std::integral_constant<decltype(f), decltype(f)(nullptr)>>;

// Same-typed value equality (see the header). Objects use operator== where the type has one, bytes otherwise.
using equality_fn_t = bool (*)(const char*, const char*);
namespace detail {
template <typename T>
bool stack_values_equal(const char* a, const char* b) { return load_stack_bytes<T>(a) == load_stack_bytes<T>(b); }
void record_equality(std::string_view type, equality_fn_t fn);
}
bool stack_values_equal(std::string_view type, const char* a, const char* b);

template <typename T>
void register_equality() {
  using U = std::remove_cvref_t<T>;
  if constexpr (!utils::is_void_v<U> && valid_stack_el_type_v<U> && !std::is_arithmetic_v<U> && !std::is_enum_v<U> &&
                !std::is_pointer_v<U> && !std::is_same_v<U, std::string_view> && std::equality_comparable<U>)
    detail::record_equality(utils::type_name<U>(), &detail::stack_values_equal<U>);
}

bool type_is_ignore(const std::string_view& type) noexcept;
bool type_is_void(const std::string_view& type) noexcept;
bool type_is_bool(const std::string_view& type) noexcept;
bool type_is_integral(const std::string_view& type) noexcept;
bool type_is_floating_point(const std::string_view& type) noexcept;
bool type_is_fundamental(const std::string_view& type) noexcept;
bool type_is_string(const std::string_view& type) noexcept;
bool type_is_object(const std::string_view& type) noexcept;
bool type_is_element_view(const std::string_view& type) noexcept;
bool type_is_object_view(const std::string_view& type) noexcept;
bool type_is_any_stack(const std::string_view& type) noexcept;
bool type_is_any_object(const std::string_view& type) noexcept;
bool type_is_any_type_object(const std::string_view& type) noexcept;
bool type_is_any_type(const std::string_view& type) noexcept;

template <typename T>
constexpr std::string_view scope_type_name() {
  using T2 = std::remove_cvref_t<T>;
  if constexpr (utils::is_void_v<T2>) {
    return utils::type_name<void>();
  } else if constexpr (std::is_pointer_v<T2>) {
    using T3 = std::remove_cvref_t<std::remove_pointer_t<T2>>;
    return utils::type_name<T3*>();
  } else return utils::type_name<T2>();
}

struct alignas(MAXIMUM_STACK_VAL_SIZE) stack_element {
  struct view {
    const char* _mem;
    std::string_view _type;

    view() noexcept;
    view(const char* _mem, const std::string_view& _type) noexcept;
    bool valid() const;
    std::string_view type() const;

    template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, view>)
    bool is() const;
    template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, view>)
    auto rawget() const -> const final_stack_el_t<T>;
    template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, view>)
    auto get() const -> final_stack_el_t<T>;

    friend bool operator==(const view& v1, const view& v2);
    friend bool operator!=(const view& v1, const view& v2);
  };

  char mem[MAXIMUM_STACK_VAL_SIZE]{};

  template <typename T> requires(valid_stack_el_type_v<T>)
  // Returns a value: byte storage does not expose a live T object.
  auto rawget() const -> final_stack_el_t<T>;
  template <typename T> requires(valid_stack_el_type_v<T>)
  auto get() const -> final_stack_el_t<T>;
  template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, view>)
  void set(const T& val);

  void invalidate();
  bool invalid() const;
};

struct alignas(MAXIMUM_STACK_VAL_SIZE) any_stack {
  char _mem[MAXIMUM_STACK_VAL_SIZE];
  std::string_view _type;

  any_stack() noexcept;
  template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, stack_element::view> || std::is_same_v<std::remove_cvref_t<T>, any_stack>)
  any_stack(const T& val) noexcept;
  any_stack(const char* _mem, const std::string_view& _type) noexcept;

  void invalidate();
  bool invalid() const;
  std::string_view type() const;
  stack_element::view view() const;

  template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, stack_element::view> || std::is_same_v<std::remove_cvref_t<T>, any_stack>)
  bool is() const;
  template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, stack_element::view> || std::is_same_v<std::remove_cvref_t<T>, any_stack>)
  auto get() const -> final_stack_el_t<T>;
};

using element_view = stack_element::view;
struct object_view : public element_view {};
struct any_object : public any_stack {};

struct ignore_value {};
struct invalid_value {};

template <typename T>
constexpr bool is_el_view_v = std::is_same_v<element_view, std::remove_cvref_t<T>>;

template <typename T>
constexpr bool is_object_view_v = std::is_same_v<object_view, std::remove_cvref_t<T>>;

template <typename T>
constexpr bool is_any_stack_v = std::is_same_v<any_stack, std::remove_cvref_t<T>>;

template <typename T>
constexpr bool is_any_object_v = std::is_same_v<any_object, std::remove_cvref_t<T>>;

template <typename T>
constexpr bool is_typeless_v = is_el_view_v<T> || is_object_view_v<T> || is_any_stack_v<T> || is_any_object_v<T>;

template <typename T>
struct is_script_arithmetic_type : std::false_type {};

template <typename T>
constexpr bool is_script_arithmetic_type_v = is_script_arithmetic_type<std::remove_cvref_t<T>>::value;

template <typename T>
constexpr bool valid_stack_type_v = valid_stack_el_type_v<T> || is_typeless_v<std::remove_cvref_t<T>>;

template<typename T>
concept valid_stack_type = valid_stack_type_v<T>;

template <typename T>
constexpr bool is_valid_argument_type_v = valid_stack_type_v<T> || (utils::is_optional_v<T> && !utils::is_void_v<utils::optional_value_t<T>>) || std::is_same_v<element_view, std::remove_cvref_t<T>> || std::is_same_v<object_view, std::remove_cvref_t<T>>;

template <typename T>
constexpr bool is_valid_return_type_v = valid_stack_type_v<T> || std::is_same_v<any_stack, std::remove_cvref_t<T>> || std::is_same_v<any_object, std::remove_cvref_t<T>> || utils::is_void_v<T>;

template <typename T>
constexpr bool is_not_fundamental = !std::is_fundamental_v<T> && !is_script_arithmetic_type_v<T> && !std::is_same_v<std::string_view, T>;

template <typename F>
constexpr bool is_not_member_function = utils::is_void_v<utils::function_member_of<F>>;

template <typename F>
constexpr bool is_member_function = !utils::is_void_v<utils::function_member_of<F>>;

template <typename F>
constexpr bool scope_is_required = !is_not_member_function<F> || (is_not_member_function<F> && is_not_fundamental<utils::function_argument_type<F, 0>>);

template <typename F>
constexpr bool valid_function_return_type = utils::is_void_v<utils::function_result_type<F>> || valid_stack_type_v<utils::function_result_type<F>> || std::is_same_v<any_stack, std::remove_cvref_t<utils::function_result_type<F>>>;

template<typename F>
concept valid_function_type = utils::is_function_v<F> && valid_function_return_type<F>;

template <typename F>
constexpr bool is_predicate_function_v = utils::is_function_v<F> && std::is_same_v<std::remove_cvref_t<utils::function_result_type<F>>, bool> && utils::function_arguments_count<F> == 1;

template <typename F>
constexpr bool is_numeric_function_v = utils::is_function_v<F> && (std::is_fundamental_v<std::remove_cvref_t<utils::function_result_type<F>>> || is_script_arithmetic_type_v<utils::function_result_type<F>>) && !std::is_same_v<std::remove_cvref_t<utils::function_result_type<F>>, bool> && utils::function_arguments_count<F> == 1;

template <typename F>
constexpr bool is_effect_function_v = utils::is_function_v<F> && utils::is_void_v<std::remove_cvref_t<utils::function_result_type<F>>> && utils::function_arguments_count<F> == 1;

template <typename F>
constexpr bool is_valid_argument_function_v = is_predicate_function_v<F> || is_numeric_function_v<F> || is_effect_function_v<F>;

template <typename F>
using member_of_or_first = std::remove_cvref_t<std::conditional_t<is_member_function<F>, utils::function_member_of<F>, utils::function_argument_type<F, 0>>>;

template <typename T>
using valid_scope_t_or_void = std::conditional_t<
  utils::is_void_v<std::remove_cvref_t<T>>, utils::void_t,
    std::conditional_t<
    is_typeless_v<std::remove_cvref_t<T>>, utils::void_t,
      std::conditional_t<
      std::is_fundamental_v<std::remove_cvref_t<T>>, utils::void_t,
        std::conditional_t<
        std::is_enum_v<std::remove_cvref_t<T>>, utils::void_t,
          std::conditional_t<
          std::is_same_v<std::string_view, std::remove_cvref_t<T>>, utils::void_t,
            std::conditional_t<
            std::is_same_v<ignore_value, std::remove_cvref_t<T>>, utils::void_t,
              std::conditional_t<
              utils::is_optional_v<T>, utils::void_t,   // an optional first parameter is an argument
              std::conditional_t<
              valid_stack_el_type_v<std::remove_cvref_t<T>>, std::remove_cvref_t<T>, std::remove_cvref_t<T>*
  >>>>>>>>;

template <typename F>
using scope_t = valid_scope_t_or_void<member_of_or_first<F>>;

template <typename F, typename HT>
using args_t = std::conditional_t<
  !utils::is_void_v<utils::function_member_of<F>>, utils::function_arguments_tuple_t<F>,
  std::conditional_t<
    utils::is_void_v<HT>, utils::function_arguments_tuple_t<F>,
    utils::remove_ith_tuple_t<0, utils::function_arguments_tuple_t<F>>
  >>;

template <typename T, typename Tuple>
void on_effect1(void*, const std::string_view&, const T&, const Tuple&) {}
template <typename Tuple>
void on_effect2(void*, const std::string_view&, const Tuple&) {}

template <typename T, typename Tuple>
using on_effect1_t = void(*)(void*, const std::string_view&, const T&, const Tuple&);

template <typename Tuple>
using on_effect2_t = void(*)(void*, const std::string_view&, const Tuple&);

template <typename F, typename HT>
using on_effect_args_t = std::conditional_t<
  utils::is_void_v<HT>,
  utils::function_arguments_tuple_t<F>,
  utils::tuple_cat_t<std::tuple<HT>, args_t<F, HT>>
>;

template <typename F, typename HT>
using on_effect_t = std::conditional_t<
  utils::is_void_v<utils::function_result_type<F>>,
  on_effect2_t<on_effect_args_t<F, HT>>,
  on_effect1_t<std::remove_cvref_t<utils::void_or_t<utils::function_result_type<F>>>, on_effect_args_t<F, HT>>
  >;

bool is_valid_function_name(const std::string_view &name) noexcept;

enum class basicf {
  none,
#define X(name) name,
  DEVILS_SCRIPT_BASIC_FUNCTIONS_LIST
#undef X

  invalid
};

std::string_view to_string(const basicf val) noexcept;
basicf find_basicf(const std::string_view &str) noexcept;
// Identify safe or unsafe built-in handlers for disassembly. Return invalid for other thunks.
basicf find_basicf_by_fp(function_t fp) noexcept;

template <typename T1, typename T2> requires(is_typeless_v<T1> && is_typeless_v<T2>)
bool operator==(const T1& s1, const T2& s2) noexcept;
template <typename T1, typename T2> requires(is_typeless_v<T1> && is_typeless_v<T2>)
bool operator!=(const T1& s1, const T2& s2) noexcept;

template <typename RT, typename IN>
class subblock {
public:
  subblock(context* ctx, const script_container* scr, const size_t start, const size_t end) noexcept;
  RT operator() (const IN& in) const;
  bool valid() const noexcept;
private:
  context* ctx;
  const script_container* scr;
  size_t start;
  size_t end;
};

namespace detail {
  template <typename>
  struct subblock_traits {
    static constexpr bool is_subblock = false;
    using return_type = utils::void_t;
    using input_type = utils::void_t;
  };

  template <typename RT, typename IN>
  struct subblock_traits<subblock<RT, IN>> {
    static constexpr bool is_subblock = true;
    using return_type = RT;
    using input_type = IN;
  };
}

template <typename T>
constexpr bool is_subblock_v = detail::subblock_traits<T>::is_subblock;

template <typename T>
using subblock_return_type = typename detail::subblock_traits<T>::return_type;

template <typename T>
using subblock_input_type = typename detail::subblock_traits<T>::input_type;








template <typename T> requires (!std::same_as<std::remove_cvref_t<T>, void> && !std::same_as<std::remove_cvref_t<T>, utils::void_t>)
bool is_valid(const T& arg) {
  if constexpr (utils::is_void_v<T>) return true;
  else if constexpr (std::is_fundamental_v<T>) return true;
  else if constexpr (is_typeless_v<T>) return true;
  else if constexpr (std::is_same_v<std::string_view, T>) return true;
  else if constexpr (std::is_pointer_v<T>) return arg != nullptr;
  else return is_valid_detail(arg);
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, element_view>)
bool stack_element::view::is() const {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_el_view_v<basic_T>) {
    return true;
  } else if constexpr (std::is_pointer_v<basic_T>) {
    using no_ptr_t = std::remove_cvref_t<std::remove_pointer_t<basic_T>>;
    return _type == utils::type_name<no_ptr_t*>() || _type == utils::type_name<const no_ptr_t*>();
  } else return _type == utils::type_name<basic_T>();
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, element_view>)
auto stack_element::view::rawget() const -> const final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_el_view_v<basic_T>) {
    return *this;
  } else return detail::load_stack_bytes<basic_T>(_mem);
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, element_view>)
auto stack_element::view::get() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if (!is<basic_T>()) throw std::runtime_error(std::format("Stack value view contains '{}' type, but '{}' is requested", _type, utils::type_name<basic_T>()));
  if constexpr (is_el_view_v<basic_T>) {
    return *this;
  } else return rawget<basic_T>();
}

template <typename T> requires(valid_stack_el_type_v<T>)
auto stack_element::rawget() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  return detail::load_stack_bytes<basic_T>(mem);
}

template <typename T> requires(valid_stack_el_type_v<T>)
auto stack_element::get() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  return rawget<basic_T>();
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, element_view>)
void stack_element::set(const T& val) {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_el_view_v<basic_T>) {
    memcpy(mem, val._mem, MAXIMUM_STACK_VAL_SIZE);
  } else detail::store_stack_bytes(mem, basic_T(val));
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, stack_element::view> || std::is_same_v<std::remove_cvref_t<T>, any_stack>)
any_stack::any_stack(const T& val) noexcept : _type(utils::type_name<final_stack_el_t<T>>()) {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_typeless_v<basic_T>) {
    _type = val.type();
    memcpy(_mem, val._mem, MAXIMUM_STACK_VAL_SIZE);
  } else detail::store_stack_bytes(_mem, basic_T(val));
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, stack_element::view> || std::is_same_v<std::remove_cvref_t<T>, any_stack>)
bool any_stack::is() const {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_typeless_v<basic_T>) {
    return true;
  } else if constexpr (std::is_pointer_v<basic_T>) {
    using no_ptr_t = std::remove_cvref_t<std::remove_pointer_t<basic_T>>;
    return _type == utils::type_name<no_ptr_t*>() || _type == utils::type_name<const no_ptr_t*>();
  } else return _type == utils::type_name<basic_T>();
}

template <typename T> requires(valid_stack_el_type_v<T> || std::is_same_v<std::remove_cvref_t<T>, stack_element::view> || std::is_same_v<std::remove_cvref_t<T>, any_stack>)
auto any_stack::get() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if (!is<basic_T>()) throw std::runtime_error(std::format("Stack value view contains '{}' type, but '{}' is requested", _type, utils::type_name<basic_T>()));
  if constexpr (is_typeless_v<basic_T>) {
    return stack_element::view(_mem, _type);
  } else return detail::load_stack_bytes<basic_T>(_mem);
}

}
