#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "devils_script/common.h"
#include "devils_script/container.h"
#include "devils_script/type_traits.h"

// Typed column operations for batch regions.
//
// A column fold applies one scalar operation to whole columns of a region (see src/packet_block.h).
// The scalar thunk and the fold call the same `f`, so both paths compute the same values. The planner
// looks a fold up by the exact scalar thunk of the resolved overload: builtins through a static table,
// host functions through the opt-in made by system::register_batch_function/register_batch_operator.
// Folds are static objects, so a prepared plan outlives the system that compiled it.
//
// Operands are numbers, integers or bools, at most max_fold_arity of them, plus an optional scope
// handle that the region gathers from the VM stack or the root argument. A fold reports failure
// instead of throwing: when `f` throws or a scope handle is invalid for any row, the region publishes
// nothing and those rows rerun on the scalar path, which raises the error as process() does.

namespace devils_script::detail {

enum class column_kind : uint8_t { invalid, number, integer, predicate };

template <typename T>
constexpr column_kind column_kind_of = std::is_same_v<T, script_float_t> ? column_kind::number :
  std::is_same_v<T, script_int_t> ? column_kind::integer : std::is_same_v<T, bool> ? column_kind::predicate : column_kind::invalid;

inline constexpr size_t max_fold_arity = 6;

// A column holds one kind of value while it is allocated (the planner fixes it), so the three arrays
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

  template <typename T>
  auto& start_values() noexcept {
    auto& storage = values<T>();
    // A reused slot can change type. Start the array's lifetime without initializing its elements.
    return *::new (static_cast<void*>(std::addressof(storage))) std::remove_reference_t<decltype(storage)>;
  }
};

struct column_fold {
  size_t arity;
  std::array<column_kind, max_fold_arity> operands;
  column_kind result;
  std::string_view scope_type;   // empty when the operation takes no scope
  bool (*run)(packet_column* columns, const uint8_t* operands, uint8_t dst, size_t count, const stack_element* scopes) noexcept;
};

template <typename F, size_t I>
using column_operand_t = final_stack_el_t<utils::function_argument_type<F, I>>;

template <auto f, typename HT, auto vf, size_t OFF, size_t... I>
bool fold_columns(packet_column* columns, const uint8_t* operands, const uint8_t dst, const size_t count,
                  [[maybe_unused]] const stack_element* scopes) noexcept {
  using fn = decltype(f);
  constexpr bool scoped = !utils::is_void_v<HT>;
  auto& output = columns[dst].start_values<final_stack_el_t<utils::function_result_type<fn>>>();
  [[maybe_unused]] const auto inputs = std::tuple{columns[operands[I]].values<column_operand_t<fn, I + OFF>>().data()...};
  const auto body = [&]() -> bool {
    for (size_t i = 0; i < count; ++i) {
      if constexpr (scoped) {
        const HT scope = scopes[i].get<HT>();
        if (!std::invoke(vf, scope)) return false;
        output[i] = std::invoke(f, scope, std::get<I>(inputs)[i]...);
      } else {
        output[i] = std::invoke(f, std::get<I>(inputs)[i]...);
      }
    }
    return true;
  };
  if constexpr (!scoped && std::is_nothrow_invocable_v<fn, column_operand_t<fn, I + OFF>...>) {
    return body();
  } else {
    try { return body(); } catch (...) { return false; }
  }
}

template <auto f, typename HT, auto vf, size_t OFF, size_t... I>
inline constexpr column_fold column_fold_for{
  sizeof...(I), {column_kind_of<column_operand_t<decltype(f), I + OFF>>...},
  column_kind_of<final_stack_el_t<utils::function_result_type<decltype(f)>>>,
  utils::is_void_v<HT> ? std::string_view() : utils::type_name<std::conditional_t<utils::is_void_v<HT>, int, HT>>(),
  &fold_columns<f, HT, vf, OFF, I...>,
};

template <typename F, typename HT>
constexpr size_t column_operand_offset = !utils::is_void_v<HT> && utils::is_void_v<utils::function_member_of<F>> ? 1 : 0;

template <typename F, size_t OFF, size_t... I>
constexpr bool column_signature_select(std::index_sequence<I...>) noexcept {
  return column_kind_of<final_stack_el_t<utils::function_result_type<F>>> != column_kind::invalid &&
         ((column_kind_of<column_operand_t<F, I + OFF>> != column_kind::invalid) && ...);
}

// Whether `F` called with scope type HT (void for none) has a column form. A plain bool, unlike a
// comparison of fold addresses, is a constant expression under every compiler mode (sanitizers too).
template <typename F, typename HT>
constexpr bool column_signature_v = [] {
  constexpr size_t off = column_operand_offset<F, HT>;
  constexpr size_t arity = utils::function_arguments_count<F> - off;
  if constexpr (arity > max_fold_arity) return false;
  else return column_signature_select<F, off>(std::make_index_sequence<arity>{});
}();

template <auto f, typename HT, auto vf, size_t OFF, size_t... I>
constexpr const column_fold* column_fold_select(std::index_sequence<I...>) noexcept {
  return &column_fold_for<f, HT, vf, OFF, I...>;
}

// The fold of `f` called with scope type HT and validity check vf, or nullptr when its signature has
// no column form.
template <auto f, typename HT, auto vf>
constexpr const column_fold* column_fold_of() noexcept {
  using fn = decltype(f);
  if constexpr (!column_signature_v<fn, HT>) return nullptr;
  else {
    constexpr size_t off = column_operand_offset<fn, HT>;
    return column_fold_select<f, HT, vf, off>(std::make_index_sequence<utils::function_arguments_count<fn> - off>{});
  }
}

template <auto f>
constexpr const column_fold* column_fold_of() noexcept {
  using scope = scope_t<decltype(f)>;
  return column_fold_of<f, scope, &is_valid<scope>>();
}

} // namespace devils_script::detail
