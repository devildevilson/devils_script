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
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include "devils_script/common.h"

#ifndef DEVILS_SCRIPT_BATCH_SIZE
#define DEVILS_SCRIPT_BATCH_SIZE 64
#endif

// Compiled script representation and inspection helpers.
//
// A `container` owns bytecode-like commands, source-backed strings, argument/saved/list
// metadata, and a parallel description tree. `process()` executes the commands against a
// mutable `context`; `describe()` walks the description tree, evaluates every node it can on a copy of
// the context and says why the others have no value.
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
static_assert(DEVILS_SCRIPT_BATCH_SIZE > 0 && DEVILS_SCRIPT_BATCH_SIZE <= 1024, "DEVILS_SCRIPT_BATCH_SIZE must be in [1, 1024]");
inline constexpr size_t packet_width = DEVILS_SCRIPT_BATCH_SIZE;
using packet_mask = std::bitset<packet_width>;
struct packet_block_plan;
struct packet_column;
struct batch_binding;
struct column_fold;
struct describer;
// A caller-registered pure operation: its exact scalar thunk and its column fold.
struct batch_fold_binding {
  function_t scalar;
  const column_fold* fold;
};
}

// A saved slot bound for a whole independent batch: one value per context (`values[i]` for
// `contexts[i]`) or one value shared by all of them. The batch behaves as if each context had the value
// written with set_saved before it ran. Column regions read the values in place; a context gets them
// written only when it leaves column execution or a region writes one of the bound slots, so after the
// batch a bound slot of a context may still hold its previous value. The spans are borrowed for the call.
struct batch_input {
  enum class value_kind : uint8_t { number, integer, predicate };
  size_t slot = 0;
  value_kind kind = value_kind::number;
  const void* values = nullptr;
  size_t count = 0;
  union { script_float_t number; script_int_t integer; bool predicate; } shared{};
  bool per_context = false;

  // An empty row span may have a null data pointer. Directly supplied non-null buffers also bind rows.
  bool has_rows() const noexcept { return per_context || values != nullptr; }

  template <typename T> requires(std::is_same_v<T, script_float_t> || std::is_same_v<T, script_int_t> || std::is_same_v<T, bool>)
  static batch_input rows(const size_t slot, const std::span<const T> values) noexcept {
    batch_input in;
    in.slot = slot;
    in.kind = kind_of<T>();
    in.values = values.data();
    in.count = values.size();
    in.per_context = true;
    return in;
  }
  template <typename T> requires(std::is_same_v<T, script_float_t> || std::is_same_v<T, script_int_t> || std::is_same_v<T, bool>)
  static batch_input common(const size_t slot, const T value) noexcept {
    batch_input in;
    in.slot = slot;
    in.kind = kind_of<T>();
    if constexpr (std::is_same_v<T, script_float_t>) in.shared.number = value;
    else if constexpr (std::is_same_v<T, script_int_t>) in.shared.integer = value;
    else in.shared.predicate = value;
    return in;
  }
  template <typename T>
  T value(const size_t row) const noexcept {
    if (has_rows()) return static_cast<const T*>(values)[row];
    if constexpr (std::is_same_v<T, script_float_t>) return shared.number;
    else if constexpr (std::is_same_v<T, script_int_t>) return shared.integer;
    else return shared.predicate;
  }

private:
  template <typename T>
  static constexpr value_kind kind_of() noexcept {
    if constexpr (std::is_same_v<T, script_float_t>) return value_kind::number;
    else if constexpr (std::is_same_v<T, script_int_t>) return value_kind::integer;
    else return value_kind::predicate;
  }
};

// Caller-owned column storage for independent batches. Calls that share a workspace allocate nothing
// once it has grown to the widest column region they run; it keeps that size until release(). A
// workspace serves one call at a time: a batch nested in a host function that is given the workspace
// already in use runs with storage of its own.
class batch_workspace {
public:
  batch_workspace() noexcept;
  ~batch_workspace();
  batch_workspace(batch_workspace&& other) noexcept;
  batch_workspace& operator=(batch_workspace&& other) noexcept;
  batch_workspace(const batch_workspace&) = delete;
  batch_workspace& operator=(const batch_workspace&) = delete;

  size_t bytes() const noexcept;   // storage held now
  void release() noexcept;

private:
  friend class detail_packet_scratch_access;
  std::unique_ptr<detail::packet_column[]> storage;
  size_t capacity = 0;
  bool busy = false;
};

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
  // `workspace` (optional) supplies the column storage of independent batches; without it each call
  // allocates its own while a region runs.
  void process_batch(std::span<context* const> contexts, batch_order order = batch_order::ordered, batch_workspace* workspace = nullptr) const;
  // The same with saved slots bound to `inputs` (see batch_input). Each slot must be a saved slot of
  // this script, bound once; a `rows` input must cover every context.
  void process_batch(std::span<context* const> contexts, std::span<const batch_input> inputs, batch_order order = batch_order::independent,
                     batch_workspace* workspace = nullptr) const;
  // Reports whether a straight-line column region can start at this instruction.
  bool has_batch_region(size_t index) const noexcept;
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
  std::shared_ptr<const detail::packet_block_plan> packet_blocks;
  // 1 where grouping lanes pays off: the start of a column region. Between such points an independent
  // batch runs each lane on its own instead of rescheduling after every command.
  std::vector<uint8_t> packet_sync;
  // `folds` adds the caller's opt-in operations to the builtin fold table.
  void prepare_batch_regions(std::span<const detail::batch_fold_binding> folds = {});
  static void run_batch(const script_container& self, std::span<context* const> contexts, batch_order order, detail::batch_binding* bound,
                        batch_workspace* workspace);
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

  // Post-order node (children before their parent, the root last) referencing its bytecode range.
  struct block_description {
    script_container::string_ref name;
    script_container::string_ref custom_description;
    size_t size;
    size_t args_count;
    size_t cmd_index;
    size_t cmd_start;
    size_t cmd_end;
    int64_t scope_index;
    size_t stack_size;       // operand slots of the frame below this node
    std::string_view type;   // type of the value it leaves, empty if it leaves none
    description_node_kind kind;
    uint32_t line, column;
  };

  // Stack effect of the instructions find_basicf_by_fp does not know. describe() has to step over a call
  // without making it, so every emitter of such an instruction notes it here.
  struct call_info {
    enum class kind : uint8_t {
      call,       // operands on top, `arg` is the scope slot
      iterator,   // followed by `operands` callback ends, `arg` is the scope slot
      guard,      // `?=`: jumps past the body when the scope on top is invalid
      in_place,   // checks or replaces the top slot
      draw,       // works on the slots from the first half of `arg` up
      trap        // only ever throws
    };
    enum class problem : uint8_t { none, scope, argument };
    using check_t = problem (*)(const context*, int64_t scope_slot, bool named);

    function_t fp = nullptr;
    kind type = kind::call;
    uint8_t operands = 0;
    bool named = false;    // the command name lies above the operands
    bool pushes = false;
    bool scoped = false;
    bool list = false;     // the scope is a script list
    check_t check = nullptr;
  };

  enum class description_value_state {
    unavailable,
    value,
    placeholder
  };

  // Whether the script would run this node now. Inside an iterator or a list operation: for an element
  // it visits. `unknown` depends on a value the description does not have.
  enum class description_applies { no, unknown, yes };

  // Why a node shows no value (or an opened scope no result).
  enum class description_reason {
    none,
    no_value,       // the node never leaves one
    effect,         // an effect: described, not performed
    per_element,    // differs from element to element
    random,         // depends on a roll that is not revealed
    invalid_scope,  // called on an object that is not there
    failed,         // threw, see `error`
    depends         // needs the value of a node that has none
  };

  static constexpr size_t no_iteration = SIZE_MAX;

  struct description_entry {
    size_t node;
    std::string_view name;
    std::string_view custom_description;
    size_t nest_level;
    description_node_kind kind;
    description_value_state state;
    any_stack value;    // for a node that opens a scope, the object
    any_stack scope;
    std::string error;

    any_stack result;   // what the node leaves to its parent; same as `value` unless it opens a scope
    std::string_view type;   // compile-time type of `result`, known even when the value is not
    description_applies applies = description_applies::yes;
    description_reason reason = description_reason::none;
    std::optional<script_float_t> chance;   // probability of this branch of `random`
    size_t iteration = no_iteration;   // element number, see describe_options::iterations
    const container* script = nullptr;   // `node` belongs to it; differs inside `execute`
    uint32_t line = 0, column = 0;
  };

  using description_callback_t = std::function<void(const description_entry&)>;

  struct describe_options {
    // Show the outcome the next process() call on this context would roll.
    bool reveal_random = false;
    // Debugging: repeat the body of a value iterator or list operation for its first elements.
    size_t iterations = 0;
    // The compiled form of a script called through `execute`, to describe what is inside. Return null
    // to leave it closed.
    std::function<const container*(const script_container&)> find_container;
    // How many scripts deep `execute` is opened.
    size_t execute_depth = 8;
  };

  // Producing description node per command, or SIZE_MAX if it has none.
  std::vector<size_t> cmd_node;
  std::vector<block_description> block_descs;
  std::vector<call_info> calls;
  void note_call(const call_info& info);

  container() noexcept;
  script_container strip_description() const&;
  script_container strip_description() &&;
  void shrink_to_fit();
  void make_table(context* ctx, std::vector<std::tuple<any_stack, any_stack>> &table) const;
  void make_table(context* ctx, node_view& viewer) const;
  void build_description_index();
  // Visits every node once, parents first, including branches the script would not take and the bodies
  // of iterators and effects. Works on a copy of the context and performs no effects, but calls the
  // value functions of branches a real run would skip: they must not change anything.
  void describe(context* ctx, const description_callback_t& fn) const;
  void describe(context* ctx, const describe_options& options, const description_callback_t& fn) const;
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
