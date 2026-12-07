#include "devils_script/container.h"
#include "devils_script/prng.h"
#include "packet_block.h"
#include "profile_run.h"

#include <bit>
#include <format>
#include <algorithm>
#include <exception>
#include <string>
#include "devils_script/context.h"
#include <iostream>
#include <utility>

// Executes compiled scripts and implements description and disassembly.
//
// Root execution starts with an empty operand stack. Nested calls reuse the caller's context
// with shifted frame bases, so the same entry check validates their available storage. A command
// can change the program counter, and the dispatcher increments it after the handler returns.
//
// Independent batches group contexts at the start of a prepared column region, which keeps its
// intermediate values in columns until the exit; between regions each context runs on its own. Each group's mask describes the contexts that reached it. Error reporting
// still follows the input order, including when a later row reaches its failure first.
//
// Description walks a copy of the context and samples values at the command indices recorded
// by the compiler. It evaluates arguments while skipping effects. Void iterator effects own
// callback ranges that must also be skipped. Disassembly recovers names from the opcode table
// and the innermost producing description node. The callback view runs a command range on the
// caller's context and derives a reproducible roll stream for each invocation.

namespace devils_script {
namespace {
struct current_script_guard {
  context* ctx;
  const script_container* previous;
  current_script_guard(context* ctx, const script_container* script) : ctx(ctx), previous(ctx->current_script) { ctx->current_script = script; }
  ~current_script_guard() { ctx->current_script = previous; }
};
}

script_container::command::command() noexcept : fp(nullptr), arg(0) {}
script_container::command::command(function_t fp, bool arg) noexcept : fp(fp), arg(arg) {}
script_container::command::command(function_t fp, double arg) noexcept : fp(fp), arg(std::bit_cast<int64_t>(arg)) {}
script_container::command::command(function_t fp, int64_t arg) noexcept : fp(fp), arg(arg) {}

script_container::script_container() noexcept : prng_state(0x9e3779b97f4a7c15ULL) {}

container::container() noexcept = default;

namespace {
void prepare_execution(const script_container& script, context* ctx) {
  // A running context belongs to its script; nested runs go through `execute`, which sets up a frame
  // and announces the entry.
  const bool nested_entry = ctx->entering_script == &script;
  ctx->entering_script = nullptr;
  if (ctx->current_script != nullptr && !nested_entry)
    throw std::logic_error(std::format("context is already running script '{}'; run '{}' on another context or call it through 'execute'",
                                       ctx->current_script->get_name(), script.get_name()));
  // Check capacity against the current frame bases before running commands.
  if (ctx->frame_base + script.max_stack > ctx->stack._data.size())
    script.error_at(ctx, std::format("context operand stack too small: needs {} slots at frame base {}, but the context provides only {}", script.max_stack, ctx->frame_base, ctx->stack._data.size()));
  if (ctx->saved_base + script.max_saved > ctx->saved_stack._data.size())
    script.error_at(ctx, std::format("context saved-value stack too small: needs {} slots at base {}, but the context provides only {}", script.max_saved, ctx->saved_base, ctx->saved_stack._data.size()));
  if (!script.lists.empty() && ctx->list_base + script.lists.size() > ctx->lists.size())
    script.error_at(ctx, std::format("context has {} lists at base {}, but the script uses {}; call create_lists() first", ctx->lists.size(), ctx->list_base, script.lists.size()));
  if (!script.lists.empty() && ctx->list_types.size() != ctx->lists.size())
    ctx->list_types.resize(ctx->lists.size());

  // Reset root frames at entry. Nested frames are already initialized by the caller.
  if (ctx->current_script == nullptr) {
    ctx->current_index = 0;
    ctx->stack.resize(0);
    ctx->callback_calls = 0;   // so a run repeated in the same frame repeats its rolls
  }
}

void execute_command(const script_container::command& cmd, context* ctx, const script_container* script) {
  std::invoke(cmd.fp, cmd.arg, ctx, script);
  // Jumps and callbacks assign current_index themselves, using the VM's target-minus-one convention.
  ++ctx->current_index;
}
} // namespace

void script_container::process(context* ctx) const {
  prepare_execution(*this, ctx);
  current_script_guard guard(ctx, this);
  while (ctx->current_index < cmds.size()) {
    execute_command(cmds[ctx->current_index], ctx, this);
  }
}

void detail::process_profiled(const script_container& script, context* ctx) {
  prepare_execution(script, ctx);
  current_script_guard guard(ctx, &script);
  run_script_profiled(script, ctx);
}

void script_container::prepare_batch_regions(const std::span<const detail::batch_fold_binding> registered) {
  std::vector<const detail::column_fold*> folds(cmds.size());
  for (size_t i = 0; i < cmds.size(); ++i) {
    const auto fp = cmds[i].fp;
    const auto it = std::find_if(registered.begin(), registered.end(), [fp](const auto& b) { return b.scalar == fp; });
    folds[i] = it != registered.end() ? it->fold : detail::find_column_fold(fp);
  }
  auto blocks = detail::prepare_packet_blocks(*this, folds);
  std::vector<uint8_t> sync(cmds.size(), 0);
  if (blocks) for (const auto& block : blocks->blocks) sync[block.begin] = 1;
  packet_blocks = std::move(blocks);
  packet_sync = std::move(sync);
}

bool script_container::has_batch_region(const size_t index) const noexcept {
  return detail::find_packet_block(packet_blocks.get(), *this, index) != nullptr;
}

batch_workspace::batch_workspace() noexcept = default;
batch_workspace::~batch_workspace() = default;
batch_workspace::batch_workspace(batch_workspace&& other) noexcept
  : storage(std::move(other.storage)), capacity(std::exchange(other.capacity, 0)), busy(false) {}
batch_workspace& batch_workspace::operator=(batch_workspace&& other) noexcept {
  storage = std::move(other.storage);
  capacity = std::exchange(other.capacity, 0);
  return *this;
}
size_t batch_workspace::bytes() const noexcept { return capacity * sizeof(detail::packet_column); }
void batch_workspace::release() noexcept {
  if (busy) return;   // a running batch still uses it
  storage.reset();
  capacity = 0;
}

void script_container::process_batch(std::span<context* const> contexts, const batch_order order, batch_workspace* workspace) const {
  run_batch(*this, contexts, order, nullptr, workspace);
}

void script_container::process_batch(std::span<context* const> contexts, std::span<const batch_input> inputs, const batch_order order,
                                     batch_workspace* workspace) const {
  for (size_t i = 0; i < inputs.size(); ++i) {
    const auto& in = inputs[i];
    if (in.slot >= saved.size()) throw std::invalid_argument(std::format("batch input #{} binds saved slot {}, the script has {}", i, in.slot, saved.size()));
    const size_t row_count = in.values != nullptr ? in.count : 0;
    if (in.has_rows() && row_count < contexts.size())
      throw std::invalid_argument(std::format("batch input #{} has {} values for {} contexts", i, row_count, contexts.size()));
    for (size_t j = 0; j < i; ++j) {
      if (inputs[j].slot == in.slot) throw std::invalid_argument(std::format("saved slot {} is bound twice", in.slot));
    }
  }
  for (const auto* ctx : contexts) {
    for (const auto& in : inputs) {
      if (ctx != nullptr && (ctx->saved_base >= ctx->saved_stack.size() || in.slot >= ctx->saved_stack.size() - ctx->saved_base))
        throw std::invalid_argument(std::format("saved slot {} is outside a context's saved stack", in.slot));
    }
  }
  detail::batch_binding binding{inputs, {}};
  run_batch(*this, contexts, order, inputs.empty() ? nullptr : &binding, workspace);
}

void script_container::run_batch(const script_container& self, std::span<context* const> contexts, const batch_order order, detail::batch_binding* bound,
                                 batch_workspace* workspace) {
  const auto& cmds = self.cmds;
  const auto& packet_blocks = self.packet_blocks;
  const auto& packet_sync = self.packet_sync;
  const auto* const this_script = &self;
  const auto run_one = [&](context* ctx, const size_t row) {
    if (bound != nullptr) bound->write(ctx, row);
    self.process(ctx);
  };
  for (const auto* ctx : contexts) {
    if (ctx == nullptr || ctx->current_script != nullptr) {
      throw std::invalid_argument("process_batch requires non-null, inactive root contexts");
    }
  }
  if (order == batch_order::ordered || contexts.size() <= 1) {
    for (size_t row = 0; row < contexts.size(); ++row) run_one(contexts[row], row);
    return;
  }
  if (contexts.size() > max_independent_batch_size) {
    throw std::invalid_argument(std::format("independent batch has {} contexts, limit is {}", contexts.size(), max_independent_batch_size));
  }
  // Distinct contexts in one pass: mark each as running this script; a context met twice is already
  // marked. Every mark is undone before anything else happens.
  {
    size_t marked = 0;
    bool duplicate = false;
    for (; marked < contexts.size(); ++marked) {
      if (contexts[marked]->current_script == this_script) { duplicate = true; break; }
      contexts[marked]->current_script = this_script;
    }
    for (size_t i = 0; i < marked; ++i) contexts[i]->current_script = nullptr;
    if (duplicate) throw std::invalid_argument("independent batch requires a distinct context for every row");
  }
  // Without a column region nothing is grouped, so this is the ordered loop (same error semantics).
  if (!packet_blocks) {
    for (size_t row = 0; row < contexts.size(); ++row) run_one(contexts[row], row);
    return;
  }

  struct root_frames {
    std::span<context* const> contexts;
    size_t count = 0;
    ~root_frames() {
      for (auto* ctx : contexts.first(count)) {
        ctx->current_script = nullptr;
      }
    }
  } frames{contexts};

  std::exception_ptr failure;
  for (auto* ctx : contexts) {
    try {
      prepare_execution(self, ctx);
      ctx->current_script = this_script;
      ++frames.count;
    } catch (...) {
      failure = std::current_exception();
      break;
    }
  }

  detail::packet_scratch scratch(workspace);
  // Schedule the contexts at the lowest pending program counter.
  auto active = contexts.first(frames.count);
  for (;;) {
    size_t next = cmds.size();
    detail::packet_mask ready;
    for (size_t lane = 0; lane < active.size(); ++lane) {
      const auto pc = active[lane]->current_index;
      if (pc < next) {
        next = pc;
        ready.reset();
      }
      if (pc == next && pc < cmds.size()) {
        ready.set(lane);
      }
    }
    if (ready.none()) break;
    if (ready.count() > 1) {
      if (const auto* block = detail::find_packet_block(packet_blocks.get(), self, next)) {
        if (detail::run_packet_block(*block, self, active, ready, bound, scratch.get(*packet_blocks))) continue;
      }
    }
    // No column work here: each ready lane runs on its own up to the next region start or its end.
    const auto is_sync = [&packet_sync](const size_t pc) { return pc < packet_sync.size() && packet_sync[pc] != 0; };
    const auto& cmd = cmds[next];
    for (size_t lane = 0; lane < active.size(); ++lane) {
      if (!ready.test(lane)) continue;
      try {
        auto* ctx = active[lane];
        if (bound != nullptr) bound->materialize(ctx, lane);
        execute_command(cmd, ctx, this_script);
        while (ctx->current_index < cmds.size() && !is_sync(ctx->current_index)) execute_command(cmds[ctx->current_index], ctx, this_script);
      } catch (...) {
        // Finish lower-index rows before reporting the first input-order error.
        failure = std::current_exception();
        active = active.first(lane);
        break;
      }
    }
  }
  if (failure) std::rethrow_exception(failure);
}

void script_container::shrink_to_fit() {
  cmds.shrink_to_fit();
  locs.shrink_to_fit();
  args.shrink_to_fit();
  saved.shrink_to_fit();
  lists.shrink_to_fit();
  types.shrink_to_fit();
  conversions.shrink_to_fit();
  packet_sync.shrink_to_fit();
  string_pool.shrink_to_fit();
}

script_container container::strip_description() const& {
  return static_cast<const script_container&>(*this);
}

script_container container::strip_description() && {
  return std::move(static_cast<script_container&>(*this));
}

void container::shrink_to_fit() {
  script_container::shrink_to_fit();
  cmd_node.shrink_to_fit();
  block_descs.shrink_to_fit();
  description_cmd_index_offsets.shrink_to_fit();
  description_cmd_index_nodes.shrink_to_fit();
}

void shrink_to_fit(std::span<script_container> scripts) {
  for (auto& script : scripts) script.shrink_to_fit();
}

void shrink_to_fit(std::span<container> scripts) {
  for (auto& script : scripts) script.shrink_to_fit();
}

void container::make_table(context* ctx, std::vector<std::tuple<any_stack, any_stack>>& table) const {
  table.assign(block_descs.size(), {});
  describe(ctx, [&](const description_entry& entry) {
    table[entry.node] = std::make_tuple(entry.value, entry.scope);
  });
}

void container::make_table(context* ctx, node_view& viewer) const {
  make_table(ctx, viewer.table);
}

void container::build_description_index() {
  // Give unstamped instructions a source-location entry.
  if (locs.size() < cmds.size()) locs.resize(cmds.size(), src_loc{ 0, 0 });

  // Find the innermost description node enclosing each command.
  cmd_node.assign(cmds.size(), SIZE_MAX);
  std::vector<size_t> best_span(cmds.size(), SIZE_MAX);
  for (size_t node = 0; node < block_descs.size(); ++node) {
    const auto& bd = block_descs[node];
    if (bd.cmd_start > bd.cmd_index) continue;
    const size_t span = bd.cmd_index - bd.cmd_start;
    for (size_t i = bd.cmd_start; i <= bd.cmd_index && i < cmds.size(); ++i)
      if (span < best_span[i]) { best_span[i] = span; cmd_node[i] = node; }
  }

  description_cmd_index_offsets.assign(cmds.size() + 1, 0);
  description_cmd_index_nodes.clear();

  for (size_t node = 0; node < block_descs.size(); ++node) {
    const auto& bd = block_descs[node];
    if (bd.cmd_start >= cmds.size()) continue;
    if (bd.cmd_start == bd.cmd_index) continue;
    description_cmd_index_offsets[bd.cmd_start + 1] += 1;
  }

  for (size_t i = 1; i < description_cmd_index_offsets.size(); ++i)
    description_cmd_index_offsets[i] += description_cmd_index_offsets[i - 1];

  description_cmd_index_nodes.resize(description_cmd_index_offsets.back());
  auto cursor = description_cmd_index_offsets;
  for (size_t node = 0; node < block_descs.size(); ++node) {
    const auto& bd = block_descs[node];
    if (bd.cmd_start >= cmds.size()) continue;
    if (bd.cmd_start == bd.cmd_index) continue;
    description_cmd_index_nodes[cursor[bd.cmd_start]++] = node;
  }
}

void container::describe(context* ctx, const description_callback_t& fn) const {
  struct eval_entry {
    bool visited = false;
    bool has_value = false;
    any_stack value;
    any_stack scope;
    std::string error;
  };

  std::vector<eval_entry> table(block_descs.size());
  // A top-level run on a private copy with a clean frame, and the list slots and stack room the script
  // needs, whatever state the caller's context is in.
  context work = *ctx;
  work.profile = nullptr;
  work.current_script = this;
  work.current_index = 0;
  work.frame_base = work.arg_base = work.saved_base = work.list_base = 0;
  work.execute_depth = 0;
  work.callback_calls = 0;
  work.stack.resize(0);
  if (work.stack._data.size() < max_stack) { work.stack._data.resize(max_stack); work.stack._types.resize(max_stack); }
  if (work.saved_stack._data.size() < max_saved) {
    work.saved_stack._data.resize(max_saved);
    work.saved_stack._types.resize(max_saved);
    work.saved_stack._size = max_saved;
  }
  work.lists.reserve(std::max(max_lists, lists.size()));
  if (work.lists.size() < lists.size()) work.lists.resize(lists.size());
  work.list_types.resize(work.lists.size());
  work.describing = true;
  bool stopped = false;

  // The iterator opcode precedes its embedded callback sections.
  const auto is_effect_iterator = [&](const size_t i, const block_description& bd) {
    return i == bd.cmd_start && bd.cmd_index > i && i + 1 < cmds.size() && find_basicf_by_fp(cmds[i + 1].fp) == basicf::jump &&
           cmds[i + 1].arg > int64_t(i + 1) && cmds[i + 1].arg <= int64_t(bd.cmd_index) + 1;
  };

  // Evaluate argument commands even for a node whose effect is skipped.
  const auto cmd_is_effect = [&](const size_t i) {
    const size_t n = i < cmd_node.size() ? cmd_node[i] : SIZE_MAX;
    if (n == SIZE_MAX || !block_descs[n].effect) return false;
    const auto& bd = block_descs[n];
    if (bd.cmd_index == i) return true;
    return is_effect_iterator(i, bd);
  };
  // Resume past the skipped command or the entire iterator body.
  const auto skip_effect = [&](const size_t i) -> size_t {
    const auto& bd = block_descs[cmd_node[i]];
    return is_effect_iterator(i, bd) ? bd.cmd_index + 1 : i + 1;
  };

  size_t counter = 0;
  for (size_t i = 0; i < cmds.size(); ++i) {
    const bool reached = !stopped && i >= work.current_index;
    bool ok = reached;
    std::string error;

    if (reached && !cmd_is_effect(i)) {
      context before = work;
      try {
        const auto& cmd = cmds[i];
        std::invoke(cmd.fp, cmd.arg, &work, this);
        work.current_index += 1;
      } catch (const std::exception& e) {
        // Further instructions would read a stack missing this command's result.
        ok = false;
        error = e.what();
        work = std::move(before);
        stopped = true;
      } catch (...) {
        ok = false;
        error = "unknown evaluation error";
        work = std::move(before);
        stopped = true;
      }
      if (stopped) {
        // Values sampled at the beginning of an unfinished parent are not its result.
        for (size_t n = 0; n < table.size(); ++n) {
          if (block_descs[n].cmd_index >= i) {
            table[n].has_value = false;
            table[n].error = error;
          }
        }
      }
    } else if (reached) {
      work.current_index = skip_effect(i);
    }

    const auto record = [&](const size_t node) {
      auto& entry = table[node];
      if (entry.has_value) return;
      entry.visited = reached;
      if (ok && reached && !cmd_is_effect(i) && work.stack.size() > 0) {
        entry.has_value = true;
        entry.value = work.stack.get<any_stack>();
        const auto si = block_descs[node].scope_index;
        if (si >= 0 && !work.stack.invalid(si)) entry.scope = work.stack.get<any_stack>(si);
      } else if (!error.empty()) {
        entry.error = error;
      }
    };

    // Command name for matching: basic ops from the fp, user functions from the producing node.
    const auto cmd_name = [&](const size_t k) -> std::string_view {
      const basicf bf = find_basicf_by_fp(cmds[k].fp);
      if (bf != basicf::invalid) return to_string(bf);
      return k < cmd_node.size() && cmd_node[k] != SIZE_MAX ? get_string(block_descs[cmd_node[k]].name) : std::string_view();
    };

    if (description_cmd_index_offsets.size() == cmds.size() + 1) {
      for (size_t offset = description_cmd_index_offsets[i]; offset < description_cmd_index_offsets[i + 1]; ++offset) {
        const size_t node = description_cmd_index_nodes[offset];
        if (get_string(block_descs[node].name) != cmd_name(i)) continue;
        record(node);
      }
    } else {
      for (size_t node = 0; node < block_descs.size(); ++node) {
        const auto& bd = block_descs[node];
        if (bd.cmd_start != i || bd.cmd_start == bd.cmd_index) continue;
        if (get_string(bd.name) != cmd_name(i)) continue;
        record(node);
      }
    }

    while (counter < block_descs.size() && i == block_descs[counter].cmd_index) {
      record(counter);
      counter += 1;
    }
  }

  const auto traverse = [&](const auto& self, const size_t offset, const size_t nest_level) -> bool {
    const auto& desc = block_descs[offset];
    const auto& val = table[offset];

    const auto state = desc.placeholder
      ? description_value_state::placeholder
      : (val.has_value ? description_value_state::value : description_value_state::unavailable);

    description_entry entry{
      offset,
      get_string(desc.name),
      get_string(desc.custom_description),
      nest_level,
      desc.kind,
      state,
      val.value,
      val.scope,
      val.error
    };

    std::invoke(fn, entry);
    if (!entry.custom_description.empty()) return true;

    const size_t stack_start = offset >= desc.size ? offset - desc.size + 1 : 0;
    std::vector<size_t> children;
    size_t child_offset = 1;
    while (child_offset < desc.size) {
      const size_t child = offset - child_offset;
      if (child < stack_start) break;
      children.push_back(child);
      child_offset += block_descs[child].size;
    }

    std::reverse(children.begin(), children.end());
    for (const size_t child : children) self(self, child, nest_level + 1);
    return true;
  };

  if (!block_descs.empty()) traverse(traverse, block_descs.size() - 1, 0);
}

std::string_view script_container::get_string(const size_t start, const size_t count) const {
  if (count == SIZE_MAX) return to_string(static_cast<basicf>(start));

  if (start + count > string_pool.size()) return std::string_view();
  return std::string_view(string_pool).substr(start, count);
}

std::string_view script_container::get_string(const string_ref& str) const {
  if (str.count == SIZE_MAX) return to_string(static_cast<basicf>(str.start));
  return get_string(str.start, str.count);
}

std::string_view script_container::get_name() const {
  return get_string(name);
}

void script_container::note_conversion(const function_t fp, const std::string_view from, const std::string_view to) {
  if (find_conversion(fp) == nullptr) conversions.push_back(conversion_info{ fp, from, to });
}

const script_container::conversion_info* script_container::find_conversion(const function_t fp) const noexcept {
  for (const auto& c : conversions) if (c.fp == fp) return &c;
  return nullptr;
}

script_container::src_loc script_container::loc_at(const context* ctx) const {
  const size_t i = ctx->current_index;
  return i < locs.size() ? locs[i] : src_loc{ 0, 0 };
}

void script_container::error_at(const context* ctx, const std::string_view& msg) const {
  const src_loc loc = loc_at(ctx);
  throw std::runtime_error(std::format("script '{}' @ {}:{}: {}", get_name(), loc.line, loc.column, msg));
}

std::string_view container::get_command_name(const size_t index) const {
  // Resolve basic handlers directly and named calls through their description node.
  if (index >= cmds.size()) return std::string_view();
  const basicf bf = find_basicf_by_fp(cmds[index].fp);
  if (bf != basicf::invalid) return to_string(bf);
  return index < cmd_node.size() && cmd_node[index] != SIZE_MAX ? get_string(block_descs[cmd_node[index]].name) : std::string_view();
}

std::string disassemble(const container& scr) {
  std::string out;
  for (size_t i = 0; i < scr.cmds.size(); ++i) {
    const int64_t arg = scr.cmds[i].arg;

    const basicf op = find_basicf_by_fp(scr.cmds[i].fp);
    if (op == basicf::invalid) {
      if (const auto* conv = scr.find_conversion(scr.cmds[i].fp); conv != nullptr) {
        out += std::format("{:>3}: convert {} -> {}\n", i, conv->from, conv->to);
        continue;
      }
    }
    std::string_view name;
    if (op != basicf::invalid) name = to_string(op);
    else if (i < scr.cmd_node.size() && scr.cmd_node[i] != SIZE_MAX) name = scr.get_string(scr.block_descs[scr.cmd_node[i]].name);

    std::string argstr;
    switch (op) {
      case basicf::jump: case basicf::condjump: case basicf::condjump_get:
      case basicf::condjumpt_get: case basicf::andjump: case basicf::orjump:
        argstr = std::format(" -> {}", arg); break;
      case basicf::pushvalue:
        argstr = std::format(" {}", unpack_float(arg)); break;
      case basicf::pushbool:
        argstr = std::format(" {}", arg != 0 ? "true" : "false"); break;
      default:
        if (arg != 0) argstr = std::format(" {}", arg);
        break;
    }

    out += std::format("{:>3}: {}{}\n", i, name, argstr);
  }
  return out;
}

size_t script_container::find_arg(const std::string_view& name) const {
  size_t i = 0;
  for (; i < args.size() && get_string(args[i].name) != name; ++i) {}
  return i < args.size() ? i : SIZE_MAX;
}

std::string_view script_container::get_arg_name(const size_t index) const {
  if (index >= args.size()) return std::string_view();
  return get_string(args[index].name);
}

size_t script_container::find_saved(const std::string_view& name) const {
  size_t i = 0;
  for (; i < saved.size() && get_string(saved[i].name) != name; ++i) {}
  return i < saved.size() ? i : SIZE_MAX;
}

std::string_view script_container::get_saved_name(const size_t index) const {
  if (index >= saved.size()) return std::string_view();
  return get_string(saved[index].name);
}

size_t script_container::find_list(const std::string_view& name) const {
  size_t i = 0;
  for (; i < lists.size() && get_string(lists[i].name) != name; ++i) {}
  return i < lists.size() ? i : SIZE_MAX;
}

std::string_view script_container::get_list_name(const size_t index) const {
  if (index >= lists.size()) return std::string_view();
  return get_string(lists[index].name);
}

container_view::container_view(const script_container* scr, const size_t start, const size_t end) noexcept :
  scr(scr), start(start), end(end)
{}

void container_view::process(context* ctx) const {
  current_script_guard guard(ctx, scr);
  // Derive a roll stream for this callback and restore the caller's state on exit.
  struct frame_state_guard {
    context* ctx;
    uint64_t state;
    ~frame_state_guard() { ctx->prng_state = state; }
  } frame_state{ ctx, ctx->prng_state };
  ctx->prng_state = prng::mix(frame_state.state, ++ctx->callback_calls);
  if (ctx->profile != nullptr) [[unlikely]] {
    ctx->current_index = start;
    return detail::run_profiled(*scr, ctx, end);
  }
  for (ctx->current_index = start; ctx->current_index < end; ++ctx->current_index) {
    const auto& cmd = scr->cmds[ctx->current_index];
    std::invoke(cmd.fp, cmd.arg, ctx, scr);
  }
}

std::string_view container_view::get_string(const size_t start, const size_t count) const {
  return scr->get_string(start, count);
}

bool node_view::traverse(const container* scr, const size_t offset, const size_t nest_level, const fn_t& fn) {
  const auto& d = scr->block_descs;

  const auto& [val, scope] = table[offset];
  const bool fnret = std::invoke(fn, scr->get_string(d[offset].name), scr->get_string(d[offset].custom_description), nest_level, val, scope);
  if (!fnret) return false;

  const size_t cur_stack_size = stack.size();

  size_t curoffset = 1;
  while (curoffset < d[offset].size) {
    const size_t start_index = offset - curoffset;
    stack.push_back(start_index);
    curoffset += d[offset - curoffset].size;
  }

  std::reverse(stack.begin()+cur_stack_size, stack.end());

  bool ret = true;
  const size_t size_part = stack.size();
  for (size_t i = cur_stack_size; i < size_part; ++i) {
    const auto& newoffset = stack[i];
    ret = traverse(scr, newoffset, nest_level+1, fn);
  }

  stack.resize(cur_stack_size);

  return ret;
}

bool node_view::traverse(const container* scr, const fn_t& fn) {
  // An empty container has no root node.
  if (scr->block_descs.empty()) return true;
  if (table.size() != scr->block_descs.size())
    throw std::logic_error(std::format("node_view holds {} values for {} description nodes; call container::make_table first", table.size(), scr->block_descs.size()));
  const auto ret = traverse(scr, scr->block_descs.size()-1, 0, fn);
  stack.clear();
  return ret;
}

}
