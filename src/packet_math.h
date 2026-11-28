#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>

#include "devils_script/basic_functions.h"
#include "devils_script/context.h"

// Typed arithmetic kernels for independent packets.
//
// A resolved scalar handler can have a one-instruction kernel and, for nonthrowing folds, a
// column transform for straight-line regions. Both invoke the same typed operation. The
// one-instruction path gathers active operands into contiguous arrays and publishes results
// to the corresponding contexts. Indexed instructions and top-of-stack folds retain their
// respective stack effects.
//
// The kernel returns the original row index with a failure and publishes successful earlier
// rows. A malformed operand is handled by the exact scalar instruction to preserve its
// diagnostics and stack behavior. The caller merges failures across instruction groups.

namespace devils_script::detail {

struct packet_result {
  size_t lane = 0;
  std::exception_ptr error;
};

enum class column_kind : uint8_t { invalid, number, integer, predicate };

template <typename T>
constexpr column_kind column_kind_of = std::is_same_v<T, script_float_t> ? column_kind::number :
  std::is_same_v<T, script_int_t> ? column_kind::integer : std::is_same_v<T, bool> ? column_kind::predicate : column_kind::invalid;

struct packet_column {
  std::array<script_float_t, packet_width> numbers;
  std::array<script_int_t, packet_width> integers;
  std::array<bool, packet_width> predicates;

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

struct packet_binding {
  packet_kernel kernel = nullptr;
  const column_fold* fold = nullptr;
};

packet_binding find_packet_binding(function_t scalar) noexcept;
script_float_t chance_value(uint64_t seed, uint64_t site, uint64_t script_seed, uint64_t stream) noexcept;
packet_result packet_chance(const script_container&, size_t, std::span<context* const>, const packet_mask&);

enum class packet_write { fold, replace_first, push };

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

template <auto f, bool safe, packet_write write, size_t... I>
packet_result packet_math(const script_container& script, const size_t pc, const std::span<context* const> rows,
                          const packet_mask& mask, std::index_sequence<I...>) {
  constexpr size_t arity = sizeof...(I);
  constexpr bool indexed = write != packet_write::fold;
  static_assert(arity > 0);
  using fn = decltype(f);
  std::array<int64_t, arity> indices{(int64_t(I) - int64_t(arity))...};
  if constexpr (indexed) {
    static_assert(arity == 2);
    const auto [first, second] = unpack2(script.cmds[pc].arg);
    indices = {first, second};
  }
  std::tuple<std::array<final_stack_el_t<utils::function_argument_type<fn, I>>, packet_width>...> inputs;
  std::array<final_stack_el_t<utils::function_result_type<fn>>, packet_width> results;
  std::array<size_t, packet_width> lanes;
  size_t count = 0;
  size_t scalar_lane = rows.size();

  for (size_t lane = 0; lane < rows.size(); ++lane) {
    if (!mask.test(lane)) continue;
    const auto& ctx = *rows[lane];
    const auto& stack = ctx.stack;
    const auto base = indexed ? int64_t(ctx.frame_base) : 0;
    const bool missing = indexed ? !((indices[I] + base >= 0 && indices[I] + base < int64_t(stack.size())) && ...) : stack.size() < arity;
    const bool full = write == packet_write::push && stack.size() >= stack._data.size();
    const bool wrong_type = safe && !(stack.template is<final_stack_el_t<utils::function_argument_type<fn, I>>>(indices[I] + base) && ...);
    if (missing || full || wrong_type) {
      // The exact scalar handler owns diagnostics and failure-time stack changes for malformed lanes.
      scalar_lane = lane;
      break;
    }
    ((std::get<I>(inputs)[count] = stack.template get<final_stack_el_t<utils::function_argument_type<fn, I>>>(indices[I] + base)), ...);
    lanes[count++] = lane;
  }

  const auto evaluate = [&](const size_t i) { return std::invoke(f, std::get<I>(inputs)[i]...); };
  packet_result failure;
  if constexpr (std::is_nothrow_invocable_v<fn, final_stack_el_t<utils::function_argument_type<fn, I>>...>) {
    for (size_t i = 0; i < count; ++i) {
      results[i] = evaluate(i);
    }
  } else {
    for (size_t i = 0; i < count; ++i) {
      try {
        results[i] = evaluate(i);
      } catch (...) {
        count = i;
        failure = {lanes[i], std::current_exception()};
        break;
      }
    }
  }
  for (size_t i = 0; i < count; ++i) {
    auto& ctx = *rows[lanes[i]];
    if constexpr (write == packet_write::replace_first) {
      ctx.stack.set(indices[0] + int64_t(ctx.frame_base), results[i]);
    } else {
      if constexpr (write == packet_write::fold) ctx.stack.resize(ctx.stack.size() - arity);
      ctx.stack.push(results[i]);
    }
    ++ctx.current_index;
  }
  if (!failure.error && scalar_lane < rows.size()) {
    auto* ctx = rows[scalar_lane];
    const auto& cmd = script.cmds[pc];
    try {
      std::invoke(cmd.fp, cmd.arg, ctx, &script);
      ++ctx->current_index;
    } catch (...) {
      return {scalar_lane, std::current_exception()};
    }
  }
  return failure;
}

template <auto f, bool safe, packet_write write = packet_write::fold>
packet_result packet_math(const script_container& script, const size_t pc, const std::span<context* const> rows,
                          const packet_mask& mask) {
  return packet_math<f, safe, write>(script, pc, rows, mask, std::make_index_sequence<utils::function_arguments_count<decltype(f)>>{});
}

} // namespace devils_script::detail
