#pragma once

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <vector>

#include "packet_math.h"

// Straight-line column regions prepared from resolved bytecode.
//
// The planner models the VM stack with typed column indices. Typed loads of arguments and saved
// values, constants, chance and column folds share a region; `ctx_save` of a column only records which
// column now holds the slot, and later reads of the slot reuse that column. A jump or an opaque
// operation hands control back to the instruction scheduler. Columns are allocated by liveness, so a
// region is bounded by the values alive at once (packet_block_max_columns), not by its length.
//
// A rooted script starts with `pushroot` and ends with an `erase` of that slot before `pushreturn`. The
// region takes the push in without materializing the root: scope folds read the root argument
// directly, and when the region ends before the erase it pushes the root back under its outputs.
// Public bytecode and type metadata are checked against the prepared plan before reuse.
//
// Execution gathers only the active rows and validates their inputs, saved slots and stack capacity
// before computing. Nothing reaches a context until every fold has succeeded: a row whose input is
// malformed, whose scope handle is invalid or whose host function throws makes the region decline,
// and the scheduler reruns the rows on the scalar path, which raises the normal VM diagnostics.
// At the exit the region writes saved slots, the root and the live values in stack order, or the
// return value when it ends with a return.

namespace devils_script::detail {

constexpr size_t packet_block_max_columns = 32;
constexpr size_t packet_block_max_code = 512;

enum class column_source : uint8_t { constant, argument, saved, chance, fold, result, root, drop_root, alias, save };
enum class scope_source : uint8_t { none, root, stack };

struct column_instruction {
  script_container::command scalar;
  const column_fold* fold = nullptr;
  column_source source = column_source::constant;
  column_kind kind = column_kind::invalid;
  scope_source scope = scope_source::none;
  uint8_t dst = 0;
  std::array<uint8_t, max_fold_arity> operands{};
};

struct saved_write {
  size_t slot;
  uint8_t column;
  column_kind kind = column_kind::invalid;
};

struct live_value {
  uint8_t column;
  column_kind kind;
};

struct packet_block {
  size_t begin;
  size_t peak = 0;
  size_t columns = 0;
  bool root_live = false;   // the root is still owed to the VM stack at the exit
  std::vector<column_instruction> code;
  std::vector<live_value> outputs;   // stack order
  std::vector<saved_write> saves;
};

struct packet_block_plan {
  std::vector<packet_block> blocks;
  size_t max_columns = 0;
};

inline column_kind column_kind_for(const std::vector<script_container::argument_data>& fields, const int64_t slot) noexcept {
  if (slot < 0 || size_t(slot) >= fields.size()) return column_kind::invalid;
  const auto type = fields[size_t(slot)].type;
  if (type == utils::type_name<script_float_t>()) return column_kind::number;
  if (type == utils::type_name<script_int_t>()) return column_kind::integer;
  if (type == utils::type_name<bool>()) return column_kind::predicate;
  return column_kind::invalid;
}

// Column bookkeeping of one region being planned. A column is referenced by stack entries and by the
// saved slot it holds; a column loaded from a context also remembers its source so a repeated load
// reuses it while it is alive.
class column_allocator {
public:
  enum class tag_kind : uint8_t { none, argument, saved };

  bool allocate(const column_kind kind, uint8_t& out) noexcept {
    for (size_t i = 0; i < packet_block_max_columns; ++i) {
      if (refs[i] != 0) continue;
      refs[i] = 1;
      kinds[i] = kind;
      tags[i] = {tag_kind::none, 0};
      used = std::max(used, i + 1);
      out = uint8_t(i);
      return true;
    }
    return false;
  }
  void retain(const uint8_t column) noexcept { ++refs[column]; }
  void release(const uint8_t column) noexcept {
    if (--refs[column] == 0) tags[column] = {tag_kind::none, 0};
  }
  column_kind kind(const uint8_t column) const noexcept { return kinds[column]; }

  void tag(const uint8_t column, const tag_kind kind, const int64_t slot) noexcept { tags[column] = {kind, slot}; }
  bool find(const tag_kind kind, const int64_t slot, uint8_t& out) const noexcept {
    for (size_t i = 0; i < used; ++i) {
      if (refs[i] != 0 && tags[i].kind == kind && tags[i].slot == slot) { out = uint8_t(i); return true; }
    }
    return false;
  }
  void forget(const tag_kind kind, const int64_t slot) noexcept {
    for (size_t i = 0; i < used; ++i) {
      if (tags[i].kind == kind && tags[i].slot == slot) tags[i] = {tag_kind::none, 0};
    }
  }
  size_t used = 0;

private:
  struct load_tag { tag_kind kind; int64_t slot; };
  std::array<uint32_t, packet_block_max_columns> refs{};
  std::array<column_kind, packet_block_max_columns> kinds{};
  std::array<load_tag, packet_block_max_columns> tags{};
};

inline std::shared_ptr<const packet_block_plan> prepare_packet_blocks(const script_container& script,
                                                                        const std::span<const column_fold* const> folds) {
  using tag_kind = column_allocator::tag_kind;
  std::shared_ptr<packet_block_plan> plan;
  for (size_t begin = 0; begin < script.cmds.size();) {
    packet_block block{begin};
    column_allocator columns;
    std::vector<uint8_t> stack;
    std::vector<saved_write> saves;
    size_t math_count = 0;
    bool root_live = false;   // the root slot sits under the columns and is pushed by no one
    bool took_root = false;
    const auto push_new = [&](column_instruction& op, const column_kind kind) {
      if (kind == column_kind::invalid || !columns.allocate(kind, op.dst)) return false;
      op.kind = kind;
      stack.push_back(op.dst);
      return true;
    };
    const auto push_alias = [&](column_instruction& op, const uint8_t column) {
      columns.retain(column);
      op.source = column_source::alias;
      op.dst = column;
      op.kind = columns.kind(column);
      stack.push_back(column);
    };
    for (size_t pc = begin; pc < script.cmds.size() && block.code.size() < packet_block_max_code; ++pc) {
      const auto& scalar = script.cmds[pc];
      column_instruction op{scalar};
      bool accepted = true;
      if (scalar.fp == &pushroot && block.code.empty()) {
        op.source = column_source::root;
        root_live = took_root = true;
      } else if (scalar.fp == &erase && root_live && scalar.arg == 0) {   // pushroot came first: the root is slot 0
        op.source = column_source::drop_root;
        root_live = false;
      } else if (const auto* fold = folds[pc]) {
        if (stack.size() < fold->arity) break;
        if (!fold->scope_type.empty()) {
          // A scope handle is never a column: the root in this region, or a VM slot under the region.
          if (root_live && scalar.arg == 0) op.scope = scope_source::root;
          else if (!took_root) op.scope = scope_source::stack;
          else break;
        }
        const auto input = stack.data() + stack.size() - fold->arity;
        bool match = true;
        for (size_t i = 0; i < fold->arity; ++i) {
          if (columns.kind(input[i]) != fold->operands[i]) match = false;
          op.operands[i] = input[i];
        }
        if (!match || !columns.allocate(fold->result, op.dst)) break;
        for (size_t i = 0; i < fold->arity; ++i) columns.release(op.operands[i]);
        stack.resize(stack.size() - fold->arity);
        stack.push_back(op.dst);
        op.fold = fold;
        op.source = column_source::fold;
        op.kind = fold->result;
        ++math_count;
      } else if (scalar.fp == &pushargvalue) {
        uint8_t column;
        if (columns.find(tag_kind::argument, scalar.arg, column)) push_alias(op, column);
        else {
          op.source = column_source::argument;
          accepted = push_new(op, column_kind_for(script.args, scalar.arg));
          if (accepted) columns.tag(op.dst, tag_kind::argument, scalar.arg);
        }
      } else if (scalar.fp == &pushctxvalue) {
        const auto expected = column_kind_for(script.saved, scalar.arg);
        const auto written = std::find_if(saves.begin(), saves.end(), [&](const saved_write& w) { return w.slot == size_t(scalar.arg); });
        uint8_t column;
        if (written != saves.end()) {
          // The scalar read checks the slot's declared type against the value written here.
          accepted = columns.kind(written->column) == expected;
          if (accepted) push_alias(op, written->column);
        } else if (columns.find(tag_kind::saved, scalar.arg, column)) {
          push_alias(op, column);
        } else {
          op.source = column_source::saved;
          accepted = push_new(op, expected);
          if (accepted) columns.tag(op.dst, tag_kind::saved, scalar.arg);
        }
      } else if (scalar.fp == &savectxrvalue && !stack.empty() && scalar.arg >= 0) {
        const auto column = stack.back();
        stack.pop_back();   // the stack's reference moves to the slot
        op.source = column_source::save;
        op.operands[0] = column;
        op.kind = columns.kind(column);
        columns.forget(tag_kind::saved, scalar.arg);
        const auto written = std::find_if(saves.begin(), saves.end(), [&](const saved_write& w) { return w.slot == size_t(scalar.arg); });
        if (written != saves.end()) {
          columns.release(written->column);
          written->column = column;
        } else {
          saves.push_back({size_t(scalar.arg), column});
        }
      } else if (scalar.fp == &pushchance) {
        op.source = column_source::chance;
        accepted = push_new(op, column_kind::number);
      } else if (scalar.fp == &pushvalue) {
        accepted = push_new(op, column_kind::number);
      } else if (scalar.fp == &pushint) {
        accepted = push_new(op, column_kind::integer);
      } else if (scalar.fp == &pushbool) {
        accepted = push_new(op, column_kind::predicate);
      } else if (scalar.fp == &pushreturn && stack.size() == 1 && !root_live) {
        op.source = column_source::result;
        op.dst = stack.back();
        op.kind = columns.kind(op.dst);
        stack.pop_back();
        block.code.push_back(op);
        break;
      } else {
        accepted = false;
      }
      if (!accepted) break;
      block.peak = std::max(block.peak, stack.size() + size_t(root_live));
      block.code.push_back(op);
    }
    if (math_count == 0 || block.code.size() < 3) {
      ++begin;
      continue;
    }
    begin += block.code.size();
    block.columns = columns.used;
    block.root_live = root_live;
    for (const auto column : stack) block.outputs.push_back({column, columns.kind(column)});
    for (auto& write : saves) write.kind = columns.kind(write.column);
    block.saves = std::move(saves);
    if (!plan) plan = std::make_shared<packet_block_plan>();
    plan->max_columns = std::max(plan->max_columns, block.columns);
    plan->blocks.push_back(std::move(block));
  }
  return plan;
}

inline const packet_block* find_packet_block(const packet_block_plan* plan, const script_container& script, const size_t pc) noexcept {
  if (plan == nullptr || pc >= script.cmds.size()) return nullptr;
  const auto it = std::lower_bound(plan->blocks.begin(), plan->blocks.end(), pc,
    [](const packet_block& block, const size_t index) { return block.begin < index; });
  if (it == plan->blocks.end() || it->begin != pc || it->code.size() > script.cmds.size() - pc) return nullptr;
  for (size_t i = 0; i < it->code.size(); ++i) {
    const auto& op = it->code[i];
    const auto& scalar = script.cmds[pc + i];
    // cmds and the type tables are public. Edited bytecode is processed by the scalar handlers.
    if (scalar.fp != op.scalar.fp || scalar.arg != op.scalar.arg) return nullptr;
    if (scalar.fp == &pushargvalue && column_kind_for(script.args, scalar.arg) != op.kind) return nullptr;
    if (scalar.fp == &pushctxvalue && column_kind_for(script.saved, scalar.arg) != op.kind) return nullptr;
  }
  return &*it;
}

// Type tags usually share the address of their type_name<T>() literal; compare that first, then bytes.
inline bool same_type_name(const std::string_view a, const std::string_view b) noexcept {
  return a.size() == b.size() && (a.data() == b.data() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

template <typename Function>
decltype(auto) visit_column(const column_kind kind, Function visit) {
  switch (kind) {
    case column_kind::number: return visit.template operator()<script_float_t>();
    case column_kind::integer: return visit.template operator()<script_int_t>();
    case column_kind::predicate: return visit.template operator()<bool>();
    case column_kind::invalid: std::terminate(); // The planner never records an untyped slot.
  }
  std::terminate();
}

template <typename T>
T column_constant(const int64_t arg) noexcept {
  if constexpr (std::is_same_v<T, script_float_t>) return unpack_float(arg);
  else return T(arg);
}

// Saved slots bound for one independent batch. A row is materialized once its context holds the bound
// values; until then its column loads read the inputs and its context is untouched.
struct batch_binding {
  std::span<const batch_input> inputs;
  packet_mask materialized;

  const batch_input* find(const size_t slot) const noexcept {
    for (const auto& in : inputs) if (in.slot == slot) return &in;
    return nullptr;
  }
  void materialize(context* ctx, const size_t row) {
    if (materialized.test(row)) return;
    write(ctx, row);
    materialized.set(row);
  }
  void write(context* ctx, const size_t row) const {
    for (const auto& in : inputs) {
      const auto index = int64_t(ctx->saved_base + in.slot);
      switch (in.kind) {
        case batch_input::value_kind::number: ctx->saved_stack.set(index, in.value<script_float_t>(row)); break;
        case batch_input::value_kind::integer: ctx->saved_stack.set(index, in.value<script_int_t>(row)); break;
        case batch_input::value_kind::predicate: ctx->saved_stack.set(index, in.value<bool>(row)); break;
      }
    }
  }
};

template <typename T>
constexpr batch_input::value_kind input_kind_of = std::is_same_v<T, script_float_t> ? batch_input::value_kind::number :
  std::is_same_v<T, script_int_t> ? batch_input::value_kind::integer : batch_input::value_kind::predicate;

}  // namespace devils_script::detail

namespace devils_script {
// The one place that touches batch_workspace internals.
class detail_packet_scratch_access {
public:
  static bool acquire(batch_workspace& ws) noexcept {
    if (ws.busy) return false;
    ws.busy = true;
    return true;
  }
  static void unlock(batch_workspace& ws) noexcept { ws.busy = false; }
  static detail::packet_column* columns(batch_workspace& ws, const size_t count) {
    if (ws.capacity < count) {
      ws.storage.reset(new detail::packet_column[count]);
      ws.capacity = count;
    }
    return ws.storage.get();
  }
};
} // namespace devils_script

namespace devils_script::detail {

// Column storage of one process_batch call, sized for the plan's widest region: the caller's
// workspace when it is free, otherwise an array allocated when the first region runs and released when
// the call returns. packet_column is not zeroed: every column is written before it is read.
class packet_scratch {
public:
  explicit packet_scratch(batch_workspace* workspace) noexcept {
    if (workspace != nullptr && detail_packet_scratch_access::acquire(*workspace)) this->workspace = workspace;
  }
  ~packet_scratch() { if (workspace != nullptr) detail_packet_scratch_access::unlock(*workspace); }
  packet_scratch(const packet_scratch&) = delete;
  packet_scratch& operator=(const packet_scratch&) = delete;

  packet_column* get(const packet_block_plan& plan) {
    if (workspace != nullptr) return detail_packet_scratch_access::columns(*workspace, plan.max_columns);
    if (!local) local.reset(new packet_column[plan.max_columns]);
    return local.get();
  }

private:
  batch_workspace* workspace = nullptr;
  std::unique_ptr<packet_column[]> local;
};

inline bool run_packet_block(const packet_block& block, const script_container& script,
                             const std::span<context* const> contexts, const packet_mask& mask, batch_binding* bound,
                             packet_column* const columns) {
  std::array<context*, packet_width> active;
  std::array<uint16_t, packet_width> rows;
  size_t count = 0;
  for (size_t lane = 0; lane < contexts.size(); ++lane) {
    if (!mask.test(lane)) continue;
    auto* ctx = contexts[lane];
    const auto capacity = ctx->stack._data.size();
    const auto used = ctx->stack.size();
    if (used > capacity || block.peak > capacity - used) return false;
    for (const auto& write : block.saves) {
      if (ctx->saved_base >= ctx->saved_stack.size() || write.slot >= ctx->saved_stack.size() - ctx->saved_base) return false;
    }
    rows[count] = uint16_t(lane);
    active[count++] = ctx;
  }
  // The root ops stand for pushroot's type check and for an erase of exactly that slot.
  for (const auto& op : block.code) {
    if (op.source == column_source::root) {
      const auto expected = script.args.empty() ? std::string_view() : script.args[0].type;
      for (size_t i = 0; i < count; ++i) {
        const auto& ctx = *active[i];
        // Scope folds take scope slot 0 for the root: it must be the first value of the frame.
        if (ctx.stack.size() != ctx.frame_base || ctx.arg_base >= ctx.args_stack.size()) return false;
        if (!expected.empty() && !type_is_any_type(expected) && !same_type_name(ctx.arg_type(int64_t(ctx.arg_base)), expected)) return false;
      }
    } else if (op.source == column_source::drop_root) {
      for (size_t i = 0; i < count; ++i) {
        if (op.scalar.arg + int64_t(active[i]->frame_base) != int64_t(active[i]->stack.size())) return false;
      }
    }
  }

  std::array<stack_element, packet_width> scopes;
  // Inputs load where the scalar code reads them: a column is reused once its value is dead.
  const auto load = [&](const column_instruction& op) {
    const bool arguments = op.source == column_source::argument;
    const batch_input* input = !arguments && bound != nullptr ? bound->find(size_t(op.scalar.arg)) : nullptr;
    return visit_column(op.kind, [&]<typename T> {
      if (input != nullptr && input->kind != input_kind_of<T>) return false;   // the scalar read reports the type
      auto& column = columns[op.dst].start_values<T>();
      for (size_t i = 0; i < count; ++i) {
        if (input != nullptr && !bound->materialized.test(rows[i])) {
          column[i] = input->value<T>(rows[i]);
          continue;
        }
        const auto& ctx = *active[i];
        const auto& stack = arguments ? ctx.args_stack : ctx.saved_stack;
        const auto base = arguments ? ctx.arg_base : ctx.saved_base;
        const auto slot = size_t(op.scalar.arg);
        if (base >= stack.size() || slot >= stack.size() - base || !same_type_name(stack._types[base + slot], utils::type_name<T>())) return false;
        column[i] = stack.get<T>(int64_t(base + slot));
      }
      return true;
    });
  };
  for (const auto& op : block.code) {
    switch (op.source) {
      case column_source::argument:
      case column_source::saved:
        if (!load(op)) return false;
        break;
      case column_source::constant:
        visit_column(op.kind, [&]<typename T> {
          std::fill_n(columns[op.dst].start_values<T>().begin(), count, column_constant<T>(op.scalar.arg));
        });
        break;
      case column_source::chance: {
        const auto site = std::bit_cast<uint64_t>(op.scalar.arg);
        auto& values = columns[op.dst].start_values<script_float_t>();
        for (size_t i = 0; i < count; ++i) {
          values[i] = chance_value(active[i]->prng_state, site, script.prng_state, active[i]->random_stream);
        }
        break;
      }
      case column_source::fold:
        if (op.scope != scope_source::none) {
          for (size_t i = 0; i < count; ++i) {
            const auto& ctx = *active[i];
            const auto& stack = op.scope == scope_source::root ? ctx.args_stack : ctx.stack;
            const auto index = op.scope == scope_source::root ? ctx.arg_base : ctx.frame_base + size_t(op.scalar.arg);
            if (index >= stack.size() || !same_type_name(stack._types[index], op.fold->scope_type)) return false;
            scopes[i] = stack._data[index];
          }
        }
        if (!op.fold->run(columns, op.operands.data(), op.dst, count, scopes.data())) return false;
        break;
      case column_source::result:
      case column_source::root:
      case column_source::drop_root:
      case column_source::alias:
      case column_source::save: break;
    }
  }

  // Every fold succeeded: publish. A write to a bound slot lands after the bound values.
  if (bound != nullptr) {
    for (const auto& write : block.saves) {
      if (bound->find(write.slot) == nullptr) continue;
      for (size_t i = 0; i < count; ++i) bound->materialize(active[i], rows[i]);
      break;
    }
  }
  for (const auto& write : block.saves) {
    visit_column(write.kind, [&]<typename T> {
      const auto& values = columns[write.column].values<T>();
      for (size_t i = 0; i < count; ++i) active[i]->saved_stack.set(int64_t(active[i]->saved_base + write.slot), values[i]);
    });
  }
  if (block.root_live) {
    for (size_t i = 0; i < count; ++i) {
      auto& ctx = *active[i];
      ctx.stack.push(ctx.args_stack._types[ctx.arg_base], ctx.args_stack._data[ctx.arg_base]);
    }
  }
  for (const auto& value : block.outputs) {
    visit_column(value.kind, [&]<typename T> {
      const auto& values = columns[value.column].values<T>();
      for (size_t i = 0; i < count; ++i) active[i]->stack.push(values[i]);
    });
  }
  const auto& last = block.code.back();
  if (last.source == column_source::result) {
    visit_column(last.kind, [&]<typename T> {
      const auto& values = columns[last.dst].values<T>();
      for (size_t i = 0; i < count; ++i) active[i]->set_return(values[i]);
    });
  }
  const auto end = block.begin + block.code.size();
  for (size_t i = 0; i < count; ++i) active[i]->current_index = end;
  return true;
}

} // namespace devils_script::detail
