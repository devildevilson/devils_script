#pragma once

#include <cstdint>
#include <cstddef>
#include <string_view>
#include <string>
#include <format>
#include <iostream>
#include <functional>
#include <optional>
#include <span>
#include <tuple>
#include <unordered_map>
#include <deque>
#include <atomic>
#include <exception>
#include <vector>
#include "devils_script/common.h"
#include "devils_script/type_traits.h"
#include "devils_script/container.h"
#include "devils_script/basic_functions.h"
#include "devils_script/template_functions.h"
#include "devils_script/detail/column_fold.h"
#include "devils_script/prng.h"
#include "devils_script/script_ast.h"
#include "tavl/parser.h"

// Main compiler/registry facade.
//
// A `system` stores the registered functions, operators, enum parsers, diagnostics, and
// parser defaults used to compile scripts into `container` objects. The registry is intended
// to be built once and reused; per-parse mutable state lives in `parse_ctx` so parsing can be
// performed through const member functions.
//
// Compilation is split into three stages:
// 1. tavl parses source text into a structural AST with operator precedence applied.
// 2. `rpn_conversion_ctx` normalizes that AST into compact prefix `command_block` ranges.
// 3. Semantic dispatch resolves functions/scopes/types and emits VM commands plus
//    description metadata.
//
// Non-obvious implementation detail: a scope-changing function can be followed by a script
// block (`scope_fn = { ... }` or `scope_fn:child = { ... }`). The compiler temporarily pushes
// the produced scope type into `parse_ctx::scope_stack`, compiles the nested block, and emits
// nullable guards for `?=` calls when the return type supports validity checks.

namespace devils_script {


class system {
public:
  enum class function_type { lvalue, rvalue };
  enum class user_function_type {
    effect,
    condition,
    arithmetic,
    string,
    object,
    iterator_effect,
    iterator_condition,
    iterator_arithmetic,
  };

  template <typename F, typename RT = void, bool is_iterator_func = false>
  constexpr static user_function_type get_user_function_type();
  constexpr static std::string_view get_user_function_type_name(const user_function_type t);

  struct rpn_conversion_ctx {
    enum class block_kind : uint8_t {
      node,
      string_literal,
      nullable_call,
      braced_call,
      nullable_braced_call,
      scope_path,
      scope_path_call,
    };

    struct token_ref {
      size_t offset = SIZE_MAX;
      size_t size = 0;
      size_t line = 0;
      size_t column = 0;
    };

    struct block {
      token_ref token;
      size_t size;
      block_kind kind = block_kind::node;
    };

    // Token text with stable addresses (a deque never moves its elements): the semantic pass holds
    // views into it while scope-path splits add tokens. `offset` of a token_ref is the token's index.
    struct token_pool {
      std::deque<std::string> items;
      size_t bytes = 0;

      token_ref store(std::string_view text, size_t line, size_t column);
      std::string_view text(const token_ref& token) const noexcept;
      void clear() noexcept { items.clear(); bytes = 0; }
    };

    std::vector<block> output;
    token_pool token_storage;

    rpn_conversion_ctx() = default;
    rpn_conversion_ctx(rpn_conversion_ctx&&) = default;
    rpn_conversion_ctx& operator=(rpn_conversion_ctx&&) = default;
    // A copy is fresh scratch: parse_context is copied per overload trial. Blocks built before the copy
    // keep pointing at the original pool, which the trial does not touch.
    rpn_conversion_ctx(const rpn_conversion_ctx&) noexcept {}
    rpn_conversion_ctx& operator=(const rpn_conversion_ctx&) noexcept { output.clear(); token_storage.clear(); return *this; }

    std::tuple<token_ref, size_t> convert_scope(const std::string_view& expr, block* arr, const size_t max_size, size_t line = 0, size_t column = 0);
    std::string_view token_text(const token_ref& token) const noexcept;
    token_ref store_token(std::string_view text, size_t line = 0, size_t column = 0);

    // Normalize the AST into prefix blocks and return the root row count.
    size_t normalize(const std::vector<tavl::node>& tree, std::string_view src);
    size_t normalize_block(const tavl::node* block, std::string_view src);
    void normalize_row(const tavl::node* row, std::string_view src);
    size_t normalize_call(std::string_view lvalue, const size_t lvalue_line, const size_t lvalue_column, const tavl::node* rhs,
                          const std::vector<const tavl::node*>* call_args, const bool nullable_call, std::string_view src);
    size_t normalize_expr(const tavl::node* n, std::string_view src);
    token_ref normalize_token(const tavl::node* n, std::string_view src);

    void clear();
  };

  struct command_block {
    std::span<rpn_conversion_ctx::block> data;
    const rpn_conversion_ctx::token_pool* token_storage = nullptr;

    command_block() noexcept;
    command_block(const std::span<rpn_conversion_ctx::block> &data, const rpn_conversion_ctx::token_pool* token_storage) noexcept;
    command_block(const command_block& block, const size_t index) noexcept;
    command_block find(const std::string_view &name) const;
    command_block at(const size_t index) const;
    std::string_view name() const;
    size_t line() const;
    size_t column() const;
    size_t args_count() const;
    size_t size() const;
    bool nullable() const;
    bool string_literal() const;
    bool braced_args() const;
    bool empty() const;

    // Iterate direct children, skipping custom descriptions.
    struct child_iterator {
      const command_block* parent;
      size_t offset;
      void skip_desc() {
        while (offset < parent->size() && command_block(*parent, offset).name() == custom_description_constant)
          offset += command_block(*parent, offset).size();
      }
      command_block operator*() const { return command_block(*parent, offset); }
      child_iterator& operator++() { offset += command_block(*parent, offset).size(); skip_desc(); return *this; }
      bool operator==(const child_iterator& o) const { return offset == o.offset; }
      bool operator!=(const child_iterator& o) const { return offset != o.offset; }
      // true when no further non-description child follows the current one.
      bool is_last() const { child_iterator n = *this; ++n; return n.offset >= parent->size(); }
    };
    struct children_view {
      const command_block* parent;
      child_iterator begin() const { child_iterator it{parent, 1}; it.skip_desc(); return it; }
      child_iterator end() const { return child_iterator{parent, parent->size()}; }
    };
    children_view children() const { return children_view{this}; }
  };

  struct parse_context {
    function_type ftype;
    std::string_view expected_type;
    std::string_view string_upvalue;
    std::string_view scope_type_upvalue;
    size_t nest_level;
    size_t source_line;     // 1-based source position of the block currently being emitted
    size_t source_column;   // (used to stamp script_container::locs for error reporting)
    size_t unlimited_func_index;
    size_t list_index_upvalue;
    // Protect live lists from mutation while compiling their callbacks.
    std::vector<size_t> iterated_lists;
    size_t prev_chaining;

    // Track the operand peak and the deepest callee frames.
    size_t max_stack_depth;
    size_t max_child_saved;
    size_t max_child_lists;   // deepest max_lists among executed sub-scripts; see container::max_lists
    size_t max_child_args;    // deepest max_args among executed sub-scripts; see container::max_args
    // Limits used to reject scripts that would exceed context capacity.
    size_t max_stack_limit;
    size_t max_saved_limit;
    int64_t conversion_cost;

    // Saved slots that exist before the script runs, such as values bound with batch_input. The script
    // reads them with `ctx:saved:name`; init() adds them to the container.
    struct saved_declaration { std::string name; std::string_view type; };
    std::vector<saved_declaration> declared_saved;
    template <typename T>
      requires(valid_stack_el_type_v<T>)
    void declare_saved(std::string name) { declared_saved.push_back({std::move(name), scope_type_name<final_stack_el_t<T>>()}); }

    std::vector<std::string_view> function_names;
    std::vector<int64_t> scope_stack;
    std::vector<std::string_view> stack_types;
    // Discard warnings from rejected overload candidates.
    std::vector<std::string> warnings;

    // Who evaluates a block's own `condition` (see system::fold_block). A block normally checks it at
    // its start, in its own scope. `consumed_conditions` lists conditions a parent or a clause
    // (select, sequence, a conditional fold term) has already evaluated; `delegated_conditions` lists
    // conditions of value children whose parent accepts an invalid element as "skipped".
    // Both hold command_block::data pointers of the condition blocks.
    std::vector<const void*> consumed_conditions;
    std::vector<const void*> delegated_conditions;

    // Immediate data can resemble opcodes. Skip these slots during optimization.
    std::vector<size_t> data_slots;

    // Argument fields containing absolute or relative command indices to relocate.
    struct cmd_index_field {
      size_t cmd;             // command whose argument holds the index
      size_t base;            // index is stored relative to this command (SIZE_MAX = absolute)
      uint8_t half;           // 0 = whole argument, 1 = low half of pack2, 2 = high half
      bool zero_is_absent;    // a stored 0 means "no such section", not "command 0"
    };
    std::vector<cmd_index_field> cmd_index_fields;

    // Removable context push/unwind pairs with their description scope slot.
    struct dead_context_push { size_t cmd; size_t unwind; int64_t scope_slot; };
    std::vector<dead_context_push> dead_context_pushes;

    // Overload decisions already made in this parse, by call node. A call is resolved again whenever an
    // enclosing overload is tried; without this the work doubles with every level of nesting.
    struct resolved_call {
      std::string key;               // everything the choice depends on, see system::resolve_function
      const void* data = nullptr;    // the chosen command_data, or null when `error` was raised
      std::exception_ptr error;
    };
    std::unordered_map<const void*, std::vector<resolved_call>> resolved_calls;
    // The normalized blocks of this parse: only these have an address that identifies a call.
    const void* blocks_begin = nullptr;
    const void* blocks_end = nullptr;

    // per-parse mutable scratch — moved off `system` so the registry stays const/shareable
    rpn_conversion_ctx rpn_ctx;
    script_ast_context script_ast_ctx;
    std::vector<tavl::node> script_ast_nodes;
    prng::xoshiro256starstar::state prng_s;
    std::string_view root_block_name;
    std::string_view return_type;
    std::string_view root_type;
    bool initialized;

    // Streaming parse (system::parse over a tavl::parser). Every accepted row is compiled together with
    // the rows before it, through the same path as a whole-text parse, so a streamed script is the
    // script its accepted text would be. `stream_source` holds that text at its original offsets:
    // rejected rows are blanked, newlines kept, so positions in errors stay the same.
    using whole_compile_t = void (*)(const system& sys, std::string_view name, std::string_view text,
                                     const parse_context& settings, container& out, std::vector<std::string>& warnings);
    whole_compile_t whole_compile = nullptr;
    std::string stream_source;
    size_t stream_consumed = 0;
    size_t stream_rows = 0;                        // accepted rows
    std::vector<std::string> stream_warnings;      // warnings already reported for earlier rows
    // The script state every recompilation uses; drawn from the system once per streamed script.
    std::optional<uint64_t> fixed_script_state;

    parse_context() noexcept;

    template <typename RETURN_T, typename ROOT_T>
    void init(const system& sys, container& c);

    uint64_t gen_value();           // advances this parse's PRNG (seeded from system at parse start)
    // Derive the script seed and per-site PRNG state from the system sequence.
    void seed_script(const system& sys, container& c);

    bool is_func_subblock() const;
    void push_func(const std::string_view &name);
    void pop_func();

    size_t current_scope_index() const;
    std::string_view current_scope_type() const;
    template <typename T>
    bool is_scope() const;

    template <typename T>
    bool is() const;

    bool is_ignore() const;
    bool is_bool() const;
    bool is_integral() const;
    bool is_number() const;
    bool is_fundamental() const;
    bool is_string() const;
    bool is_object() const;

    bool pop_while_ignore();
    // Drop placeholders belonging to the child above size.
    void drop_ignore_above(const size_t size);

    template <typename T>
    void push();
    void push(const std::string_view &type);
    void pop();
    void erase(const size_t index);
    std::string_view top() const;
  };

  using parse_ctx = parse_context;

  // Marks a condition as consumed or delegated for the duration of a child's compilation.
  class condition_claim {
  public:
    condition_claim(std::vector<const void*>& list, const command_block& cond);
    ~condition_claim() noexcept;
    condition_claim(const condition_claim&) = delete;
    condition_claim& operator=(const condition_claim&) = delete;
  private:
    std::vector<const void*>* list;
    bool active;
  };
  // True when `child` checks its own condition: an anonymous `{ ... }` block, or the body of a call
  // that opens an object scope (`liege = { condition = ..., ... }`, `this`, `prev`, `outer`).
  bool child_folds_own_condition(const command_block& child) const;
  // True when `cond` is a guard that a parent or the block itself has already compiled.
  static bool condition_consumed(const parse_ctx* ctx, const command_block& cond) noexcept;

  // Emit instructions and patch forward jumps against the current parse state.
  struct emitter {
    const system* sys;
    parse_ctx* ctx;
    container* scr;

    // A forward-jump target: a set of pending jump-sites all resolved to one address by bind().
    struct label { std::vector<size_t> sites; };

    size_t emit(const basicf op, const int64_t arg = 0) const;  // -> push_basic_function
    size_t emit_string(const std::string_view& str) const;      // -> push_string
    void warn(std::string msg) const;                           // queued until parsing succeeds

    label make_label() const;
    void jump_to(const basicf op, label& l) const;     // emit `op` (placeholder target), record its site
    void mark(label& l, const size_t cmd_index) const; // record an already-emitted cmd as a jump-site
    void bind(label& l) const;                         // patch every recorded site to current cmds.size()

    // Skip a false guard, otherwise emit the body and jump to the shared end.
    template <typename Body>
    void guarded_clause(label& end, const bool guarded, Body&& emit_body) const {
      label skip = make_label();
      if (guarded) jump_to(basicf::condjump, skip);
      emit_body();
      jump_to(basicf::jump, end);
      if (guarded) bind(skip);
    }
  };

  struct command_data {
    enum class ftype { operator_t, function_t, invalid };
    enum class associativity { left, right };
    enum class math_ftype { prefix = 1, binary, postfix };
    using init_fn_t = std::function<size_t(emitter&, const command_block&)>;

    std::string name;
    std::string_view expected_scope;
    std::string_view return_type;
    std::vector<std::string_view> argument_types;
    std::string function_signature;
    int32_t priority;
    int32_t arg_count; // or math_ftype
    associativity assoc;
    ftype type;
    init_fn_t init;
    container::description_node_kind description_kind = container::description_node_kind::unknown;
    // Folding requires every overload of the name to be built-in.
    bool builtin = false;

    // Introspection only: what dump_registered_functions reports.
    struct argument_info {
      std::string name;                  // empty when registered without argument names
      std::string_view type;             // for an iterator callback, the type it returns
      std::string_view callback_input;   // for an iterator callback, the element type; empty otherwise
      bool optional = false;
    };
    std::vector<argument_info> arguments = {};
    user_function_type category = user_function_type::effect;
    function_t call = nullptr;           // the safe call instruction; batch support is looked up by it
    // Parsed by its own init function, so arguments and signature say nothing. The typed register_*
    // templates clear it for the functions they parse themselves.
    bool special_form = true;
  };

  using custom_init_fn_t = std::function<void(emitter&, const command_block&, const std::vector<std::string> &)>;

  struct operator_props { int32_t priority; command_data::math_ftype mtype; command_data::associativity assoc; };

  struct arithmetic_type_data {
    std::string_view type;
    std::string block_name;
    int32_t priority;
  };

  struct conversion_data {
    std::string_view from;
    std::string_view to;
    int32_t cost;
    function_t safe;
    function_t unsafe;
  };

  class nest_level_changer {
  public:
    parse_ctx* ctx;
    nest_level_changer(parse_ctx* ctx) noexcept;
    ~nest_level_changer() noexcept;
  };

  // Set the current source position and restore the parent position on exit.
  class source_position_changer {
  public:
    parse_ctx* ctx;
    size_t prev_line, prev_column;
    source_position_changer(parse_ctx* ctx, const size_t line, const size_t column) noexcept;
    ~source_position_changer() noexcept;
  };

  class function_name_changer {
  public:
    parse_ctx* ctx;
    function_name_changer(parse_ctx* ctx, const std::string_view &str) noexcept;
    ~function_name_changer() noexcept;
  };

  class set_expected_type {
  public:
    parse_ctx* ctx;
    std::string_view expected;
    set_expected_type(parse_ctx* ctx, const std::string_view &expected) noexcept;
    ~set_expected_type() noexcept;
  };

  class set_function_type {
  public:
    parse_ctx* ctx;
    function_type t;
    set_function_type(parse_ctx* ctx, const function_type t) noexcept;
    ~set_function_type() noexcept;
  };

  class push_list_index_upvalue {
  public:
    parse_ctx* ctx;
    size_t prev_id;
    push_list_index_upvalue(parse_ctx* ctx, const size_t id) noexcept;
    ~push_list_index_upvalue() noexcept;
  };

  // Infers the scope type of an untyped value from its own block only.
  class scope_type_inference {
  public:
    explicit scope_type_inference(parse_ctx* ctx) noexcept;
    ~scope_type_inference() noexcept;
    scope_type_inference(const scope_type_inference&) = delete;
    scope_type_inference& operator=(const scope_type_inference&) = delete;
  private:
    parse_ctx* ctx;
    std::string_view prev;
  };

  class change_chain_index {
  public:
    parse_ctx* ctx;
    change_chain_index(parse_ctx* ctx) noexcept;
    ~change_chain_index() noexcept;
  };

  using argument_callback = std::function<void(parse_ctx*, container*, const size_t, const command_block&)>;

  using err_fn = std::function<void(const std::string &)>;
  // Resolve a caller-owned container that outlives its compiled callers. nullptr means unknown.
  using script_resolver_t = std::function<const script_container*(std::string_view)>;
  enum class safety { unsafe, safe };
  struct options { uint64_t seed; enum safety safety; bool optimize; err_fn error; err_fn warning; options() noexcept; };
  system(const options &opts = options()) noexcept;
  void init_math();
  void init_basic_functions();

  template <typename T>
    requires(valid_stack_el_type_v<T>)
  void register_arithmetic_type(std::string block_name = "ADD", int32_t priority = 0);

  template <typename FROM, typename TO>
    requires(valid_stack_el_type_v<FROM> && valid_stack_el_type_v<TO>)
  void register_implicit_conversion(int32_t cost = 1);

  bool is_arithmetic_type(const std::string_view& type) const noexcept;
  // Check whether all overloads of a registered name are built-in.
  bool is_builtin_function(const std::string_view& name) const;
  std::string_view arithmetic_block_for(const std::string_view& type) const noexcept;
  std::optional<int32_t> implicit_conversion_cost(const std::string_view& from, const std::string_view& to) const;
  bool can_convert_implicitly(const std::string_view& from, const std::string_view& to) const;
  void setup_type_conversion(parse_ctx* ctx, container* scr, const std::string_view& from, const std::string_view& to) const;
  // Conditions belong to ADD/MUL terms and select/sequence/switch/random bodies.
  void reject_ignored_condition(const command_block& arg_block, const std::string_view& function) const;
  // A braced call of a function with argument names: every entry names an argument, once.
  void check_named_arguments(const command_block& args, const std::string_view& function, const std::vector<std::string>& names) const;
  // A slot's first type is fixed. Later values must match or convert to it.
  std::string_view slot_value_type(parse_ctx* ctx, container* scr, const std::string_view& slot_type, const std::string_view& value_type,
                                   const bool value_on_top, const std::string_view& slot) const;
  // Convert the stack top implicitly or reject it, naming the producer in the error.
  void convert_top_to(parse_ctx* ctx, container* scr, const std::string_view& to, const std::string_view& what) const;
  // The same for the script's floating-point type, which also takes a bool.
  void convert_top_to_number(parse_ctx* ctx, container* scr, const std::string_view& what) const;

  void toggle_safety();
  bool safety() const;
  // Enabled by default. Disable for literal lowering.
  void toggle_optimizations();
  bool optimizations() const;
  [[noreturn]] void raise_error(const std::string &msg) const;
  // The argument has another type than the function takes: placed at the argument, ranked below
  // other errors when overload resolution picks what to report.
  [[noreturn]] void raise_argument_type_error(const command_block& argument, const std::string& msg) const;
  void raise_warning(const std::string& msg) const;
  uint64_t get_seed() const;
  void reseed(const uint64_t val);   // also restarts the per-script sequence (see next_script_state)
  // Draw a per-script state reproducible for the same seed and parse order.
  uint64_t next_script_state() const noexcept;
  enum class dump_format { text, json };
  std::string dump_registered_functions(const dump_format format = dump_format::text) const;

  // Install the execute resolver before parsing.
  void set_script_resolver(script_resolver_t resolver);
  // Resolves a sub-script by name through the installed resolver (nullptr if none/unknown).
  const script_container* resolve_script(const std::string_view& name) const;

  template <typename Arg>
  size_t parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const size_t index, const std::vector<std::string>& func_args_names) const;

  template <typename Arg>
  size_t parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const size_t index, const std::vector<std::string>& func_args_names, const argument_callback& fn) const;

  template <size_t I, size_t LI, size_t COUNT, typename F>
  size_t parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names) const;

  template <size_t I, size_t LI, size_t COUNT, typename F>
  size_t parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names, const argument_callback& fn) const;

  template <size_t I, size_t LI, typename F>
  size_t parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names) const;

  template <size_t I, size_t LI, typename F>
  size_t parse_args(parse_ctx* ctx, container* scr, const command_block& block, const size_t offset, const std::vector<std::string>& func_args_names, const argument_callback &fn) const;

  template <size_t I, size_t LI, typename F>
  size_t parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_expected, const std::string_view& override_func, const std::string& arg_name, const argument_callback& fn = nullptr) const;

  template <typename Arg>
  size_t parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const size_t index, const std::string_view& override_expected, const std::string_view& override_func, const std::string& arg_name, const argument_callback& fn = nullptr) const;

  template <size_t I, size_t LI, typename F>
  size_t parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_expected, const basicf& override_block_behaviour, const std::string& arg_name, const argument_callback& fn = nullptr) const;

  template <typename Arg>
  size_t parse_arg(parse_ctx* ctx, container* scr, const command_block& block, const size_t index, const std::string_view& override_expected, const basicf& override_block_behaviour, const std::string& arg_name, const argument_callback& fn = nullptr) const;

  template <typename FROM, typename TO>
  void setup_type_conversion(parse_ctx* ctx, container* scr) const;

  // Emit the selected safe or unsafe handler. The block description is built separately.
  template <auto f, typename HT, is_valid_t<HT> vf>
    requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
  void emit_call_instruction(parse_ctx* ctx, container* scr, function_t safe, function_t unsafe, const int64_t scope_index, const bool named = false) const;

  // Applies a call's declared stack effect: consume `pops` argument slots, push the result type.
  template <typename RetT>
  void apply_call_stack_effect(parse_ctx* ctx, const size_t pops) const;

  // Record script resource peaks and reject any capacity overruns.
  void finalize_resource_usage(parse_ctx& ctx, container& c) const;

  // Push a pooled name before an effect call and account for it on the stack.
  void emit_command_name(parse_ctx* ctx, container* scr, const std::string_view& name) const;

  template <auto f>
    requires(valid_function_type<decltype(f)>)
  void register_function(std::string name, std::vector<std::string> func_args_names = {}, custom_init_fn_t init_f = nullptr);

  template <auto f, typename HT, is_valid_t<HT> vf = &is_valid<HT>>
    requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
  void register_function(std::string name, std::vector<std::string> func_args_names = {}, custom_init_fn_t init_f = nullptr);

  template <auto f, typename HT, on_effect_t<decltype(f), HT> eff, is_valid_t<HT> vf = &is_valid<HT>>
    requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
  void register_function(std::string name, std::vector<std::string> func_args_names = {}, custom_init_fn_t init_f = nullptr);

  template <auto f, on_effect_t<decltype(f), scope_t<decltype(f)>> eff>
    requires(valid_function_type<decltype(f)>)
  void register_function(std::string name, std::vector<std::string> func_args_names = {}, custom_init_fn_t init_f = nullptr);

  template <auto f>
    requires(valid_function_type<decltype(f)>)
  void register_operator(std::string name, const std::string_view& properties_as, custom_init_fn_t init_f = nullptr);

  template <auto f, typename HT, is_valid_t<HT> vf = &is_valid<HT>>
    requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
  void register_operator(std::string name, const std::string_view& properties_as, custom_init_fn_t init_f = nullptr);

  template <auto f>
    requires(valid_function_type<decltype(f)>)
  void register_operator(std::string name, const operator_props& properties, custom_init_fn_t init_f = nullptr);

  template <auto f, typename HT, is_valid_t<HT> vf = &is_valid<HT>>
    requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
  void register_operator(std::string name, const operator_props& properties, custom_init_fn_t init_f = nullptr);

  // Batch opt-in: registers like register_function/register_operator, and independent batches may
  // run the call as a column over many contexts at once. `f` takes up to 6 number, integer or bool
  // operands, optionally after a scope handle (a scope function or a member function), and returns
  // a number, integer or bool; the signature is checked at compile time. The caller promises that the
  // result depends only on the operands and the scope's data, and that the call changes nothing a
  // later call or script can observe (see README, "Processing a batch"). `f` may throw: a row that
  // fails reruns on the scalar path and reports the error as process() does.
  // The opt-in belongs to `f`: every call of `f` this system compiles, under any name, may batch.
  template <auto f>
    requires(valid_function_type<decltype(f)>)
  void register_batch_function(std::string name, std::vector<std::string> func_args_names = {});

  template <auto f, typename HT, is_valid_t<HT> vf = &is_valid<HT>>
    requires(valid_function_type<decltype(f)> && valid_stack_type_v<HT>)
  void register_batch_function(std::string name, std::vector<std::string> func_args_names = {});

  template <auto f>
    requires(valid_function_type<decltype(f)>)
  void register_batch_operator(std::string name, const std::string_view& properties_as);

  template <auto f>
    requires(valid_function_type<decltype(f)>)
  void register_batch_operator(std::string name, const operator_props& properties);

  template <auto f>
    requires(utils::is_function_v<decltype(f)>)
  void register_function_iter(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f = nullptr);

  template <auto f, typename HT, is_valid_t<HT> vf = &is_valid<HT>>
    requires(utils::is_function_v<decltype(f)> && valid_stack_type_v<HT>)
  void register_function_iter(std::string name, std::vector<std::string> func_args_names, custom_init_fn_t init_f = nullptr);

  void register_function(command_data data);

  template <typename T>
    requires (std::is_enum_v<T>)
  void register_enum(const std::span<std::tuple<std::string, T>>& values);

  template <typename T>
    requires (std::is_enum_v<T>)
  void register_enum(const std::span<std::tuple<std::string_view, T>>& values);

  template <typename T, typename F>
    requires (std::is_enum_v<T> && std::is_invocable_r_v<std::optional<T>, F, std::string_view>)
  void register_enum(F fn);

  template <typename RETURN_T, typename ROOT_T>
  container parse(std::string_view name, std::string_view text) const;

  // The body of a whole-text parse on a prepared parse_context; throws on error and leaves the
  // warnings in ctx.warnings. Shared by parse(name, text) and the streaming parse.
  template <typename RETURN_T, typename ROOT_T>
  void compile_text(std::string_view name, std::string_view text, parse_context& ctx, container& scr) const;
  template <typename RETURN_T, typename ROOT_T>
  static void compile_whole(const system& sys, std::string_view name, std::string_view text,
                            const parse_context& settings, container& out, std::vector<std::string>& warnings);

  std::tuple<tavl::event, tavl::error> parse(std::string_view name, tavl::parser& p, parse_context& ctx, container& c) const;

  template <typename RETURN_T, typename ROOT_T>
  std::tuple<tavl::event, tavl::error> parse(std::string_view name, tavl::parser& p, parse_context& ctx, container& c) const;

  // Reserve additional container capacity from this batch of normalized blocks.
  void reserve_from_hint(container* scr, const size_t block_count, const size_t token_bytes) const;

  // Where a description node begins: taken before its first command, closed by setup_block_description.
  struct description_start { size_t node, cmd, stack, line, column; };
  description_start begin_description(const parse_ctx* ctx, const container* scr, const command_block& block) const;
  // `resolved` is the overload the node calls, if any.
  void setup_block_description(
    parse_ctx* ctx,
    container* scr,
    const std::string_view& token,
    const std::string_view& custom_desc,
    const description_start& start,
    const container::description_node_kind kind = container::description_node_kind::unknown,
    const command_data* resolved = nullptr
  ) const;

  size_t push_basic_function(parse_ctx* ctx, container* scr, const basicf id, const int64_t arg) const;
  size_t push_string(parse_ctx* ctx, container* scr, const std::string_view &str) const;
  script_container::string_ref store_string(container* scr, const std::string_view& str) const;
  void compact_source_storage(container* scr) const;

  // Mark an index for relocation. SIZE_MAX base means an absolute index.
  void record_cmd_index(parse_ctx* ctx, const size_t cmd, const uint8_t half = 0,
                        const size_t base = SIZE_MAX, const bool zero_is_absent = false) const;
  // Marks `count` slots starting at `first` as immediate data rather than instructions.
  void record_data_slots(parse_ctx* ctx, const size_t first, const size_t count) const;
  // Record the dead context push, its unwind and the removed operand slot.
  void record_dead_context_push(parse_ctx* ctx, const size_t cmd, const size_t unwind, const int64_t scope_slot) const;

  // Optimize and relocate commands before building the description index.
  void optimize_commands(parse_ctx& ctx, container& scr) const;
  std::string_view static_string_arg(const command_block& block, const std::string_view& name) const;
  size_t push_enum_literal(parse_ctx* ctx, container* scr, const std::string_view& enum_type, const std::string_view& value) const;
  std::optional<int64_t> resolve_enum(const std::string_view& enum_type, const std::string_view& value) const;
  std::optional<int64_t> resolve_enum(const std::string_view& value) const;
  size_t dispatch_node(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view &override_lvalue = std::string_view()) const;
  size_t dispatch_node_impl(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& override_lvalue) const;
  size_t fold_block(parse_ctx* ctx, container* scr, const command_block& block, const basicf id) const;
  command_data::ftype get_token_type(const std::string_view& name) const;
  std::tuple<int32_t, int32_t, command_data::associativity, command_data::ftype> get_token_caps(const std::string_view& name) const;

  // Configure TAVL operators, including the lowest-precedence call operators.
  void configure_parser(tavl::parser& p) const;
  void scope_exit(parse_ctx* ctx, container* scr, const size_t count) const;
private:
  struct conversion_path {
    int32_t cost;
    std::vector<const conversion_data*> edges;
  };
  std::optional<conversion_path> find_conversion_path(std::string_view from, std::string_view to) const;
  const command_data* resolve_function(parse_ctx* ctx, container* scr, const command_block& block, const std::string_view& name) const;
  std::tuple<tavl::event, tavl::error> parse_streamed_row(tavl::parser& p, parse_context& ctx, container& c, tavl::event ev, tavl::error err) const;

  uint64_t seed;
  // Atomic parse count for per-script seeds on a shared system.
  struct script_counter {
    std::atomic<uint64_t> value{0};
    script_counter() noexcept = default;
    script_counter(const script_counter& other) noexcept : value(other.value.load()) {}
    script_counter& operator=(const script_counter& other) noexcept { value = other.value.load(); return *this; }
  };
  mutable script_counter scripts_parsed;
  enum safety safet;
  bool optimize;
  err_fn error;
  err_fn warning;
  // function name first; overloads are resolved by scope, argument types and conversion cost
  std::unordered_map<std::string, std::vector<command_data>> mfuncs;
  std::unordered_map<std::string, arithmetic_type_data> arithmetic_types;
  std::unordered_map<std::string, std::vector<conversion_data>> implicit_conversions;
  std::unordered_map<std::string, std::function<std::optional<int64_t>(std::string_view)>> enums;
  script_resolver_t script_resolver;
  // Thunks of register_batch_* operations; read by the batch planner of every compile.
  std::vector<detail::batch_fold_binding> batch_folds;
  template <auto f, typename HT, is_valid_t<HT> vf, typename Register>
  void register_with_batch_fold(Register register_scalar);
  // Tag registrations made by the built-in initialization routines.
  bool registering_builtins = false;
};

}

#include "devils_script/system_templates.h"
