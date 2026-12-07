#pragma once

#include <cstdint>
#include <cstddef> 
#include <array>
#include <vector>
#include <string_view>
#include <string>
#include <cstring>
#include <functional>
#include <iostream>
#include "devils_script/type_traits.h"
#include "devils_script/common.h"
#include "devils_script/container.h"

// Mutable runtime state for executing a compiled container.
//
// A context owns typed stacks for transient operands, saved values and arguments. A compiled
// container declares which slots it uses and can be reused with many contexts. Safe operations
// check slot type names before reads. Lists are created from the container via create_lists().
//
// Nested execute calls reuse the context with frame offsets. Compiled indices address slots
// relative to their frame, and the offsets are zero at top level. A callee's argument slots
// survive its return so in/out bindings can read back the final values.
//
// The caller can size the operand and saved stacks from the container's compile-time peaks.
// The argument stack keeps a fixed size. The context accepts any nonzero seed, which the
// container can override with its parse seed.

namespace devils_script {

struct script_profile;

#ifndef DEVILS_SCRIPT_DEFAULT_STACK_SIZE
#define DEVILS_SCRIPT_DEFAULT_STACK_SIZE 256
#endif

struct context {
  static constexpr size_t script_arguments_size = 8;
  // Bound native recursion through execute.
  static constexpr size_t max_execute_depth = 128;
  static constexpr size_t stack_size = DEVILS_SCRIPT_DEFAULT_STACK_SIZE;
  static constexpr size_t local_vars_size = 16;

  struct stack_t {
    size_t _size;
    std::vector<stack_element> _data;
    std::vector<std::string_view> _types;

    stack_t(const size_t max);

    template <typename T> requires(valid_stack_type<T>)
    bool is() const;

    template <typename T> requires(valid_stack_type<T>)
    bool is(const int64_t index) const;

    template <typename T> requires(valid_stack_type<T>)
    auto get() const -> final_stack_el_t<T>;

    template <typename T> requires(valid_stack_type<T>)
    auto safe_get() const -> final_stack_el_t<T>;

    template <typename T> requires(valid_stack_type<T>)
    void push(const T& val);

    template <typename T> requires(valid_stack_type<T>)
    auto get(const int64_t index) const -> final_stack_el_t<T>;

    template <typename T> requires(valid_stack_type<T>)
    auto safe_get(const int64_t index) const -> final_stack_el_t<T>;

    template <typename T> requires(valid_stack_type<T>)
    void set(const int64_t index, const T& val);

    template <typename T> requires(valid_stack_type<T>)
    auto pop() -> final_stack_el_t<T>;

    template <typename T> requires(valid_stack_type<T>)
    auto safe_pop() -> final_stack_el_t<T>;

    auto get_view() const -> stack_element::view;
    auto get_view(const int64_t index) const -> stack_element::view;

    void erase();
    void erase(const int64_t index);
    // Erase count slots starting at index with one shift.
    void erase_range(const int64_t index, const size_t count);
    void resize(const size_t size);
    stack_element element() const;
    stack_element element(const int64_t index) const;
    std::string_view type() const;
    std::string_view type(const int64_t index) const;
    size_t size() const;
    void push(const std::string_view &type, const stack_element &el);
    bool invalid(const int64_t index) const;
  };

  stack_t stack;
  stack_t saved_stack;
  stack_t args_stack;

  uint64_t prng_state;
  // Stable caller-defined stream key. Keep it across packet boundaries and worker changes.
  uint64_t random_stream = 0;
  size_t current_index;
  // Base of the current operand frame.
  size_t frame_base;
  // Bases of the current argument, saved-value and list frames.
  size_t arg_base;
  size_t saved_base;
  size_t list_base;
  size_t execute_depth = 0;   // `execute` frames currently running; see max_execute_depth
  // Callback calls (iterator and list-pipeline bodies) made in this run; see container_view::process.
  uint64_t callback_calls = 0;
  void* userptr;
  const script_container* current_script;
  // Set by `execute` for the one process() call that enters its callee's frame. Any other process()
  // on a context that is already running a script is rejected.
  const script_container* entering_script = nullptr;
  std::function<void(const std::string&)> trace;

  // Internal evaluation mode propagated through script callbacks and execute.
  bool describing = false;
  struct description_unavailable : std::runtime_error {
    description_unavailable() : std::runtime_error("execute is unavailable during describe") {}
  };
  any_stack _return_value;

  std::vector<std::vector<stack_element>> lists;
  // Runtime element types for lists populated by the VM. Empty tags also support raw lists supplied by the host.
  std::vector<std::string_view> list_types;
  // Set by script_profile::process for the run it profiles; see profile.h.
  script_profile* profile = nullptr;

  // Set the operand and saved stack capacities explicitly.
  context(const size_t stack_capacity, const size_t saved_capacity);

  // Use the same default capacities as the compiler limits.
  context();

  template <typename T> requires(valid_stack_type<T>)
  bool is_arg(const size_t index) const;

  template <typename T> requires(valid_stack_type<T>)
  auto get_arg(const size_t index) const -> final_stack_el_t<T>;

  template <typename T> requires(valid_stack_type<T>)
  auto safe_get_arg(const size_t index) const -> final_stack_el_t<T>;

  template <typename T> requires(valid_stack_type<T>)
  void set_arg(const size_t index, const T& val);

  template <typename T> requires(valid_stack_type<T>)
  bool is_saved(const size_t index) const;

  template <typename T> requires(valid_stack_type<T>)
  auto get_saved(const size_t index) const -> final_stack_el_t<T>;

  template <typename T> requires(valid_stack_type<T>)
  auto safe_get_saved(const size_t index) const -> final_stack_el_t<T>;

  template <typename T> requires(valid_stack_type<T>)
  void set_saved(const size_t index, const T& val);

  template <typename T> requires(valid_stack_type<T>)
  bool is_return() const;

  template <typename T> requires(valid_stack_type<T>)
  auto get_return() const -> final_stack_el_t<T>;

  template <typename T> requires(valid_stack_type<T>)
  auto safe_get_return() const -> final_stack_el_t<T>;

  template <typename T> requires(valid_stack_type<T>)
  void set_return(const T& val);

  void set_return(const std::string_view& type, const stack_element& el);
  std::string_view arg_type(const int64_t index) const;
  std::string_view saved_type(const int64_t index) const;
  std::string_view return_type() const;
  void clear();
  void create_lists(const script_container* scr);
  std::string_view check_list_type(size_t slot, std::string_view expected) const;
};

template <typename T> requires(valid_stack_type<T>)
bool context::stack_t::is() const {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_typeless_v<basic_T>) {
    return _size > 0;
  } else if constexpr (std::is_pointer_v<basic_T>) {
    using no_ptr_t = std::remove_cvref_t<std::remove_pointer_t<basic_T>>;
    return _size > 0 && (_types[_size - 1] == utils::type_name<no_ptr_t*>() || _types[_size - 1] == utils::type_name<const no_ptr_t*>());
  } else return _size > 0 && _types[_size - 1] == utils::type_name<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
bool context::stack_t::is(const int64_t index) const {
  using basic_T = final_stack_el_t<T>;
  const int64_t final_index = index >= 0 ? index : int64_t(_size) + index;
  if constexpr (is_typeless_v<basic_T>) {
    return final_index >= 0 && final_index < int64_t(_size);
  } else if constexpr (std::is_pointer_v<basic_T>) {
    using no_ptr_t = std::remove_cvref_t<std::remove_pointer_t<basic_T>>;
    return final_index >= 0 && final_index < int64_t(_size) && (_types[final_index] == utils::type_name<no_ptr_t*>() || _types[final_index] == utils::type_name<const no_ptr_t*>());
  } else return final_index >= 0 && final_index < int64_t(_size) && _types[final_index] == utils::type_name<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
auto context::stack_t::get() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_data[_size-1].mem, _types[_size-1]);
  } else return _data[_size-1].template get<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
auto context::stack_t::safe_get() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if (!is<basic_T>()) throw std::runtime_error(std::format("Top of the stack has element with type '{}', but trying to get '{}'", type(), utils::type_name<basic_T>()));
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_data[_size-1].mem, _types[_size-1]);
  } else return get<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
void context::stack_t::push(const T& val) {
  using basic_T = final_stack_el_t<T>;
  if (_size >= _data.size()) throw std::runtime_error("Stack overflow");
  if constexpr (is_typeless_v<basic_T>) {
    memcpy(_data[_size].mem, val._mem, MAXIMUM_STACK_VAL_SIZE);
    _types[_size] = val.type();
  } else {
    _data[_size].set(val);
    _types[_size] = utils::type_name<basic_T>();
  }
  _size += 1;
}

template <typename T> requires(valid_stack_type<T>)
auto context::stack_t::get(const int64_t index) const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  const int64_t final_index = index >= 0 ? index : int64_t(_size) + index;
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_data[final_index].mem, _types[final_index]);
  } else return _data[final_index].template get<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
auto context::stack_t::safe_get(const int64_t index) const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if (!is<basic_T>(index)) throw std::runtime_error(std::format("Stack element #{} has element with type '{}', but trying to get '{}'", index, type(index), utils::type_name<basic_T>()));
  const int64_t final_index = index >= 0 ? index : int64_t(_size) + index;
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_data[final_index].mem, _types[final_index]);
  } else return _data[final_index].template get<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
void context::stack_t::set(const int64_t index, const T& val) {
  using basic_T = final_stack_el_t<T>;
  const int64_t final_index = index >= 0 ? index : int64_t(_size) + index;
  if (final_index < 0 || final_index >= int64_t(_size)) throw std::runtime_error("Stack index out of range");
  if constexpr (is_typeless_v<basic_T>) {
    memcpy(_data[final_index].mem, val._mem, MAXIMUM_STACK_VAL_SIZE);
    _types[final_index] = val.type();
  } else {
    _data[final_index].set(val);
    _types[final_index] = utils::type_name<basic_T>();
  }
}

template <typename T> requires(valid_stack_type<T>)
auto context::stack_t::pop() -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if (_size == 0) throw std::runtime_error("Stack is empty");
  _size -= 1;
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_data[_size].mem, _types[_size]);
  } else return _data[_size].template get<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
auto context::stack_t::safe_pop() -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if (_size == 0) throw std::runtime_error("Stack is empty");
  if (!is<basic_T>()) throw std::runtime_error(std::format("Top of the stack has element with type '{}', but trying to get '{}'", type(), utils::type_name<basic_T>()));
  _size -= 1;
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_data[_size].mem, _types[_size]);
  } else return _data[_size].template get<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
bool context::is_arg(const size_t index) const {
  return args_stack.is<T>(index);
}

template <typename T> requires(valid_stack_type<T>)
auto context::get_arg(const size_t index) const -> final_stack_el_t<T> {
  return args_stack.get<T>(index);
}

template <typename T> requires(valid_stack_type<T>)
auto context::safe_get_arg(const size_t index) const -> final_stack_el_t<T> {
  return args_stack.safe_get<T>(index);
}

template <typename T> requires(valid_stack_type<T>)
void context::set_arg(const size_t index, const T& val) {
  args_stack.set<T>(index, val);
}

template <typename T> requires(valid_stack_type<T>)
bool context::is_saved(const size_t index) const {
  return saved_stack.is<T>(index);
}

template <typename T> requires(valid_stack_type<T>)
auto context::get_saved(const size_t index) const -> final_stack_el_t<T> {
  return saved_stack.get<T>(index);
}

template <typename T> requires(valid_stack_type<T>)
auto context::safe_get_saved(const size_t index) const -> final_stack_el_t<T> {
  return saved_stack.safe_get<T>(index);
}

template <typename T> requires(valid_stack_type<T>)
void context::set_saved(const size_t index, const T& val) {
  saved_stack.set<T>(index, val);
}

// An enum result is stored as the script integer, like every enum value on the stack.
template <typename T> requires(valid_stack_type<T>)
bool context::is_return() const {
  using basic_T = script_stack_el_t<T>;
  return return_type() == utils::type_name<basic_T>();
}

template <typename T> requires(valid_stack_type<T>)
auto context::get_return() const -> final_stack_el_t<T> {
  if constexpr (std::is_enum_v<std::remove_cvref_t<T>>) return static_cast<std::remove_cvref_t<T>>(_return_value.get<script_int_t>());
  else return _return_value.get<T>();
}

template <typename T> requires(valid_stack_type<T>)
auto context::safe_get_return() const -> final_stack_el_t<T> {
  using basic_T = final_stack_el_t<T>;
  if constexpr (is_typeless_v<basic_T>) {
    return basic_T(_return_value._mem, _return_value.type());
  } else {
    if (!is_return<T>()) throw std::runtime_error(std::format("Could not get return value of type '{}', actual return value has type '{}'", utils::type_name<script_stack_el_t<T>>(), _return_value.type()));
    return get_return<T>();
  }
}

template <typename T> requires(valid_stack_type<T>)
void context::set_return(const T& val) {
  using basic_T = final_stack_el_t<T>;
  // Fields are written in place: copying a temporary any_stack stalls store forwarding.
  if constexpr (is_typeless_v<basic_T>) {
    memcpy(_return_value._mem, val._mem, MAXIMUM_STACK_VAL_SIZE);
    _return_value._type = val.type();
  } else {
    detail::store_stack_bytes(_return_value._mem, basic_T(val));
    _return_value._type = utils::type_name<basic_T>();
  }
}

template <typename R, typename Arg>
R script_function<R(Arg)>::operator()(Arg in) const {
  if (!*this) throw std::runtime_error("Trying to call empty script_function");
  // Restore the stack if the callback throws: the native caller may catch it and continue.
  const size_t base = ctx->stack.size();
  try {
    ctx->stack.push(in);
    container_view v(scr, start, end);
    v.process(ctx);
    if constexpr (!utils::is_void_v<R>) {
      return ctx->stack.safe_pop<R>();
    }
  } catch (...) {
    ctx->stack.resize(base);
    throw;
  }
}

}
