#pragma once

// Template implementation of `system` registration and parse helpers.
//
// This file is included from `system.h` because most registration code depends on the exact
// user callback type. It performs parse-time argument checking, emits call instructions,
// registers function/operator metadata, and provides typed `system::parse` entry points.
//
// The code intentionally keeps semantic type information in `parse_ctx::stack_types` while
// emitting commands. That lets the compiler validate script blocks before execution and lets
// safe/unsafe runtime opcodes share the same generated command stream.

namespace devils_script {

template <typename T>
  requires(valid_stack_el_type_v<T>)
void system::register_arithmetic_type(std::string block_name, const int32_t priority) {
  using type = final_stack_el_t<T>;
  const auto name = std::string(utils::type_name<type>());
  arithmetic_types[name] = arithmetic_type_data{ utils::type_name<type>(), std::move(block_name), priority };
}

template <typename FROM, typename TO>
  requires(valid_stack_el_type_v<FROM> && valid_stack_el_type_v<TO>)
void system::register_implicit_conversion(const int32_t cost) {
  if (cost < 0) raise_error("Implicit conversion cost must be non-negative");
  using from_t = final_stack_el_t<FROM>;
  using to_t = final_stack_el_t<TO>;
  conversion_data data{
    utils::type_name<from_t>(),
    utils::type_name<to_t>(),
    cost,
    &convert<from_t, to_t>,
    &convert_unsafe<from_t, to_t>
  };
  auto& edges = implicit_conversions[std::string(data.from)];
  // Re-registration updates the edge without changing tie-breaking order.
  for (auto& edge : edges) {
    if (edge.to == data.to) { edge = data; return; }
  }
  edges.push_back(data);
}

namespace detail {
template <typename F> void record_signature_equality();
template <typename T>
void record_value_equality() {
  using U = std::remove_cvref_t<T>;
  if constexpr (utils::detail::function_traits_v2<U>::is_std_function) record_signature_equality<U>();
  else if constexpr (!utils::is_void_v<U>) register_equality<final_stack_el_t<U>>();
}
// Every type a registered function can hand to a script: result, scope, arguments, callback arguments.
template <typename F>
void record_signature_equality() {
  record_value_equality<utils::function_result_type<F>>();
  record_value_equality<utils::function_member_of<F>>();
  utils::static_for<utils::function_arguments_count<F>>([](auto index) {
    record_value_equality<utils::function_argument_type<F, index>>();
  });
}
}

namespace detail {
// Use the registered scope type when displaying the signature.
template <typename F, size_t first_argument_index>
std::vector<std::string_view> make_argument_type_list() {
  std::vector<std::string_view> out;
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  out.reserve(sig_args_count - first_argument_index);
  utils::static_for<sig_args_count - first_argument_index>([&](auto index) {
    constexpr size_t arg_index = first_argument_index + index;
    using arg_type = final_stack_el_t<utils::function_argument_type<F, arg_index>>;
    if constexpr (!utils::is_void_v<arg_type>) out.push_back(utils::type_name<arg_type>());
  });
  return out;
}

// Argument names, types and optionality for the dump; a callback reports its element and result types.
template <typename F, size_t first_argument_index>
std::vector<system::command_data::argument_info> make_argument_info(const std::vector<std::string>& names) {
  std::vector<system::command_data::argument_info> out;
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  utils::static_for<sig_args_count - first_argument_index>([&](auto index) {
    constexpr size_t arg_index = first_argument_index + index;
    using raw_type = std::remove_cvref_t<utils::function_argument_type<F, arg_index>>;
    system::command_data::argument_info info;
    if (index < names.size()) info.name = names[index];
    if constexpr (is_valid_argument_function_v<raw_type>) {
      using value_type = std::remove_cvref_t<utils::function_result_type<raw_type>>;
      using input_type = std::remove_cvref_t<utils::function_argument_type<raw_type, 0>>;
      if constexpr (utils::is_void_v<value_type>) info.type = "void";
      else info.type = utils::type_name<final_stack_el_t<value_type>>();
      info.callback_input = utils::type_name<final_stack_el_t<input_type>>();
    } else {
      using arg_type = final_stack_el_t<raw_type>;
      if constexpr (utils::is_void_v<arg_type>) return;
      else if constexpr (utils::is_optional_v<arg_type>) {
        info.type = utils::type_name<final_stack_el_t<utils::optional_value_t<arg_type>>>();
        info.optional = true;
      } else info.type = utils::type_name<arg_type>();
    }
    out.push_back(std::move(info));
  });
  return out;
}
}

template <typename Arg>
size_t system::parse_args(
  parse_ctx* ctx, 
  container* scr, 
  const command_block& args, 
  const size_t offset, 
  const size_t index, 
  const std::vector<std::string>& func_args_names
) const {
  return parse_args<Arg>(ctx, scr, args, offset, index, func_args_names, nullptr);
}

template <typename Arg>
size_t system::parse_args(
  parse_ctx* ctx, 
  container* scr, 
  const command_block& block, 
  const size_t offset, 
  const size_t index, 
  const std::vector<std::string>& func_args_names, 
  const argument_callback& fn
) const {
  using cur_arg_type = final_stack_el_t<Arg>;
  constexpr bool is_optional = utils::is_optional_v<cur_arg_type>;

  const auto curfname = ctx->function_names.back();

  if (block.empty()) return offset;
  if (command_block cb(block, offset); cb.name() == custom_description_constant || (func_args_names.empty() && condition_consumed(ctx, cb))) {
    return parse_args<Arg>(ctx, scr, block, offset + cb.size(), index, func_args_names, fn);
  }

  size_t next_size = 0;
  {
    command_block arg_block;
    if (!func_args_names.empty()) {
      if (index >= func_args_names.size()) return offset;
      const auto& name = func_args_names[index];
      if (name == custom_description_constant) raise_error(std::format("Using 'custom_description' as name of an argument is not allowed"));

      arg_block = block.find(name);
    } else {
      arg_block = command_block(block, offset);

      if (arg_block.empty()) return offset;
      if constexpr (!is_optional) {
        if (arg_block.empty()) raise_error(std::format("Could not find argument #{} for function '{}'", index, curfname));
      }
    }

    const auto& name = !func_args_names.empty() ? func_args_names[index] : std::string();
    reject_ignored_condition(arg_block, curfname);
    next_size = parse_arg<Arg>(ctx, scr, arg_block, index, std::string_view(), std::string_view(), name, fn);
  }

  if (next_size == 0) return 0;
  if (ctx->is_ignore()) {
    // A positional effect gives way to the next child; a name always finds the same one.
    if (!func_args_names.empty()) raise_error(std::format("Argument '{}' of function '{}' produces no value", func_args_names[index], curfname));
    if (command_block cb(block, offset + next_size); cb.empty() && index == 0) 
      raise_error(std::format("Seems like there is no data except block that returns 'ignore_value' - it is very dangerous in this language design, function: '{}'", block.name()));
    while (ctx->pop_while_ignore()) {}
    return parse_args<Arg>(ctx, scr, block, offset + next_size, index, func_args_names, fn);
  } else {
    return parse_args<Arg>(ctx, scr, block, offset + next_size, index+1, func_args_names, fn);
  }
}

template <size_t I, size_t LI, size_t SIZE, typename F>
size_t system::parse_args(parse_ctx* ctx, container* scr, const command_block& args, const size_t offset, const std::vector<std::string>& func_args_names) const {
  return parse_args<I, LI, SIZE, F>(ctx, scr, args, offset, func_args_names, nullptr);
}

template <size_t I, size_t LI, size_t SIZE, typename F>
size_t system::parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names, const argument_callback& fn) const {
  constexpr bool is_not_member_func = is_not_member_function<F>;
  using scope_type = scope_t<F>;
  constexpr bool requires_scope = !utils::is_void_v<scope_type>;
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  constexpr size_t args_count = sig_args_count - size_t(requires_scope && is_not_member_func);
  using cur_arg_type = final_stack_el_t<utils::function_argument_type<F, I>>;
  constexpr bool is_optional = utils::is_optional_v<cur_arg_type>;

  const auto curfname = ctx->function_names.back();

  if (command_block cb(block, offset); cb.name() == custom_description_constant) {
    return parse_args<I, LI, F>(ctx, scr, block, offset + cb.size(), func_args_names, fn);
  }

  if constexpr (I < SIZE && !utils::is_void_v<cur_arg_type>) {
    if (block.empty()) raise_error(std::format("Not enought arguments for function '{}'", curfname));

    size_t next_size = 0;
    {
      std::string_view override_block_behaviour;
      command_block arg_block;
      if (!func_args_names.empty()) {
        if (LI >= args_count && LI >= func_args_names.size()) return 0;
        if (LI >= func_args_names.size()) raise_error(std::format("Function '{}' arguments names must be providen for every argument", curfname));
        const auto& name = func_args_names[LI];
        if (name == custom_description_constant) raise_error(std::format("Using 'custom_description' as name of an argument is not allowed"));

        arg_block = block.find(name);
        if constexpr (!is_optional) {   // an absent optional is passed as an invalid element
          if (arg_block.empty()) raise_error(std::format("Could not find argument '{}' for function '{}'", name, curfname));
        }
      } else {
        arg_block = command_block(block, offset);
        next_size = arg_block.size();
        if (LI >= args_count && arg_block.empty()) return 0;
        if constexpr (!is_optional) {
          if (arg_block.empty()) raise_error(std::format("Could not find argument #{} for function '{}'", LI, curfname));
        }
      }

      const auto& name = !func_args_names.empty() ? func_args_names[LI] : std::string();
      reject_ignored_condition(arg_block, curfname);
      next_size = parse_arg<I, LI, F>(ctx, scr, arg_block, std::string_view(), override_block_behaviour, name, fn);
    }

    if (ctx->is_ignore()) {
      if (!func_args_names.empty()) raise_error(std::format("Argument '{}' of function '{}' produces no value", func_args_names[LI], curfname));
      if (command_block cb(block, offset + next_size); cb.empty() && LI == 0) 
        raise_error(std::format("Seems like there is no data except block that returns 'ignore_value' - it is very dangerous in this language design, function: '{}'", block.name()));
      while (ctx->pop_while_ignore()) {}
      return parse_args<I, LI, F>(ctx, scr, block, offset + next_size, func_args_names, fn);
    } else {
      return parse_args<I+1, LI+1, F>(ctx, scr, block, offset + next_size, func_args_names, fn);
    }
  }

  return offset;
}

template <size_t I, size_t LI, typename F>
size_t system::parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names) const {
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  return parse_args<I, LI, sig_args_count, F>(ctx, scr, block, offset, func_args_names, nullptr);
}

template <size_t I, size_t LI, typename F>
size_t system::parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names, const argument_callback& fn) const {
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  return parse_args<I, LI, sig_args_count, F>(ctx, scr, block, offset, func_args_names, fn);
}

template <size_t I, size_t LI, typename F>
size_t system::parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_expected, const std::string_view& override_func, const std::string& arg_name, const argument_callback& fn) const {
  using cur_arg_type = final_stack_el_t<utils::function_argument_type<F, I>>;
  return parse_arg<cur_arg_type>(ctx, scr, block, LI, override_expected, override_func, arg_name, fn);
}

template <typename Arg>
size_t system::parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const size_t index, const std::string_view& override_expected, const std::string_view& override_func, const std::string& arg_name, const argument_callback& fn) const {
  using cur_arg_type = final_stack_el_t<Arg>;
  constexpr auto cur_arg_type_name = utils::type_name<cur_arg_type>();
  constexpr bool is_optional = utils::is_optional_v<cur_arg_type>;
  // Check optional arguments by value type. Absence uses an invalid element.
  using value_arg_type = std::conditional_t<is_optional, final_stack_el_t<utils::optional_value_t<cur_arg_type>>, cur_arg_type>;
  constexpr auto value_arg_type_name = utils::type_name<value_arg_type>();

  // An absent optional argument still has to push its invalid element (below).
  if (block.empty() && !is_optional) return 0;
  if (block.name() == custom_description_constant) return block.size();

  const auto curfname = ctx->function_names.back();

  set_expected_type set(ctx, override_expected.empty() ? cur_arg_type_name : override_expected);
  nest_level_changer nlc(ctx);

  if constexpr (!is_optional) {
    if (!arg_name.empty()) {
      if (block.empty()) raise_error(std::format("Could not find argument '{}' for function '{}'", arg_name, curfname));
    } else {
      if (block.empty()) raise_error(std::format("Could not find argument #{} for function '{}'", index, curfname));
    }
  }
  
  std::string_view override_lvalue;
  if (!arg_name.empty()) {
    if constexpr (is_optional) {
      using opt_t = std::remove_cvref_t<utils::optional_value_t<cur_arg_type>>;
      if constexpr (utils::is_void_v<opt_t>) override_lvalue = "__effect_block";
      else if constexpr (std::is_same_v<bool, opt_t>) override_lvalue = "AND";
      else if constexpr (std::is_fundamental_v<opt_t>) override_lvalue = "ADD";
      else if constexpr (std::is_same_v<std::string_view, opt_t>) override_lvalue = "__string_block";
      else override_lvalue = "__object_block";
    } else {
      if constexpr (utils::is_void_v<cur_arg_type>) override_lvalue = "__effect_block";
      else if constexpr (std::is_same_v<bool, cur_arg_type>) override_lvalue = "AND";
      else if constexpr (std::is_fundamental_v<cur_arg_type>) override_lvalue = "ADD";
      else if constexpr (std::is_same_v<std::string_view, cur_arg_type>) override_lvalue = "__string_block";
      else override_lvalue = "__object_block";
    }
    if (const auto block_name = arithmetic_block_for(cur_arg_type_name); !block_name.empty()) override_lvalue = block_name;
  }

  if (!override_func.empty()) override_lvalue = override_func;

  const auto start = begin_description(ctx, scr, block);

  if constexpr (is_optional) {
    using cur_t = std::remove_cvref_t<utils::optional_value_t<cur_arg_type>>;
    set_expected_type set(ctx, utils::type_name<cur_t>());

    if (block.empty()) {
      push_basic_function(ctx, scr, basicf::pushinvalid, 0);
      ctx->push<cur_t>();
    } else {
      if constexpr (std::is_enum_v<cur_t>) {
        const auto enum_str = block.size() == 1 ? block.name() : command_block(block, 1).name();
        constexpr auto enum_name = utils::type_name<std::remove_cvref_t<cur_t>>();
        push_enum_literal(ctx, scr, enum_name, enum_str);
      } else dispatch_node(ctx, scr, block, override_lvalue);
    }
  } else {
    if constexpr (std::is_enum_v<cur_arg_type>) {
      const auto enum_str = block.size() == 1 ? block.name() : command_block(block, 1).name();
      constexpr auto enum_name = utils::type_name<std::remove_cvref_t<cur_arg_type>>();
      push_enum_literal(ctx, scr, enum_name, enum_str);
    } else dispatch_node(ctx, scr, block, override_lvalue);
  }

  // A skipped `?=` call leaves an invalid element; a string parameter gets an empty string instead.
  if constexpr (std::is_same_v<value_arg_type, std::string_view> && !is_optional) {
    if (block.nullable() && !ctx->is_ignore()) scr->cmds.emplace_back(container::command(&invalid_to_empty_string, INT64_C(0)));
  }

  if (!arg_name.empty() && !block.empty()) { // special case - named argument description
    const auto cd = block.find(custom_description_constant);
    const auto cd_str = static_string_arg(cd, custom_description_constant);
    const auto tok = block.name() == "__empty_lvalue" ? override_lvalue : block.name();
    setup_block_description(ctx, scr, tok, cd_str, start, container::description_node_kind::argument);
  }

  if constexpr (std::is_fundamental_v<value_arg_type>) {
    if (!ctx->is_ignore()) {
      if (ctx->is_bool()) setup_type_conversion<bool, value_arg_type>(ctx, scr);
      if (ctx->is_integral()) setup_type_conversion<int64_t, value_arg_type>(ctx, scr);
      // Emit widening directly. Narrowing requires to_int.
      if constexpr (!std::is_integral_v<value_arg_type> || std::is_same_v<bool, value_arg_type>) {
        if (ctx->is_number()) setup_type_conversion<double, value_arg_type>(ctx, scr);
      }
    }
  }

  if (!ctx->is_ignore() && ctx->top() != value_arg_type_name && can_convert_implicitly(ctx->top(), value_arg_type_name)) {
    setup_type_conversion(ctx, scr, ctx->top(), value_arg_type_name);
  }

  if constexpr (std::is_enum_v<value_arg_type>) {
    if (!ctx->is_ignore() && !ctx->is<int64_t>())
      raise_argument_type_error(block, std::format("Could not parse argument {} for function '{}': function expects enum '{}', but got '{}'", index, curfname, value_arg_type_name, ctx->top()));
  } else if (!is_typeless_v<value_arg_type> && !ctx->is_ignore() && !ctx->is<value_arg_type>()) {
    raise_argument_type_error(block, std::format("Could not parse argument {} for function '{}': function expects '{}', but got '{}'", index, curfname, value_arg_type_name, ctx->top()));
  }

  // Skip effects that leave no operand.
  if (fn && !ctx->is_ignore()) std::invoke(fn, ctx, scr, index, block);

  return block.size();
}

template <size_t I, size_t LI, typename F>
size_t system::parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_expected, const basicf& override_block_behaviour, const std::string& arg_name, const argument_callback& fn) const {
  using cur_arg_type = final_stack_el_t<utils::function_argument_type<F, I>>;
  return parse_arg<cur_arg_type>(ctx, scr, block, LI, override_expected, override_block_behaviour, arg_name, fn);
}

template <typename Arg>
size_t system::parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const size_t index, const std::string_view& override_expected, const basicf& override_block_behaviour, const std::string& arg_name, const argument_callback& fn) const {
  using cur_arg_type = final_stack_el_t<Arg>;
  constexpr auto cur_arg_type_name = utils::type_name<cur_arg_type>();
  constexpr bool is_optional = utils::is_optional_v<cur_arg_type>;
  // Check optional arguments by value type. Absence uses an invalid element.
  using value_arg_type = std::conditional_t<is_optional, final_stack_el_t<utils::optional_value_t<cur_arg_type>>, cur_arg_type>;
  constexpr auto value_arg_type_name = utils::type_name<value_arg_type>();

  // An absent optional argument still has to push its invalid element (below).
  if (block.empty() && !is_optional) return 0;
  if (block.name() == custom_description_constant) return block.size();

  const auto curfname = ctx->function_names.back();

  set_expected_type set(ctx, override_expected.empty() ? cur_arg_type_name : override_expected);
  nest_level_changer nlc(ctx);

  if constexpr (!is_optional) {
    if (!arg_name.empty()) {
      if (block.empty()) raise_error(std::format("Could not find argument '{}' for function '{}'", arg_name, curfname));
      if constexpr (std::is_enum_v<cur_arg_type>) {
        if (block.args_count() != 1 || block.size() != 2) raise_error(std::format("Bad enum special case in function '{}' arg '{}'", curfname, arg_name));
      }
    } else {
      if (block.empty()) raise_error(std::format("Could not find argument #{} for function '{}'", index, curfname));
    }
  }

  basicf local_override_block_behaviour;
  if (!arg_name.empty()) {
    if constexpr (is_optional) {
      using opt_t = std::remove_cvref_t<utils::optional_value_t<cur_arg_type>>;
      if constexpr (utils::is_void_v<opt_t>) local_override_block_behaviour = basicf::effect_block;
      else if constexpr (std::is_same_v<bool, opt_t>) local_override_block_behaviour = basicf::AND;
      else if constexpr (std::is_fundamental_v<opt_t>) local_override_block_behaviour = basicf::ADD;
      else if constexpr (std::is_same_v<std::string_view, opt_t>) local_override_block_behaviour = basicf::string_block;
      else local_override_block_behaviour = basicf::object_block;
    } else {
      if constexpr (utils::is_void_v<cur_arg_type>) local_override_block_behaviour = basicf::effect_block;
      else if constexpr (std::is_same_v<bool, cur_arg_type>) local_override_block_behaviour = basicf::AND;
      else if constexpr (std::is_fundamental_v<cur_arg_type>) local_override_block_behaviour = basicf::ADD;
      else if constexpr (std::is_same_v<std::string_view, cur_arg_type>) local_override_block_behaviour = basicf::string_block;
      else local_override_block_behaviour = basicf::object_block;
    }
    if (const auto block_name = arithmetic_block_for(cur_arg_type_name); block_name == "ADD") local_override_block_behaviour = basicf::ADD;
  }

  if (override_block_behaviour != basicf::invalid) local_override_block_behaviour = override_block_behaviour;

  const auto start = begin_description(ctx, scr, block);

  if constexpr (is_optional) {
    using cur_t = std::remove_cvref_t<utils::optional_value_t<cur_arg_type>>;
    set_expected_type set(ctx, utils::type_name<cur_t>());

    if (block.empty()) {
      push_basic_function(ctx, scr, basicf::pushinvalid, 0);
      ctx->push<cur_t>();
    } else {
      if constexpr (std::is_enum_v<cur_t>) {
        const auto enum_str = block.size() == 1 ? block.name() : command_block(block, 1).name();
        constexpr auto enum_name = utils::type_name<std::remove_cvref_t<cur_t>>();
        push_enum_literal(ctx, scr, enum_name, enum_str);
      } else fold_block(ctx, scr, block, local_override_block_behaviour);
    }
  } else {
    if constexpr (std::is_enum_v<cur_arg_type>) {
      const auto enum_str = block.size() == 1 ? block.name() : command_block(block, 1).name();
      constexpr auto enum_name = utils::type_name<std::remove_cvref_t<cur_arg_type>>();
      push_enum_literal(ctx, scr, enum_name, enum_str);
    } else fold_block(ctx, scr, block, local_override_block_behaviour);
  }

  // A skipped `?=` call leaves an invalid element; a string parameter gets an empty string instead.
  if constexpr (std::is_same_v<value_arg_type, std::string_view> && !is_optional) {
    if (block.nullable() && !ctx->is_ignore()) scr->cmds.emplace_back(container::command(&invalid_to_empty_string, INT64_C(0)));
  }

  if (!arg_name.empty() && !block.empty()) { // special case - named argument description
    const auto cd = block.find(custom_description_constant);
    const auto cd_str = static_string_arg(cd, custom_description_constant);
    const auto tok = block.name();
    setup_block_description(ctx, scr, tok, cd_str, start, container::description_node_kind::argument);
  }

  if constexpr (std::is_fundamental_v<value_arg_type>) {
    if (!ctx->is_ignore()) {
      if (ctx->is_bool()) setup_type_conversion<bool, value_arg_type>(ctx, scr);
      if (ctx->is_integral()) setup_type_conversion<int64_t, value_arg_type>(ctx, scr);
      // Emit widening directly. Narrowing requires to_int.
      if constexpr (!std::is_integral_v<value_arg_type> || std::is_same_v<bool, value_arg_type>) {
        if (ctx->is_number()) setup_type_conversion<double, value_arg_type>(ctx, scr);
      }
    }
  }

  if (!ctx->is_ignore() && ctx->top() != value_arg_type_name && can_convert_implicitly(ctx->top(), value_arg_type_name)) {
    setup_type_conversion(ctx, scr, ctx->top(), value_arg_type_name);
  }

  if constexpr (std::is_enum_v<value_arg_type>) {
    if (!ctx->is_ignore() && !ctx->is<int64_t>())
      raise_argument_type_error(block, std::format("Could not parse argument {} for function '{}': function expects enum '{}', but got '{}'", index, curfname, value_arg_type_name, ctx->top()));
  } else if (!is_typeless_v<value_arg_type> && !ctx->is_ignore() && !ctx->is<value_arg_type>()) {
    raise_argument_type_error(block, std::format("Could not parse argument {} for function '{}': function expects '{}', but got '{}'", index, curfname, value_arg_type_name, ctx->top()));
  }

  // Skip effects that leave no operand.
  if (fn && !ctx->is_ignore()) std::invoke(fn, ctx, scr, index, block);

  return block.size();
}

template <typename FROM, typename TO>
void system::setup_type_conversion(parse_ctx* ctx, container* scr) const {
  if (std::is_same_v<FROM, TO>) return;
  constexpr auto from_name = utils::type_name<final_stack_el_t<FROM>>();
  constexpr auto to_name = utils::type_name<final_stack_el_t<TO>>();
  if (can_convert_implicitly(from_name, to_name)) {
    setup_type_conversion(ctx, scr, from_name, to_name);
    return;
  }
  if (!std::is_fundamental_v<FROM> && !std::is_same_v<final_stack_el_t<FROM>, bool>) raise_error(std::format("Could not convert from '{}' to '{}'", from_name, to_name));
  if (!std::is_fundamental_v<TO> && !std::is_same_v<final_stack_el_t<TO>, bool>) raise_error(std::format("Could not convert from '{}' to '{}'", from_name, to_name));

  // Use the same conversion thunk as registry-based widening.
  const function_t fs[] = { &convert_unsafe<final_stack_el_t<FROM>, final_stack_el_t<TO>>, &convert<final_stack_el_t<FROM>, final_stack_el_t<TO>> };
  scr->cmds.push_back(container::command(fs[size_t(safety())], INT64_C(0)));
  scr->note_conversion(fs[size_t(safety())], from_name, to_name);

  if (!ctx->is<FROM>()) raise_error(std::format("Wrong FROM type '{}' - stack last type is '{}'", ctx->stack_types.back(), from_name));
  ctx->stack_types.back() = to_name;
  ctx->conversion_cost += 1;
}

template <auto f, typename HT, is_valid_t<HT> vf>
  requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
void system::emit_call_instruction(parse_ctx*, container* scr, function_t safe, function_t unsafe, const int64_t scope_index, const bool named) const {
  using F = decltype(f);
  using ret_type = std::remove_cvref_t<utils::function_result_type<F>>;
  constexpr bool scoped = !utils::is_void_v<HT>;
  const auto fp = safety() ? safe : unsafe;
  scr->cmds.push_back(container::command(fp, scope_index));
  scr->note_call({
    .fp = fp,
    .operands = uint8_t(utils::function_arguments_count<F> - size_t(scoped && is_not_member_function<F>)),
    .named = named,
    .pushes = !utils::is_void_v<ret_type> && !std::is_same_v<ret_type, ignore_value>,
    .scoped = scoped,
    .list = std::is_same_v<std::remove_cvref_t<HT>, internal::thisctxlist>,
    .check = &detail::check_call<f, HT, vf>
  });
}

template <typename RetT>
void system::apply_call_stack_effect(parse_ctx* ctx, const size_t pops) const {
  for (size_t i = 0; i < pops; ++i) ctx->pop();
  if constexpr (!utils::is_void_v<RetT>) ctx->push<RetT>();
}

template <auto f, typename HT, is_valid_t<HT> vf>
  requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
void system::register_function(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f) {
  using F = decltype(f);
  register_function<f, HT, on_effect_t<F, HT>(nullptr), vf>(std::move(name), std::move(func_args_names), std::move(init_f));
}

template <auto f>
  requires(valid_function_type<decltype(f)>)
void system::register_function(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f) {
  using F = decltype(f);
  using scope_type = scope_t<F>;
  constexpr auto eff_ptr = on_effect_t<F, scope_type>(nullptr);
  constexpr auto val_ptr = &is_valid<scope_type>;
  register_function<f, scope_type, eff_ptr, val_ptr>(std::move(name), std::move(func_args_names), std::move(init_f));
}

template <auto f, typename HT, on_effect_t<decltype(f), HT> eff, is_valid_t<HT> vf>
  requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
void system::register_function(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f) {
  using F = decltype(f);
  constexpr size_t info_first_argument = size_t(!utils::is_void_v<std::remove_cvref_t<HT>> && is_not_member_function<F>);
  auto arguments = detail::make_argument_info<F, info_first_argument>(func_args_names);
  const bool has_argument_names = !func_args_names.empty();
  const bool special_form = static_cast<bool>(init_f);
  if (has_argument_names && !special_form) {
    if (func_args_names.size() != arguments.size())
      raise_error(std::format("Function '{}' requires a name for each of its {} arguments, got {} names", name, arguments.size(), func_args_names.size()));
    for (auto arg = func_args_names.begin(); arg != func_args_names.end(); ++arg) {
      if (arg->empty() || std::find(func_args_names.begin(), arg, *arg) != arg)
        raise_error(std::format("Function '{}' requires non-empty, unique argument names", name));
    }
  }

  auto func = [func_args_names = std::move(func_args_names), init_f = std::move(init_f), registered_name = name]
    (emitter& e, const command_block& args) -> size_t
  {
    [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
    using memder_of = utils::function_member_of<F>;
    using scope_type = std::conditional_t<utils::is_void_v<HT>, memder_of, std::remove_cvref_t<HT>>;
    using ret_type = script_stack_el_t<utils::function_result_type<F>>;
    constexpr bool is_not_member_func = utils::is_void_v<memder_of>;
    constexpr bool requires_scope = !utils::is_void_v<scope_type>;
    constexpr size_t sig_args_count = utils::function_arguments_count<F>;
    constexpr size_t args_count = sig_args_count - size_t(requires_scope && is_not_member_func);
    constexpr auto uftype = get_user_function_type<F>();
    constexpr size_t first_argument_index = size_t(requires_scope && is_not_member_func);
    using first_argument = final_stack_el_t<utils::function_argument_type<F, first_argument_index>>;
    constexpr bool unlimited_args = args_count == 2 &&
      std::is_same_v<std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>, std::remove_cvref_t<utils::function_argument_type<F, first_argument_index + 1>>>&&
      std::is_same_v<std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>, std::remove_cvref_t<utils::function_result_type<F>>>;
    constexpr auto stn = scope_type_name<scope_type>();
    const auto curfname = ctx->function_names.back();

    const bool expected_void = type_is_void(ctx->expected_type);
    if (uftype == user_function_type::effect && !expected_void) sys->raise_error(std::format("Function effect '{}' called in not effect context", curfname));
    // An untyped scope is checked below, where its type gets committed.
    if (!utils::is_void_v<scope_type> && !ctx->is_scope<scope_type>() && ctx->current_scope_type() != utils::type_name<element_view>())
      sys->raise_error(std::format("Trying to call function '{}' in wrong scope context: {} != {}", curfname, ctx->current_scope_type(), stn));

    if (!init_f) {
      // Braces pass arguments by name, parentheses and `f = x` by position.
      const bool by_name = !func_args_names.empty() && args.braced_args();
      static const std::vector<std::string> no_names;
      const auto& arg_names = by_name ? func_args_names : no_names;
      if constexpr (uftype != user_function_type::object) {
        if (by_name) sys->check_named_arguments(args, curfname, func_args_names);
      }

      if constexpr (!unlimited_args) {
        if (!by_name && args_count != 0 && args.args_count() > args_count) sys->raise_error(std::format("Too many arguments for function '{}'", args.name()));
        // A parameterless call only accepts a body if it returns a scope.
        if constexpr (args_count == 0 && uftype != user_function_type::object) {
          for (const auto& child : args.children()) {
            const auto n = child.name();
            if (n != "condition" && n != custom_description_constant && n != "value" && n != "weight")
              sys->raise_error(std::format("Function '{}' takes no arguments, got '{}'", args.name(), n));
          }
        }
      }

      int64_t scope_index = INT64_MAX;
      if constexpr (requires_scope) {
        scope_index = ctx->scope_stack.back();
        if (ctx->current_scope_type() != utils::type_name<element_view>() && !ctx->is_scope<scope_type>())
          sys->raise_error(std::format("Stack index {} contains '{}' type, but function '{}' required '{}' type", scope_index, ctx->stack_types[scope_index], curfname, stn));
        if (ctx->current_scope_type() == utils::type_name<element_view>()) {
          if (!ctx->scope_type_upvalue.empty() && ctx->scope_type_upvalue != stn) sys->raise_error(std::format("Several functions with different scopes found? prev: '{}' cur: '{}'", ctx->scope_type_upvalue, stn));
          ctx->scope_type_upvalue = stn; // for context saved and context args
        }
      }

      std::vector<size_t> jumps;
      if constexpr (unlimited_args) {
        const size_t prev_index = ctx->unlimited_func_index;
        ctx->unlimited_func_index = ctx->function_names.size() - 1;

        // A skipped `?=` term is a zero among numbers. Other types have none: the term is left out.
        const auto leaves_invalid = [](const command_block& child) { return !std::is_fundamental_v<first_argument> && child.nullable(); };
        bool conditional_arithmetic_fold = false;
        // By the registered name: inside a callback curfname is the callback's ("value").
        if (func_args_names.empty() && (registered_name == "ADD" || registered_name == "MUL")) {
          const auto is_ignored_argument = [](const std::string_view name) {
            return name == "condition" || name == custom_description_constant || name == "value" || name == "weight";
          };
          size_t scan_offset = 1;
          while (scan_offset < args.size() && !conditional_arithmetic_fold) {
            const command_block child(args, scan_offset);
            scan_offset += child.size();
            conditional_arithmetic_fold = !is_ignored_argument(child.name()) && (!child.find("condition").empty() || leaves_invalid(child));
          }
        }

        if (conditional_arithmetic_fold) {
          constexpr auto arg_type_name = utils::type_name<first_argument>();
          constexpr bool arg_is_int64 = std::is_same_v<first_argument, script_int_t>;
          constexpr bool arg_is_double = std::is_same_v<first_argument, script_float_t>;
          const int64_t identity = registered_name == "MUL" ? INT64_C(1) : INT64_C(0);
          if constexpr (arg_is_int64) {
            sys->push_basic_function(ctx, scr, basicf::pushint, identity);
          } else {
            sys->push_basic_function(ctx, scr, basicf::pushvalue, pack_float(script_float_t(identity)));
            if constexpr (!arg_is_double) {
              if (sys->can_convert_implicitly(ctx->top(), arg_type_name)) {
                sys->setup_type_conversion(ctx, scr, ctx->top(), arg_type_name);
              } else {
                sys->raise_error(std::format("Function '{}' conditional fold identity cannot be converted from '{}' to '{}'", curfname, ctx->top(), arg_type_name));
              }
            }
          }

          size_t index = 0;
          size_t offset = 1;
          const auto is_ignored_argument = [](const std::string_view name) {
            return name == "condition" || name == custom_description_constant || name == "value" || name == "weight";
          };
          while (offset < args.size()) {
            const command_block child(args, offset);
            offset += child.size();
            if (is_ignored_argument(child.name())) continue;

            auto skip_child = e.make_label();
            bool skip_child_used = false;
            const auto child_cond = child.find("condition");
            // A term that opens a scope checks its condition inside it and leaves an invalid element
            // when it is false; any other term is guarded here.
            const bool delegated = !child_cond.empty() && sys->child_folds_own_condition(child);
            const condition_claim claim(delegated ? ctx->delegated_conditions : ctx->consumed_conditions, child_cond);
            if (!child_cond.empty() && !delegated) {
              sys->dispatch_node(ctx, scr, child_cond, "AND");
              if (!ctx->is<bool>()) sys->raise_error(std::format("Function '{}' argument condition '{}' must return bool, got '{}'", curfname, child_cond.name(), ctx->top()));
              e.jump_to(basicf::condjump, skip_child);
              skip_child_used = true;
            }

            const size_t next_size = sys->parse_arg<first_argument>(ctx, scr, child, index, std::string_view(), std::string_view(), std::string(), nullptr);
            if ((delegated || leaves_invalid(child)) && next_size != 0 && !ctx->is_ignore()) {
              scr->cmds.push_back(container::command(&jumpinvalid, INT64_C(0)));
              e.mark(skip_child, scr->cmds.size() - 1);
              skip_child_used = true;
            }
            if (next_size == 0) {
              if (skip_child_used) e.bind(skip_child);
              continue;
            }

            if (ctx->is_ignore()) {
              while (ctx->pop_while_ignore()) {}
              if (skip_child_used) e.bind(skip_child);
              continue;
            }

            // For an effect, push its name on top of the two fold operands so on_effect can read it.
            if constexpr (fn_is_set<eff>) sys->emit_command_name(ctx, scr, curfname);
            sys->emit_call_instruction<f, HT, vf>(ctx, scr, &userfunc<f, HT, vf, eff>, &userfunc_unsafe<f, HT, vf, eff>, scope_index, fn_is_set<eff>);
            sys->apply_call_stack_effect<ret_type>(ctx, fn_is_set<eff> ? 3 : 2);
            if (skip_child_used) e.bind(skip_child);
            ++index;
          }
        } else {
          // command_block b(args, 1) is first argument
          if (by_name) {
            for (const auto& name : func_args_names)
              if (args.find(name).empty()) sys->raise_error(std::format("Could not find argument '{}' for function '{}'", name, curfname));
          }
          size_t values = 0;
          sys->parse_args<first_argument>(ctx, scr, args, 1, 0, arg_names, [&](parse_ctx* ctx, container* scr, const size_t index, const command_block&) {
            values += 1;
            if (index == 0) return;

            // For an effect, push its name on top of the two fold operands so on_effect can read it.
            if constexpr (fn_is_set<eff>) sys->emit_command_name(ctx, scr, curfname);
            sys->emit_call_instruction<f, HT, vf>(ctx, scr, &userfunc<f, HT, vf, eff>, &userfunc_unsafe<f, HT, vf, eff>, scope_index, fn_is_set<eff>);
            sys->apply_call_stack_effect<ret_type>(ctx, fn_is_set<eff> ? 3 : 2);
          });

          // Named binary folds require two operands. Implicit blocks and combinators allow one.
          const auto combinator = find_basicf(registered_name);
          const bool is_combinator = combinator == basicf::ADD || combinator == basicf::MUL || combinator == basicf::AND ||
                                     combinator == basicf::OR || combinator == basicf::NAND || combinator == basicf::NOR;
          const bool written_call = args.name() == registered_name && !is_combinator;
          // A function with argument names is a plain two-argument call, not a fold.
          if (!func_args_names.empty() && values != func_args_names.size())
            sys->raise_error(std::format("Function '{}' takes {} arguments, got {}", curfname, func_args_names.size(), values));
          if (values == 0) sys->raise_error(std::format("'{}' produces no value", args.name()));
          if (written_call && values < 2) sys->raise_error(std::format("Function '{}' needs at least 2 arguments, got {}", curfname, values));
        }

        ctx->unlimited_func_index = prev_index;
      } else {
        size_t offset = 1;
        offset = sys->parse_args<first_argument_index, 0, F>(ctx, scr, args, offset, arg_names);
        const size_t stack_size_with_args = ctx->stack_types.size();
        // For an effect, push its name on top of the args so on_effect can read it as a stack value.
        if constexpr (fn_is_set<eff>) sys->emit_command_name(ctx, scr, curfname);
        sys->emit_call_instruction<f, HT, vf>(ctx, scr, &userfunc<f, HT, vf, eff>, &userfunc_unsafe<f, HT, vf, eff>, scope_index, fn_is_set<eff>);

        if constexpr (std::is_same_v<scope_type, internal::thisctxlist>) {
          if (ctx->list_index_upvalue == SIZE_MAX) sys->raise_error(std::format("Trying to use list function '{}' without list context on stack", curfname));
          const size_t id = ctx->list_index_upvalue;
          if (scr->lists[id].type.empty()) {
            scr->lists[id].type = ctx->top();
          } else {
            if (scr->lists[id].type != ctx->top()) sys->raise_error(std::format("Wrong type for list #{}^ expected '{}', got '{}'", id, scr->lists[id].type, ctx->top()));
          }
        }

        sys->apply_call_stack_effect<ret_type>(ctx, fn_is_set<eff> ? args_count + 1 : args_count);
        const size_t stack_size = stack_size_with_args - args_count; // size after consuming args, before the result push
        if constexpr (uftype == user_function_type::object) {
          // Compile remaining children in the returned scope.
          if (offset < args.size() && (offset == 1 || args_count == 0)) { // no args; a description may have moved the offset
            ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
            constexpr bool supports_nullable = !utils::is_void_v<ret_type> && !std::is_same_v<ret_type, ignore_value> && !is_typeless_v<ret_type>;
            const bool nullable = supports_nullable && args.nullable();
            const size_t guard_index = scr->cmds.size();
            const size_t with_scope = ctx->stack_types.size();
            if constexpr (supports_nullable) if (nullable) {
              constexpr function_t guard = &detail::nullable_scope_guard<ret_type, &is_valid<ret_type>>;
              scr->cmds.push_back(container::command(guard, INT64_C(0)));
              scr->note_call({ .fp = guard, .type = container::call_info::kind::guard });
            }
            sys->fold_block(ctx, scr, args, basicf::invalid);
            sys->scope_exit(ctx, scr, 1);
            if (nullable) {
              // A skipped call stands in for whatever the body leaves - nothing for an effect body.
              const bool body_has_value = ctx->stack_types.size() >= with_scope && !ctx->is_ignore();
              const int32_t mode = body_has_value ? nullable_guard_mode(type_is_any_type(ctx->expected_type) ? ctx->expected_type : ctx->top()) : nullable_guard_none;
              scr->cmds[guard_index].arg = pack2(static_cast<int32_t>(scr->cmds.size()), mode);
              sys->record_cmd_index(ctx, guard_index, 1);
            }
          } else if (offset < args.size() && ctx->ftype == function_type::lvalue) { // was args
            const auto remaining = command_block(args, offset);
            ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
            constexpr bool supports_nullable = !utils::is_void_v<ret_type> && !std::is_same_v<ret_type, ignore_value> && !is_typeless_v<ret_type>;
            const bool nullable = supports_nullable && args.nullable();
            const size_t guard_index = scr->cmds.size();
            const size_t with_scope = ctx->stack_types.size();
            if constexpr (supports_nullable) if (nullable) {
              constexpr function_t guard = &detail::nullable_scope_guard<ret_type, &is_valid<ret_type>>;
              scr->cmds.push_back(container::command(guard, INT64_C(0)));
              scr->note_call({ .fp = guard, .type = container::call_info::kind::guard });
            }
            sys->dispatch_node(ctx, scr, remaining);
            sys->scope_exit(ctx, scr, 1);
            if (nullable) {
              // A skipped call stands in for whatever the body leaves - nothing for an effect body.
              const bool body_has_value = ctx->stack_types.size() >= with_scope && !ctx->is_ignore();
              const int32_t mode = body_has_value ? nullable_guard_mode(type_is_any_type(ctx->expected_type) ? ctx->expected_type : ctx->top()) : nullable_guard_none;
              scr->cmds[guard_index].arg = pack2(static_cast<int32_t>(scr->cmds.size()), mode);
              sys->record_cmd_index(ctx, guard_index, 1);
            }

            offset += remaining.size();
            if (offset < args.size()) 
              e.warn(std::format("Found dead code in function '{}', this block '{}' would be ignored", curfname, command_block(args, offset).name()));
          }
        }

        if (stack_size == ctx->stack_types.size()) ctx->push<ignore_value>();
      }

      for (const auto i : jumps) { scr->cmds[i].arg = scr->cmds.size(); }
    } else std::invoke(init_f, e, args, func_args_names);

    return args.size();
  };

  using scope_type = std::remove_cvref_t<HT>;
  using ret_type = script_stack_el_t<utils::function_result_type<F>>;
  constexpr bool is_not_member_func = utils::is_void_v<utils::function_member_of<F>>;
  constexpr bool requires_scope = !utils::is_void_v<scope_type>;
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  constexpr size_t args_count = sig_args_count - size_t(requires_scope && is_not_member_func);
  constexpr auto parse_ftype = command_data::ftype::function_t;
  constexpr size_t first_argument_index = size_t(requires_scope && is_not_member_func);
  constexpr bool unlimited_args = args_count == 2 &&
    std::is_same_v<std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>, std::remove_cvref_t<utils::function_argument_type<F, first_argument_index + 1>>>&&
    std::is_same_v<std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>, std::remove_cvref_t<utils::function_result_type<F>>>;

  constexpr auto stn = scope_type_name<scope_type>();

  detail::record_signature_equality<F>();
  command_data mcd{
    name, stn, utils::type_name<ret_type>(), detail::make_argument_type_list<F, first_argument_index>(), utils::make_function_sig_string<F>(),
    15, unlimited_args && !has_argument_names ? INT32_MAX : int32_t(args_count), command_data::associativity::right, parse_ftype,
    std::move(func),
    utils::is_void_v<ret_type> ? container::description_node_kind::effect : container::description_node_kind::function
  };
  mcd.arguments = std::move(arguments);
  mcd.category = get_user_function_type<F>();
  mcd.call = special_form ? nullptr : &userfunc<f, HT, vf, eff>;
  mcd.special_form = special_form;

  register_function(std::move(mcd));
}

template <auto f, on_effect_t<decltype(f), scope_t<decltype(f)>> eff>
  requires(valid_function_type<decltype(f)>)
void system::register_function(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f) {
  using F = decltype(f);
  using scope_type = scope_t<F>;
  register_function<f, scope_type, eff, &is_valid<scope_type>>(std::move(name), std::move(func_args_names), std::move(init_f));
}

template <auto f, typename HT, is_valid_t<HT> vf>
  requires(valid_function_type<decltype(f)>&& valid_stack_type_v<HT>)
void system::register_operator(std::string name, const std::string_view& properties_as, custom_init_fn_t init_f) {
  const auto itr = mfuncs.find(std::string(properties_as));
  if (itr == mfuncs.end()) raise_error(std::format("Could not find function '{}'", properties_as));
  if (itr->second.empty()) raise_error(std::format("Could not find function '{}'", properties_as));

  operator_props ps;
  ps.priority = itr->second.front().priority;
  ps.assoc = itr->second.front().assoc;
  ps.mtype = static_cast<decltype(ps.mtype)>(itr->second.front().arg_count);

  register_operator<f, HT, vf>(std::move(name), ps, std::move(init_f));
}

template <auto f>
  requires(valid_function_type<decltype(f)>)
void system::register_operator(std::string name, const std::string_view& properties_as, custom_init_fn_t init_f) {
  using F = decltype(f);
  using scope_type = scope_t<F>;
  register_operator<f, scope_type, &is_valid<scope_type>>(std::move(name), properties_as, std::move(init_f));
}

template <auto f, typename HT, is_valid_t<HT> vf>
  requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
void system::register_operator(std::string name, const operator_props& ps, custom_init_fn_t init_f) {
  using F = decltype(f);
  using scope_type = std::remove_cvref_t<HT>;
  using ret_type = final_stack_el_t<utils::function_result_type<F>>;
  constexpr bool is_not_member_func = utils::is_void_v<utils::function_member_of<F>>;
  constexpr auto uftype = get_user_function_type<F>();
  constexpr bool requires_scope = !utils::is_void_v<scope_type>;
  constexpr size_t first_argument_index = size_t(requires_scope && is_not_member_func);
  using first_argument = final_stack_el_t<utils::function_argument_type<F, first_argument_index>>;
  constexpr size_t sig_args_count = utils::function_arguments_count<F>;
  constexpr size_t args_count = sig_args_count - size_t(requires_scope && is_not_member_func);
  constexpr auto parse_ftype = command_data::ftype::operator_t;
  constexpr bool unlimited_args = args_count == 2 &&
    std::is_same_v<std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>, std::remove_cvref_t<utils::function_argument_type<F, first_argument_index + 1>>>&&
    std::is_same_v<std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>, std::remove_cvref_t<utils::function_result_type<F>>>;

  constexpr auto stn = scope_type_name<scope_type>();

  static_assert(args_count == 1 || args_count == 2, "Operators must have only 1 or 2 arguments");
  static_assert(!utils::is_void_v<ret_type> && !std::is_same_v<ret_type, ignore_value>, "Operators must have a proper return value");

  detail::record_signature_equality<F>();
  const bool special_form = static_cast<bool>(init_f);
  command_data mcd{
    name, stn, utils::type_name<ret_type>(), detail::make_argument_type_list<F, first_argument_index>(), utils::make_function_sig_string<F>(), ps.priority, static_cast<int32_t>(ps.mtype), ps.assoc, parse_ftype,
    [init_f = std::move(init_f)](emitter& e, const command_block& args) -> size_t {
      [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
      constexpr auto stn = scope_type_name<scope_type>();
      const auto curfname = ctx->function_names.back();

      const bool expected_void = type_is_void(ctx->expected_type);
      if (expected_void) sys->raise_error(std::format("Operator '{}' called in effect context", curfname));

      if (!init_f) {
        int64_t scope_index = INT64_MAX;
        if constexpr (requires_scope) {
          scope_index = ctx->scope_stack.back();
          if (!ctx->is_scope<scope_type>()) sys->raise_error(std::format("Stack index {} contains '{}' type, but function '{}' required '{}' type", scope_index, ctx->current_scope_type(), curfname, stn));
        }

        if constexpr (!unlimited_args) {
          if (args.args_count() > args_count) sys->raise_error(std::format("Too many arguments for function '{}'", args.name()));
        }

        std::vector<size_t> jumps;
        if constexpr (unlimited_args) {
          size_t operands = 0;
          sys->parse_args<first_argument>(ctx, scr, args, 1, 0, {}, [&](parse_ctx* ctx, container* scr, const size_t index, const command_block&) {
            operands += 1;
            if (index == 0) return;

            sys->emit_call_instruction<f, HT, vf>(ctx, scr, &mathfunc<f, HT, vf>, &mathfunc_unsafe<f, HT, vf>, scope_index);
            sys->apply_call_stack_effect<ret_type>(ctx, 2);
          });
          // Unlike a block such as `ADD = { 1, effect }`, every operand of an operator is a value.
          if (operands != args.args_count()) sys->raise_error(std::format("An operand of '{}' produces no value", curfname));
        } else {
          size_t offset = 1;
          offset = sys->parse_args<first_argument_index, 0, F>(ctx, scr, args, offset, {});
          sys->emit_call_instruction<f, HT, vf>(ctx, scr, &mathfunc<f, HT, vf>, &mathfunc_unsafe<f, HT, vf>, scope_index);
          sys->apply_call_stack_effect<ret_type>(ctx, args_count);
          if constexpr (uftype == user_function_type::object) {
            // Scope-returning operators follow the same nested-block rules as functions.
            if (offset < args.size() && (offset == 1 || args_count == 0)) { // no args; a description may have moved the offset
              ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
              sys->fold_block(ctx, scr, args, basicf::invalid);
              sys->scope_exit(ctx, scr, 1);
            } else if (offset < args.size() && ctx->ftype == function_type::lvalue) { // was args
              const auto remaining = command_block(args, offset);
              ctx->scope_stack.push_back(ctx->stack_types.size() - 1);
              sys->dispatch_node(ctx, scr, remaining);
              sys->scope_exit(ctx, scr, 1);

              offset += remaining.size();
              if (offset < args.size()) 
                e.warn(std::format("Found dead code in function '{}', this block '{}' would be ignored", curfname, command_block(args, offset).name()));
            }
          }
        }

        for (const auto i : jumps) { scr->cmds[i].arg = scr->cmds.size(); }
      } else std::invoke(init_f, e, args, std::vector<std::string>{});

      return args.size();
    },
    container::description_node_kind::operator_t
  };
  mcd.arguments = detail::make_argument_info<F, first_argument_index>({});
  mcd.category = uftype;
  mcd.call = special_form ? nullptr : &mathfunc<f, HT, vf>;
  mcd.special_form = special_form;

  register_function(std::move(mcd));
}

template <auto f>
  requires(valid_function_type<decltype(f)>)
void system::register_operator(std::string name, const operator_props& properties, custom_init_fn_t init_f) {
  using F = decltype(f);
  using scope_type = scope_t<F>;
  register_operator<f, scope_type, &is_valid<scope_type>>(std::move(name), properties, std::move(init_f));
}


// Both call forms of `f` (function and operator thunks), in both safety modes.
template <auto f, typename HT, is_valid_t<HT> vf, typename Register>
void system::register_with_batch_fold(Register register_scalar) {
  using F = decltype(f);
  static_assert(detail::column_signature_v<F, HT>,
                "A batch function takes at most 6 number, integer or bool operands (besides its scope) and returns one of them");
  const auto* const fold = detail::column_fold_of<f, HT, vf>();
  constexpr auto eff = on_effect_t<F, HT>(nullptr);
  const auto previous = batch_folds.size();
  try {
    for (const function_t fp : {&userfunc<f, HT, vf, eff>, &userfunc_unsafe<f, HT, vf, eff>,
                                &mathfunc<f, HT, vf>, &mathfunc_unsafe<f, HT, vf>}) {
      const auto it = std::find_if(batch_folds.begin(), batch_folds.end(), [fp](const auto& b) { return b.scalar == fp; });
      if (it == batch_folds.end()) batch_folds.push_back({fp, fold});
    }
    register_scalar();
  } catch (...) {
    batch_folds.resize(previous);
    throw;
  }
}

template <auto f>
  requires(valid_function_type<decltype(f)>)
void system::register_batch_function(std::string name, std::vector<std::string> func_args_names) {
  using scope_type = scope_t<decltype(f)>;
  register_batch_function<f, scope_type>(std::move(name), std::move(func_args_names));
}

template <auto f, typename HT, is_valid_t<HT> vf>
  requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
void system::register_batch_function(std::string name, std::vector<std::string> func_args_names) {
  register_with_batch_fold<f, HT, vf>([&] {
    register_function<f, HT, on_effect_t<decltype(f), HT>(nullptr), vf>(std::move(name), std::move(func_args_names));
  });
}

template <auto f>
  requires(valid_function_type<decltype(f)>)
void system::register_batch_operator(std::string name, const std::string_view& properties_as) {
  using scope_type = scope_t<decltype(f)>;
  register_with_batch_fold<f, scope_type, &is_valid<scope_type>>([&] {
    register_operator<f, scope_type, &is_valid<scope_type>>(std::move(name), properties_as);
  });
}

template <auto f>
  requires(valid_function_type<decltype(f)>)
void system::register_batch_operator(std::string name, const operator_props& properties) {
  using scope_type = scope_t<decltype(f)>;
  register_with_batch_fold<f, scope_type, &is_valid<scope_type>>([&] {
    register_operator<f, scope_type, &is_valid<scope_type>>(std::move(name), properties);
  });
}

template<auto f, typename HT, is_valid_t<HT> vf>
  requires(utils::is_function_v<decltype(f)> && valid_stack_type_v<HT>)
void system::register_function_iter(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f) {
  using F = decltype(f);
  using scope_type = std::remove_cvref_t<HT>;
  constexpr auto parse_ftype = command_data::ftype::function_t;
  using ret_type = final_stack_el_t<utils::function_result_type<F>>;
  constexpr size_t first_argument_index = size_t(!utils::is_void_v<scope_type> && is_not_member_function<F>);

  constexpr auto stn = scope_type_name<scope_type>();

  detail::record_signature_equality<F>();
  auto arguments = detail::make_argument_info<F, first_argument_index>(func_args_names);
  const bool special_form = static_cast<bool>(init_f);
  command_data cd{
    name, stn, utils::type_name<ret_type>(), detail::make_argument_type_list<F, first_argument_index>(), utils::make_function_sig_string<F>(), 15, 50, command_data::associativity::right, parse_ftype,
    [func_args_names = std::move(func_args_names), init_f = std::move(init_f)]
      (emitter& e, const command_block& args)
    {
      [[maybe_unused]] const auto sys = e.sys; [[maybe_unused]] const auto ctx = e.ctx; [[maybe_unused]] const auto scr = e.scr;
      constexpr bool is_not_member_func = is_not_member_function<F>;
      using scope_type = HT;
      constexpr bool requires_scope = !utils::is_void_v<scope_type>;
      constexpr size_t first_argument_index = size_t(requires_scope && is_not_member_func);
      using first_argument = std::remove_cvref_t<utils::function_argument_type<F, first_argument_index>>;
      constexpr auto uftype = get_user_function_type<F, utils::function_result_type<F>, true>();
      constexpr size_t sig_args_count = utils::function_arguments_count<F>;
      constexpr size_t args_count = sig_args_count - size_t(requires_scope && is_not_member_func);
      const auto curfname = ctx->function_names.back();
      using ret_type = final_stack_el_t<utils::function_result_type<F>>;
      constexpr auto stn = scope_type_name<scope_type>();

      if constexpr (!is_valid_argument_function_v<first_argument>) sys->raise_error(std::format("At least one argument must be a function in iterator function '{}'", curfname));

      int64_t scope_index = INT64_MAX;
      if (!init_f) {
        if constexpr (requires_scope) {
          scope_index = ctx->scope_stack.back();
          if (!ctx->is_scope<scope_type>()) sys->raise_error(std::format("Stack index {} contains '{}' type, but function '{}' required '{}' type", scope_index, ctx->current_scope_type(), curfname, stn));
        }
      }

      const bool expected_void = type_is_void(ctx->expected_type);
      if (expected_void && uftype != user_function_type::iterator_effect) sys->raise_error(std::format("Effect iterator is outside of effect scriptblock?"));

      if (init_f) {
        std::invoke(init_f, e, args, func_args_names);
      } else {
        // Every child must name a callback, once.
        {
          std::vector<std::string_view> seen;
          for (const auto& child : args.children()) {
            const auto n = child.name();
            if (n == "condition") continue;   // the iterator's own guard, consumed by the enclosing block
            if (std::find(func_args_names.begin(), func_args_names.end(), n) == func_args_names.end()) {
              std::string known;
              for (const auto& a : func_args_names) known += (known.empty() ? "'" : ", '") + a + "'";
              sys->raise_error(std::format("Iterator '{}' has no callback '{}' (expected {})", curfname, n, known));
            }
            if (std::find(seen.begin(), seen.end(), n) != seen.end())
              sys->raise_error(std::format("Iterator '{}' callback '{}' is given more than once", curfname, n));
            seen.push_back(n);
          }
        }

        constexpr function_t fs[] = { &useriter_unsafe<f, HT, vf>, &useriter<f, HT, vf> };
        const auto iterate = fs[size_t(sys->safety())];
        scr->cmds.emplace_back(container::command(iterate, scope_index));
        scr->note_call({
          .fp = iterate,
          .type = container::call_info::kind::iterator,
          .operands = uint8_t(args_count),
          .pushes = !utils::is_void_v<ret_type> && !std::is_same_v<ret_type, ignore_value>,
          .scoped = requires_scope,
          .check = &detail::check_scope<HT, vf>
        });

        // Store each callback end as immediate data skipped by useriter.
        std::vector<size_t> jumps;
        utils::static_for<args_count>([&](auto) {
          const size_t jump_index = sys->push_basic_function(ctx, scr, basicf::jump, 0);
          jumps.push_back(jump_index);
        });
        if constexpr (args_count > 0) sys->record_data_slots(ctx, jumps.front(), args_count);

        utils::static_for<args_count>([&](auto index) {
          constexpr size_t cur_index = first_argument_index + index;
          using fn_t = std::remove_cvref_t<utils::function_argument_type<F, cur_index>>;
          if constexpr (!is_valid_argument_function_v<fn_t>)
            sys->raise_error(std::format("All arguments for iterator '{}' expected to be a function argument", curfname));
          using value_type = std::remove_cvref_t<utils::function_result_type<fn_t>>;
          using input_type = std::remove_cvref_t<utils::function_argument_type<fn_t, 0>>;

          if (index >= func_args_names.size()) sys->raise_error(std::format("Not enought arg names for function '{}'", curfname));
          const auto& name = func_args_names[index];

          const auto child = args.find(name);
          // child.empty() means nullptr to std function
          if (child.empty()) { return; }
          if constexpr (!utils::is_void_v<value_type>) {
            // A callback that returns a value has to return one for every element; a condition belongs on
            // a nested block (`value = { { condition = X, ... }, ... }`) and skips only that part.
            if (!child.find("condition").empty()) {
              const bool has_filter = name != "filter" && std::find(func_args_names.begin(), func_args_names.end(), "filter") != func_args_names.end();
              sys->raise_error(std::format("Callback '{}' of '{}' returns a value and cannot have its own 'condition'; {}", name, curfname,
                has_filter ? "use 'filter' to skip elements, or move the condition into a nested block" : "move the condition into a nested block"));
            }
          }

          ctx->push<input_type>();
          ctx->scope_stack.push_back(ctx->stack_types.size()-1);
          sys->parse_arg<value_type>(ctx, scr, child, index, std::string_view(), std::string_view(), name);
          sys->scope_exit(ctx, scr, 1);

          if constexpr (!utils::is_void_v<value_type>) {
            // Check the callback result against its script stack type.
            constexpr auto value_type_name = utils::type_name<final_stack_el_t<value_type>>();
            if (ctx->top() != value_type_name) throw std::runtime_error(std::format("Function's '{}' child '{}' returns type '{}', but '{}' was expected", curfname, child.name(), ctx->top(), value_type_name));
          }

          ctx->pop();

          scr->cmds[jumps[index]].arg = scr->cmds.size();
          sys->record_cmd_index(ctx, jumps[index], 0, SIZE_MAX, true);
        });

        if constexpr (!utils::is_void_v<ret_type>) ctx->push<ret_type>();
      }

      return args.size();
    },
    container::description_node_kind::iterator
  };
  cd.arguments = std::move(arguments);
  cd.category = get_user_function_type<F, utils::function_result_type<F>, true>();
  cd.special_form = special_form;

  register_function(std::move(cd));
}

template <auto f>
  requires(utils::is_function_v<decltype(f)>)
void system::register_function_iter(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f) {
  using F = decltype(f);
  using first_argument = std::remove_cvref_t<utils::function_argument_type<F, 0>>;
  using scope_type = std::conditional_t<
    is_not_member_function<F> && is_valid_argument_function_v<first_argument>,
    utils::void_t,
    scope_t<F>
  >;
  register_function_iter<f, scope_type, &is_valid<scope_type>>(std::move(name), std::move(func_args_names), std::move(init_f));
}

template <typename T>
  requires (std::is_enum_v<T>)
void system::register_enum(const std::span<std::tuple<std::string, T>>& values) {
  using enum_t = std::remove_cvref_t<T>;
  std::unordered_map<std::string, enum_t> table;
  for (const auto& [name, val] : values) {
    table.emplace(name, val);
  }
  register_enum<enum_t>([table = std::move(table)](const std::string_view name) -> std::optional<enum_t> {
    const auto itr = table.find(std::string(name));
    if (itr == table.end()) return std::nullopt;
    return itr->second;
  });
}

template <typename T>
  requires (std::is_enum_v<T>)
void system::register_enum(const std::span<std::tuple<std::string_view, T>>& values) {
  using enum_t = std::remove_cvref_t<T>;
  std::unordered_map<std::string, enum_t> table;
  for (const auto& [name, val] : values) {
    table.emplace(std::string(name), val);
  }
  register_enum<enum_t>([table = std::move(table)](const std::string_view name) -> std::optional<enum_t> {
    const auto itr = table.find(std::string(name));
    if (itr == table.end()) return std::nullopt;
    return itr->second;
  });
}

template <typename T, typename F>
  requires (std::is_enum_v<T> && std::is_invocable_r_v<std::optional<T>, F, std::string_view>)
void system::register_enum(F fn) {
  using enum_t = std::remove_cvref_t<T>;
  const auto enum_name = std::string(utils::type_name<enum_t>());
  if (enums.contains(enum_name)) raise_error(std::format("Enum '{}' is already registered", enum_name));

  enums.emplace(enum_name, [fn = std::move(fn)](const std::string_view name) -> std::optional<int64_t> {
    const auto val = std::invoke(fn, name);
    if (!val.has_value()) return std::nullopt;
    using underlying_t = std::underlying_type_t<enum_t>;
    const auto underlying = static_cast<underlying_t>(*val);
    if constexpr (sizeof(script_int_t) < sizeof(int64_t)) {
      using wide_t = std::conditional_t<std::is_signed_v<underlying_t>, int64_t, uint64_t>;
      if (!std::in_range<script_int_t>(static_cast<wide_t>(underlying)))
        throw std::runtime_error(std::format("Enum literal '{}' is out of range for int{}", name, sizeof(script_int_t) * 8));
    }
    return static_cast<int64_t>(underlying);
  });
}

template <typename RETURN_T, typename ROOT_T>
void system::parse_context::init(const system& sys, container& c) {
  using ret_type = script_stack_el_t<RETURN_T>;
  using root_type_t = final_stack_el_t<ROOT_T>;

       if constexpr (utils::is_void_v<ret_type>)                 root_block_name = "__effect_block";
  else if constexpr (std::is_same_v<bool, ret_type>)             root_block_name = "AND";
  else if constexpr (std::is_fundamental_v<ret_type> || is_script_arithmetic_type_v<ret_type>) root_block_name = "ADD";
  else if constexpr (std::is_same_v<std::string_view, ret_type>) root_block_name = "__string_block";
  else                                                           root_block_name = "__object_block";

  return_type = scope_type_name<ret_type>();
  if (const auto block_name = sys.arithmetic_block_for(return_type); !block_name.empty()) root_block_name = block_name;
  expected_type = return_type;
  c.return_type = return_type;
  root_type = utils::is_void_v<root_type_t> ? std::string_view() : scope_type_name<root_type_t>();
  unlimited_func_index = 0;
  nest_level = 0;
  // Reset peaks and retain caller-provided limits.
  max_stack_depth = 0;
  max_child_saved = 0;
  max_child_lists = 0;
  max_child_args = 0;
  conversion_cost = 0;
  ftype = function_type::lvalue;
  prng_s = prng::xoshiro256starstar::init(sys.get_seed());
  c.prng_state = gen_value();
  whole_compile = &system::compile_whole<RETURN_T, ROOT_T>;
  initialized = true;
  for (const auto& decl : declared_saved) {
    if (c.find_saved(decl.name) == SIZE_MAX) c.saved.push_back({sys.store_string(&c, decl.name), decl.type});
  }

  if constexpr (!utils::is_void_v<root_type_t>) {
    if (c.args.empty()) {
      c.args.push_back({ { static_cast<size_t>(basicf::root), SIZE_MAX }, root_type });
      sys.push_basic_function(this, &c, basicf::pushroot, 0);
      scope_stack.push_back(stack_types.size()-1);
    }
  }
}

template <typename RETURN_T, typename ROOT_T>
std::tuple<tavl::event, tavl::error> system::parse(std::string_view name, tavl::parser& p, parse_context& ctx, container& c) const {
  if (!ctx.initialized) ctx.init<RETURN_T, ROOT_T>(*this, c);
  return parse(name, p, ctx, c);
}

template <typename RETURN_T, typename ROOT_T>
container system::parse(std::string_view name, std::string_view text) const {
  container scr;
  parse_context ctx;
  try {
    compile_text<RETURN_T, ROOT_T>(name, text, ctx, scr);
  } catch (const std::exception& ex) {
    // Report terminal parse errors after overload trials have completed.
    error(ex.what());
    throw;
  }

  for (const auto& msg : ctx.warnings) raise_warning(msg);

  return scr;
}

template <typename RETURN_T, typename ROOT_T>
void system::compile_whole(const system& sys, std::string_view name, std::string_view text,
                           const parse_context& settings, container& out, std::vector<std::string>& warnings) {
  parse_context ctx;
  ctx.max_stack_limit = settings.max_stack_limit;
  ctx.max_saved_limit = settings.max_saved_limit;
  ctx.fixed_script_state = settings.fixed_script_state;
  ctx.declared_saved = settings.declared_saved;
  container scr;
  sys.compile_text<RETURN_T, ROOT_T>(name, text, ctx, scr);
  warnings = std::move(ctx.warnings);
  out = std::move(scr);
}

template <typename RETURN_T, typename ROOT_T>
void system::compile_text(std::string_view name, std::string_view text, parse_context& ctx, container& scr) const {
  using ret_type = script_stack_el_t<RETURN_T>;
  using root_type = final_stack_el_t<ROOT_T>;
  ctx.init<RETURN_T, ROOT_T>(*this, scr);
  scr.name = store_string(&scr, name);
  ctx.seed_script(*this, scr);
  // Keep source local and intern token text separately into the container.
  const auto script_block = std::string_view(text);

  // Normalize the precedence-aware AST before semantic dispatch.
  tavl::parser tp;
  configure_parser(tp);
  const auto tree = make_script_ast(tp, script_block);
  ctx.rpn_ctx.normalize(tree, script_block);
  auto output = ctx.rpn_ctx.output;
  output.emplace(output.begin(), rpn_conversion_ctx::block{ ctx.rpn_ctx.store_token(ctx.root_block_name), output.size()+1 });

  reserve_from_hint(&scr, output.size(), ctx.rpn_ctx.token_storage.bytes);

  set_function_type sft(&ctx, function_type::lvalue);

  auto script_cmds = command_block(std::span<rpn_conversion_ctx::block>(output), &ctx.rpn_ctx.token_storage);
  ctx.resolved_calls.clear();
  ctx.blocks_begin = output.data();
  ctx.blocks_end = output.data() + output.size();

  {
    set_expected_type set(&ctx, scope_type_name<ret_type>());
    dispatch_node(&ctx, &scr, script_cmds);
  }
  if (const auto cd = static_string_arg(script_cmds.find(custom_description_constant), custom_description_constant); !cd.empty() && !scr.block_descs.empty()) {
    scr.block_descs.back().custom_description = store_string(&scr, cd);
  }
  ctx.rpn_ctx.clear();

  while (ctx.pop_while_ignore()) {}

  if constexpr (!utils::is_void_v<root_type>) {
    if (ctx.scope_stack.size() != 1) raise_error(std::format("There is not closed scope of type '{}' on stack", ctx.stack_types[ctx.scope_stack.back()]));
    scope_exit(&ctx, &scr, 1);
  }

  if constexpr (!utils::is_void_v<ret_type>) {
    if (!ctx.stack_types.empty() && ctx.stack_types.back() != ctx.return_type && can_convert_implicitly(ctx.stack_types.back(), ctx.return_type)) {
      setup_type_conversion(&ctx, &scr, ctx.stack_types.back(), ctx.return_type);
    }
    if (ctx.stack_types.empty()) raise_error(std::format("Script produces no value, expected '{}'", scope_type_name<ret_type>()));
    if (!ctx.is<ret_type>()) raise_error(std::format("Invalid return type '{}' expected '{}', stack size {}", ctx.top(), scope_type_name<ret_type>(), ctx.stack_types.size()));
    push_basic_function(&ctx, &scr, basicf::pushreturn, 0);
  }

  if (ctx.stack_types.size() != 0) raise_error(std::format("Script is not properly ended, {} values on stack", ctx.stack_types.size()));

  finalize_resource_usage(ctx, scr);
  optimize_commands(ctx, scr);
  scr.prepare_batch_regions(batch_folds);

  scr.build_description_index();
  compact_source_storage(&scr);
}

template <typename T>
bool system::parse_context::is_scope() const {
  using basic_T = final_stack_el_t<T>;
  return current_scope_type() == scope_type_name<basic_T>();
}

template <typename T>
bool system::parse_context::is() const {
  using basic_T = final_stack_el_t<T>;
  return top() == scope_type_name<basic_T>();
}

template <typename T>
void system::parse_context::push() {
  using basic_T = final_stack_el_t<T>;
  constexpr auto stn = scope_type_name<basic_T>();
  push(stn);
}

template <typename F, typename RT, bool is_iterator_func>
constexpr system::user_function_type system::get_user_function_type() {
  using ret_type = script_stack_el_t<std::conditional_t<is_iterator_func, RT, utils::function_result_type<F>>>;
  user_function_type t = user_function_type::effect;
  if constexpr (is_iterator_func) {
    if constexpr (utils::is_void_v<ret_type>) t = user_function_type::iterator_effect;
    else if constexpr (std::is_same_v<bool, ret_type>) t = user_function_type::iterator_condition;
    else if constexpr (std::is_fundamental_v<ret_type> || is_script_arithmetic_type_v<ret_type>) t = user_function_type::iterator_arithmetic;
    else static_assert(utils::is_void_v<ret_type>, "Iterator return type must be void, bool, or a script arithmetic type");
  } else {
    if constexpr (utils::is_void_v<ret_type>) t = user_function_type::effect;
    else if constexpr (std::is_same_v<bool, ret_type>) t = user_function_type::condition;
    else if constexpr (std::is_fundamental_v<ret_type> || is_script_arithmetic_type_v<ret_type>) t = user_function_type::arithmetic;
    else if constexpr (std::is_same_v<std::string_view, ret_type>) t = user_function_type::string;
    else t = user_function_type::object;
  }
  return t;
}

constexpr std::string_view system::get_user_function_type_name(const user_function_type t) {
  switch (t) {
    case user_function_type::effect: return "effect";
    case user_function_type::condition: return "condition";
    case user_function_type::arithmetic: return "arithmetic";
    case user_function_type::string: return "string";
    case user_function_type::object: return "scope";
    case user_function_type::iterator_effect: return "iterator_effect";
    case user_function_type::iterator_condition: return "iterator_condition";
    case user_function_type::iterator_arithmetic: return "iterator_arithmetic";
  }
  return std::string_view();
}

}
