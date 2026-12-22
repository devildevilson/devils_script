#pragma once

#include <cstddef>
#include <cstdint>

#include "devils_script/basic_functions.h"
#include "devils_script/common.h"

// Instructions of the builtins that describe() recognizes by their handler, and the operand counts of
// the basic opcodes. Not installed.

namespace devils_script {
namespace internal {
// `execute` compiles to: arguments, [list_frame_enter, swap_bound_list...], execute_script and its two
// data slots, writebacks, [swap_bound_list..., list_frame_exit].
int64_t list_frame_enter(int64_t, context*, const script_container*);
int64_t list_frame_exit(int64_t, context*, const script_container*);
int64_t swap_bound_list(int64_t, context*, const script_container*);
int64_t execute_script(int64_t, context*, const script_container*);
int64_t writeback_arg_to_saved(int64_t, context*, const script_container*);
int64_t writeback_arg_to_arg(int64_t, context*, const script_container*);
int64_t check_native_list_type(int64_t, context*, const script_container*);
}

namespace detail {
struct stack_effect { uint8_t pops; bool pushes; };
stack_effect basic_stack_effect(basicf id) noexcept;

// Called instead of the plain loop while ctx->describer is set.
void describe_callback(const container_view& view, context* ctx);
void describe_execute(const script_container& callee, context* ctx);
}
}
