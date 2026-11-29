#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>

#include "devils_script/basic_functions.h"
#include "devils_script/context.h"

// Typed column operations for batch regions.
//
// A resolved scalar handler that cannot throw can have a column fold: the same typed operation
// applied to whole columns of a region (see packet_block.h). Matching is by the exact scalar
// thunk, so an operator the caller registered over a builtin keeps its own behaviour.

namespace devils_script::detail {

enum class column_kind : uint8_t { invalid, number, integer, predicate };

template <typename T>
constexpr column_kind column_kind_of = std::is_same_v<T, script_float_t> ? column_kind::number :
  std::is_same_v<T, script_int_t> ? column_kind::integer : std::is_same_v<T, bool> ? column_kind::predicate : column_kind::invalid;

// A column holds one kind of value for its whole life (the planner fixes it), so the three arrays
// share storage.
struct packet_column {
  union {
    std::array<script_float_t, packet_width> numbers;
    std::array<script_int_t, packet_width> integers;
    std::array<bool, packet_width> predicates;
  };
  packet_column() noexcept {}

  template <typename T>
  auto& values() noexcept {
    if constexpr (std::is_same_v<T, script_float_t>) return numbers;
    else if constexpr (std::is_same_v<T, script_int_t>) return integers;
    else return predicates;
  }
};

struct column_fold {
  size_t arity;
  std::array<column_kind, 3> operands;
  column_kind result;
  void (*run)(packet_column*, const uint8_t*, uint8_t, size_t) noexcept;
};

const column_fold* find_column_fold(function_t scalar) noexcept;
script_float_t chance_value(uint64_t seed, uint64_t site, uint64_t script_seed, uint64_t stream) noexcept;

template <auto f, size_t... I>
void fold_columns(packet_column* columns, const uint8_t* operands, const uint8_t dst, const size_t count) noexcept {
  using fn = decltype(f);
  auto& output = columns[dst].values<final_stack_el_t<utils::function_result_type<fn>>>();
  const auto inputs = std::tuple{columns[operands[I]].values<final_stack_el_t<utils::function_argument_type<fn, I>>>().data()...};
  for (size_t i = 0; i < count; ++i) {
    output[i] = std::invoke(f, std::get<I>(inputs)[i]...);
  }
}

template <auto f, size_t... I>
inline constexpr column_fold column_fold_for{
  sizeof...(I), {column_kind_of<final_stack_el_t<utils::function_argument_type<decltype(f), I>>>...},
  column_kind_of<final_stack_el_t<utils::function_result_type<decltype(f)>>>, &fold_columns<f, I...>,
};

template <auto f, size_t... I>
constexpr const column_fold* no_throw_fold(std::index_sequence<I...>) noexcept {
  using fn = decltype(f);
  if constexpr (sizeof...(I) > 0 && sizeof...(I) <= 3 &&
                std::is_nothrow_invocable_v<fn, final_stack_el_t<utils::function_argument_type<fn, I>>...> &&
                column_kind_of<final_stack_el_t<utils::function_result_type<fn>>> != column_kind::invalid &&
                ((column_kind_of<final_stack_el_t<utils::function_argument_type<fn, I>>> != column_kind::invalid) && ...)) {
    return &column_fold_for<f, I...>;
  }
  return nullptr;
}

} // namespace devils_script::detail
