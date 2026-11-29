#pragma once

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <vector>

#include "packet_math.h"

// Straight-line column regions prepared from resolved bytecode.
//
// A region consumes the values it produces itself. The planner models the VM stack with typed
// column indices and records the values that remain live at the exit. Typed loads, constants,
// chance, and nonthrowing folds can share a region. A jump or an opaque or fallible operation
// hands control back to the instruction scheduler. A rooted script starts with `pushroot` and ends
// with an `erase` of that slot before `pushreturn`; when nothing in between reads the root, the
// region takes both in and only checks the root's type, so the whole script is one region. Public bytecode and type metadata are
// checked against the prepared plan before reuse.
//
// Execution gathers only the active rows and validates their inputs and stack capacity before
// computing or publishing. Intermediate values remain in columns until the region exits.
// The live values are written back in stack order, or directly to the return slot when the
// region ends with a return.

namespace devils_script::detail {

// Bound per-packet scratch independently of script length.
constexpr size_t packet_block_columns = 16;

enum class column_source : uint8_t { constant, argument, saved, chance, fold, result, root, drop_root };

struct column_instruction {
  script_container::command scalar;
  const column_fold* fold = nullptr;
  column_source source = column_source::constant;
  column_kind kind = column_kind::invalid;
  uint8_t dst = 0;
  std::array<uint8_t, 3> operands{};
};

struct packet_block {
  size_t begin;
  size_t peak;
  std::vector<column_instruction> code;
  std::vector<uint8_t> outputs;
};

struct packet_block_plan {
  std::vector<packet_block> blocks;
};

inline column_kind column_kind_for(const std::vector<script_container::argument_data>& fields, const int64_t slot) noexcept {
  if (slot < 0 || size_t(slot) >= fields.size()) return column_kind::invalid;
  const auto type = fields[size_t(slot)].type;
  if (type == utils::type_name<script_float_t>()) return column_kind::number;
  if (type == utils::type_name<script_int_t>()) return column_kind::integer;
  if (type == utils::type_name<bool>()) return column_kind::predicate;
  return column_kind::invalid;
}

inline std::shared_ptr<const packet_block_plan> prepare_packet_blocks(const script_container& script,
                                                                        const std::span<const column_fold* const> folds) {
  std::shared_ptr<packet_block_plan> plan;
  for (size_t begin = 0; begin < script.cmds.size();) {
    packet_block block{begin, 0, {}, {}};
    std::array<uint8_t, packet_block_columns> stack;
    size_t depth = 0;
    size_t math_count = 0;
    bool root_live = false;   // the root slot sits under the columns and is pushed by no one
    for (size_t pc = begin; pc < script.cmds.size() && block.code.size() < packet_block_columns; ++pc) {
      const auto& scalar = script.cmds[pc];
      column_instruction op{scalar};
      op.dst = uint8_t(block.code.size());
      if (scalar.fp == &pushroot && block.code.empty()) {
        op.source = column_source::root;
        root_live = true;
        block.peak = 1;
        block.code.push_back(op);
        continue;
      }
      if (scalar.fp == &erase && root_live && scalar.arg == 0) {   // pushroot comes first: the root is slot 0
        op.source = column_source::drop_root;
        root_live = false;
        block.code.push_back(op);
        continue;
      }
      if (const auto* fold = folds[pc]) {
        if (depth < fold->arity) break;
        const auto input = stack.data() + depth - fold->arity;
        bool match = true;
        for (size_t i = 0; i < fold->arity; ++i) {
          if (block.code[input[i]].kind != fold->operands[i]) match = false;
          op.operands[i] = input[i];
        }
        if (!match) break;
        depth -= fold->arity;
        op.fold = fold;
        op.source = column_source::fold;
        op.kind = fold->result;
        ++math_count;
      } else if (scalar.fp == &pushargvalue) {
        op.source = column_source::argument;
        op.kind = column_kind_for(script.args, scalar.arg);
      } else if (scalar.fp == &pushctxvalue) {
        op.source = column_source::saved;
        op.kind = column_kind_for(script.saved, scalar.arg);
      } else if (scalar.fp == &pushchance) {
        op.source = column_source::chance;
        op.kind = column_kind::number;
      } else if (scalar.fp == &pushvalue) {
        op.kind = column_kind::number;
      } else if (scalar.fp == &pushint) {
        op.kind = column_kind::integer;
      } else if (scalar.fp == &pushbool) {
        op.kind = column_kind::predicate;
      } else if (scalar.fp == &pushreturn && depth == 1) {
        op.source = column_source::result;
        op.dst = stack[--depth];
        op.kind = block.code[op.dst].kind;
        block.code.push_back(op);
        break;
      }
      if (op.kind == column_kind::invalid) break;
      stack[depth++] = op.dst;
      block.peak = std::max(block.peak, depth + size_t(root_live));
      block.code.push_back(op);
    }
    if (math_count == 0 || block.code.size() < 3 || root_live) {
      ++begin;
      continue;
    }
    begin += block.code.size();
    block.outputs.assign(stack.begin(), stack.begin() + depth);
    if (!plan) plan = std::make_shared<packet_block_plan>();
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
    if (op.source == column_source::argument && column_kind_for(script.args, scalar.arg) != op.kind) return nullptr;
    if (op.source == column_source::saved && column_kind_for(script.saved, scalar.arg) != op.kind) return nullptr;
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

inline bool run_packet_block(const packet_block& block, const script_container& script,
                             const std::span<context* const> contexts, const packet_mask& mask) {
  std::array<context*, packet_width> active;
  size_t count = 0;
  for (size_t lane = 0; lane < contexts.size(); ++lane) {
    if (!mask.test(lane)) continue;
    auto* ctx = contexts[lane];
    const auto capacity = ctx->stack._data.size();
    const auto used = ctx->stack.size();
    if (used > capacity || block.peak > capacity - used) return false;
    active[count++] = ctx;
  }
  // The root ops stand for pushroot's type check and for an erase of exactly that slot.
  for (const auto& op : block.code) {
    if (op.source == column_source::root) {
      const auto expected = script.args.empty() ? std::string_view() : script.args[0].type;
      if (!expected.empty() && !type_is_any_type(expected)) {
        for (size_t i = 0; i < count; ++i) {
          if (!same_type_name(active[i]->arg_type(int64_t(active[i]->arg_base)), expected)) return false;
        }
      }
    } else if (op.source == column_source::drop_root) {
      for (size_t i = 0; i < count; ++i) {
        if (op.scalar.arg + int64_t(active[i]->frame_base) != int64_t(active[i]->stack.size())) return false;
      }
    }
  }

  std::array<packet_column, packet_block_columns> columns;
  // Preflight inputs so malformed rows retain normal VM diagnostics and stack state.
  for (const auto& op : block.code) {
    if (op.source != column_source::argument && op.source != column_source::saved) continue;
    const bool arguments = op.source == column_source::argument;
    const bool readable = visit_column(op.kind, [&]<typename T> {
      auto& column = columns[op.dst].values<T>();
      for (size_t i = 0; i < count; ++i) {
        const auto& ctx = *active[i];
        const auto& stack = arguments ? ctx.args_stack : ctx.saved_stack;
        const auto base = arguments ? ctx.arg_base : ctx.saved_base;
        const auto slot = size_t(op.scalar.arg);
        if (base >= stack.size() || slot >= stack.size() - base || !same_type_name(stack._types[base + slot], utils::type_name<T>())) return false;
        column[i] = stack.get<T>(int64_t(base + slot));
      }
      return true;
    });
    if (!readable) return false;
  }
  for (const auto& op : block.code) {
    switch (op.source) {
      case column_source::constant:
        visit_column(op.kind, [&]<typename T> {
          std::fill_n(columns[op.dst].values<T>().begin(), count, column_constant<T>(op.scalar.arg));
        });
        break;
      case column_source::chance: {
        const auto site = std::bit_cast<uint64_t>(op.scalar.arg);
        auto& values = columns[op.dst].numbers;
        for (size_t i = 0; i < count; ++i) {
          values[i] = chance_value(active[i]->prng_state, site, script.prng_state, active[i]->random_stream);
        }
        break;
      }
      case column_source::fold: op.fold->run(columns.data(), op.operands.data(), op.dst, count); break;
      case column_source::result:
        visit_column(op.kind, [&]<typename T> {
          const auto& values = columns[op.dst].values<T>();
          for (size_t i = 0; i < count; ++i) active[i]->set_return(values[i]);
        });
        break;
      case column_source::argument:
      case column_source::saved:
      case column_source::root:
      case column_source::drop_root: break;
    }
  }
  for (const auto slot : block.outputs) {
    visit_column(block.code[slot].kind, [&]<typename T> {
      const auto& values = columns[slot].values<T>();
      for (size_t i = 0; i < count; ++i) active[i]->stack.push(values[i]);
    });
  }
  const auto end = block.begin + block.code.size();
  for (size_t i = 0; i < count; ++i) active[i]->current_index = end;
  return true;
}

} // namespace devils_script::detail
