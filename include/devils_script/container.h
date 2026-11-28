#pragma once

#include <cstdint>
#include <cstddef>
#include <bitset>
#include <string_view>
#include <string>
#include <vector>
#include <array>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include "devils_script/common.h"

#ifndef DEVILS_SCRIPT_BATCH_SIZE
#define DEVILS_SCRIPT_BATCH_SIZE 64
#endif

// Compiled script representation and inspection helpers.
//
// A `container` owns bytecode-like commands, source-backed strings, argument/saved/list
// metadata, and a parallel description tree. `process()` executes the commands against a
// mutable `context`; `describe()` walks the description tree and partially evaluates nodes
// where the current context makes that possible.
//
// The command and description arrays are intentionally kept in lockstep for executable
// instructions. Higher-level block descriptions reference command ranges instead of owning
// commands themselves, which lets tooling reconstruct the script structure without changing
// the compact execution layout.

namespace devils_script {

enum class batch_order {
  ordered,     // Complete each context in input order, including any effects on shared data.
  independent, // Group contexts by their next instruction. Their observable state must be independent.
};

struct container;

namespace detail {
static_assert(DEVILS_SCRIPT_BATCH_SIZE > 0);
inline constexpr size_t packet_width = DEVILS_SCRIPT_BATCH_SIZE;
using packet_mask = std::bitset<packet_width>;
struct packet_result;
struct packet_block_plan;
using packet_kernel = packet_result (*)(const script_container&, size_t, std::span<context* const>, const packet_mask&);
}

// Legacy tree view used by older description callers. Prefer `container::describe`.
struct node_view {
  using fn_t = std::function<bool(const std::string_view &, const std::string_view &, const size_t, const any_stack &, const any_stack&)>;
  
  std::vector<std::tuple<any_stack, any_stack>> table;
  std::vector<size_t> stack;

  bool traverse(const container* scr, const size_t offset, const size_t nest_level, const fn_t& fn);
  bool traverse(const container* scr, const fn_t &fn);
};

struct script_container {
  struct string_ref { size_t start, count; };

  // Source location per command, retained by strip_description for runtime errors.
  struct src_loc { uint32_t line, column; };

  struct command {
    function_t fp; 
    int64_t arg; 

    command() noexcept;
    explicit command(function_t fp, bool arg) noexcept; 
    explicit command(function_t fp, double arg) noexcept;
    explicit command(function_t fp, int64_t arg) noexcept;
  };

  struct argument_data {
    string_ref name;
    std::string_view type;
  };

  enum class list_pipeline_kind {
    add_to,
    clear,
    filter,
    map,
    count,
    empty,
    any,
    all,
    none,
    count_if,
    sum,
    min,
    max,
    average,
    first,
    last
  };

  uint64_t prng_state;

  std::vector<command> cmds;
  std::vector<src_loc> locs;
  std::vector<argument_data> args;
  std::vector<argument_data> saved;
  std::vector<argument_data> lists;
  // Indexed type names have static storage because runtime tags can outlive the container.
  std::vector<std::string_view> types;
  // Conversion names keyed by handler for disassembly. Type names have static storage.
  struct conversion_info { function_t fp; std::string_view from, to; };
  std::vector<conversion_info> conversions;
  void note_conversion(const function_t fp, const std::string_view from, const std::string_view to);
  const conversion_info* find_conversion(const function_t fp) const noexcept;
  std::string string_pool;
  string_ref name{};
  // Declared result type used to check `execute` calls.
  std::string_view return_type;

  // Parse-time upper bounds for operand and saved stacks, including nested `execute` frames.
  size_t max_stack = 0;
  size_t max_saved = 0;
  // `create_lists` reserves this bound to keep list references stable during nested `execute`.
  size_t max_lists = 0;
  // Upper bound for argument slots, including nested `execute` frames.
  size_t max_args = 0;

  script_container() noexcept;
  void process(context* ctx) const;
  static constexpr size_t max_independent_batch_size = detail::packet_width;
  // Independent batches require distinct root contexts and are bounded by max_independent_batch_size.
  // On error, earlier rows complete. Discard the failed row and later rows in independent mode.
  void process_batch(std::span<context* const> contexts, batch_order order = batch_order::ordered) const;
  // Reports whether this instruction has a prepared column handler for a multi-lane group.
  bool has_packet_kernel(size_t index) const noexcept;
  // Reports whether a straight-line column region can start at this instruction.
  bool has_packet_block(size_t index) const noexcept;
  void shrink_to_fit();
  std::string_view get_string(const size_t start, const size_t count) const;
  std::string_view get_string(const string_ref& str) const;
  std::string_view get_name() const;
  // Current command location, or {0,0} if out of range.
  src_loc loc_at(const context* ctx) const;
  // Throws std::runtime_error with the script name and current source location.
  [[noreturn]] void error_at(const context* ctx, const std::string_view& msg) const;
  size_t find_arg(const std::string_view &name) const;
  std::string_view get_arg_name(const size_t index) const;
  size_t find_saved(const std::string_view& name) const;
  std::string_view get_saved_name(const size_t index) const;
  size_t find_list(const std::string_view &name) const;
  std::string_view get_list_name(const size_t index) const;

private:
  friend class system;
  struct packet_instruction { size_t index; function_t scalar; detail::packet_kernel kernel; };
  std::vector<packet_instruction> packet_instructions;
  std::shared_ptr<const detail::packet_block_plan> packet_blocks;
  void prepare_packet_kernels();
  detail::packet_kernel packet_kernel_at(size_t index) const noexcept;
};

struct container : public script_container {
  using local_stack_element = std::tuple<std::string_view, stack_element>;
  using description_output_t = std::function<void(const container*, const size_t, const local_stack_element&, const std::span<local_stack_element>&)>;
  using command = script_container::command;
  using argument_data = script_container::argument_data;
  using list_pipeline_kind = script_container::list_pipeline_kind;

  enum class description_node_kind {
    unknown,
    literal,
    function,
    effect,
    operator_t,
    iterator,
    block,
    argument,
    scope,
    control_flow,
    conversion,
    instruction
  };

  // Prefix-order node referencing its bytecode range.
  struct block_description {
    script_container::string_ref name;
    script_container::string_ref custom_description;
    size_t size;
    size_t args_count;
    size_t cmd_index;
    size_t cmd_start;
    size_t cmd_end;
    int64_t scope_index;
    bool placeholder;
    bool effect;   // node is a void function/iterator: skip evaluation during describe()
    description_node_kind kind;
  };

  enum class description_value_state {
    unavailable,
    value,
    placeholder
  };

  struct description_entry {
    size_t node;
    std::string_view name;
    std::string_view custom_description;
    size_t nest_level;
    description_node_kind kind;
    description_value_state state;
    any_stack value;
    any_stack scope;
    std::string error;
  };

  using description_callback_t = std::function<void(const description_entry&)>;

  // Producing description node per command, or SIZE_MAX if it has none.
  std::vector<size_t> cmd_node;
  std::vector<block_description> block_descs;
  std::vector<size_t> description_cmd_index_offsets;
  std::vector<size_t> description_cmd_index_nodes;

  container() noexcept;
  script_container strip_description() const&;
  script_container strip_description() &&;
  void shrink_to_fit();
  void make_table(context* ctx, std::vector<std::tuple<any_stack, any_stack>> &table) const;
  void make_table(context* ctx, node_view& viewer) const;
  void build_description_index();
  void describe(context* ctx, const description_callback_t& fn) const;
  // Names a basic handler or uses its producing node for a user function.
  std::string_view get_command_name(const size_t index) const;
};

void shrink_to_fit(std::span<script_container> scripts);
void shrink_to_fit(std::span<container> scripts);

// Executable view over a command range; used to pass script subblocks into iterator callbacks.
struct container_view {
  const script_container* scr; 
  size_t start; 
  size_t end;

  container_view(const script_container* scr, const size_t start, const size_t end) noexcept;
  void process(context* ctx) const;
  std::string_view get_string(const size_t start, const size_t count) const;
};

template <typename Signature>
struct script_function;

template <typename R, typename Arg>
struct script_function<R(Arg)> {
  context* ctx;
  const script_container* scr;
  size_t start;
  size_t end;

  script_function() noexcept : ctx(nullptr), scr(nullptr), start(0), end(0) {}
  script_function(std::nullptr_t) noexcept : script_function() {}
  script_function(context* ctx, const script_container* scr, const size_t start, const size_t end) noexcept :
    ctx(ctx), scr(scr), start(start), end(end)
  {}

  script_function& operator=(std::nullptr_t) noexcept {
    ctx = nullptr;
    scr = nullptr;
    start = 0;
    end = 0;
    return *this;
  }

  explicit operator bool() const noexcept { return ctx != nullptr && scr != nullptr && start < end; }

  R operator()(Arg in) const;
};

// Formats one instruction per line with symbolic names and branch targets.
std::string disassemble(const container& scr);

}
