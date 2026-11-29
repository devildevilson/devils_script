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

#include "devils_script/detail/column_fold.h"

// Builtin column folds: the static thunk -> fold table lives in system_builtins.cpp.

namespace devils_script::detail {

const column_fold* find_column_fold(function_t scalar) noexcept;
script_float_t chance_value(uint64_t seed, uint64_t site, uint64_t script_seed, uint64_t stream) noexcept;

} // namespace devils_script::detail
