#include "devils_script/container.h"
#include "devils_script/context.h"
#include "devils_script/prng.h"
#include "builtin_ops.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

// container::describe: evaluates every node of a script, including the ones process() would not reach.
//
// The walk follows the description tree. A node owns a range of commands; its children own parts of that
// range, and the commands between them are the node's own. Those are executed one at a time on a private
// copy of the context, and a jump of theirs tells which children the script skips. Skipped children are
// then evaluated separately, on a snapshot that is put back afterwards, and marked as not applied.
//
// A value that cannot be known is kept on the stack as a slot whose type is one of the tags below. The
// tag says why, and it travels with the slot: through scopes, saved values, arguments and lists. A
// command that would read such a slot is not executed; its result is tagged instead, which needs its
// operand count (container::calls and the opcode table). A conditional jump on an unknown value goes
// both ways: the jumped-over part is described as "unknown", the walk goes on from the target, and what
// the uncertain part writes is tagged where the paths meet.
//
// Bodies of iterators and list operations are described once, for "some element": the element is a
// tagged slot, so whatever does not depend on it has a value. The value of the iterator itself comes
// from a real run. Effects are never performed, so an effect iterator only has its body described.
//
// `execute` runs the callee for its value. When the host can supply the callee's container, its tree is
// walked inside the callee's own frame, set up by the instruction itself.

namespace devils_script {
namespace {

using applies_t = container::description_applies;
using reason_t = container::description_reason;
using state_t = container::description_value_state;
using call_info = container::call_info;

// Ordered: the cause that wins when several operands are missing.
enum class missing : uint8_t { none, absent, element, random, failed };

constexpr std::string_view missing_tags[] = { {}, "<absent>", "<per element>", "<random>", "<failed>" };

std::string_view tag_of(const missing m) noexcept { return missing_tags[size_t(m)]; }

missing missing_of(const std::string_view type) noexcept {
  for (size_t i = 1; i < std::size(missing_tags); ++i) if (type.data() == missing_tags[i].data()) return missing(i);
  return missing::none;
}

reason_t reason_of(const missing m) noexcept {
  switch (m) {
    case missing::none: return reason_t::none;
    case missing::element: return reason_t::per_element;
    case missing::random: return reason_t::random;
    default: return reason_t::depends;
  }
}

// The scopes `ctx`, `ctx:arg` and `ctx:list` are not objects of the script.
bool is_service_scope(const std::string_view type) {
  return type == utils::type_name<internal::thisctx>() || type == utils::type_name<internal::thisarg>() ||
         type == utils::type_name<internal::thisctxlist>();
}

enum class op_kind : uint8_t {
  plain,         // pops and pushes as the opcode table says
  run,           // moves slots around, tags included
  jump, branch_pop, branch_peek, branch_fold, branch_invalid, guard,
  read_saved, read_arg, read_root, store_scope, compare, chance,
  in_place, call, iterator, draw, trap,
  list_check, list_operation, execute,
  opaque         // emitted by the host, stack effect unknown
};

struct operation {
  op_kind kind;
  basicf basic;
  const call_info* call;
};

struct script_info {
  const container* scr;
  std::vector<operation> ops;
  std::vector<size_t> child_begin, children;   // children of node n: children[child_begin[n] .. child_begin[n + 1])
  std::vector<size_t> roots;

  explicit script_info(const container& scr) : scr(&scr) {
    ops.reserve(scr.cmds.size());
    for (const auto& cmd : scr.cmds) ops.push_back(classify(cmd.fp));

    const auto& nodes = scr.block_descs;
    child_begin.assign(nodes.size() + 1, 0);
    for (size_t n = 0; n < nodes.size(); ++n) child_begin[n + 1] = child_begin[n] + nodes[n].args_count;
    children.resize(child_begin.back());
    for (size_t n = 0; n < nodes.size(); ++n) {
      size_t place = child_begin[n + 1];
      for (size_t offset = 1; offset < nodes[n].size; offset += nodes[n - offset].size) children[--place] = n - offset;
    }
    for (size_t end = nodes.size(); end > 0; end -= nodes[end - 1].size) roots.push_back(end - 1);
    std::reverse(roots.begin(), roots.end());
  }

  std::span<const size_t> children_of(const size_t node) const {
    return std::span(children).subspan(child_begin[node], child_begin[node + 1] - child_begin[node]);
  }

private:
  operation classify(const function_t fp) const {
    if (fp == &jumpinvalid) return { op_kind::branch_invalid, basicf::invalid, nullptr };
    if (fp == &invalid_to_bool || fp == &invalid_to_empty_string) return { op_kind::in_place, basicf::invalid, nullptr };
    if (fp == &list_pipeline) return { op_kind::list_operation, basicf::invalid, nullptr };
    if (fp == &internal::execute_script) return { op_kind::execute, basicf::invalid, nullptr };
    if (fp == &internal::check_native_list_type) return { op_kind::list_check, basicf::invalid, nullptr };
    if (fp == &push_command_name || fp == &list_op_data || fp == &internal::list_frame_enter || fp == &internal::list_frame_exit ||
        fp == &internal::swap_bound_list || fp == &internal::writeback_arg_to_saved || fp == &internal::writeback_arg_to_arg)
      return { op_kind::run, basicf::invalid, nullptr };

    const auto basic = find_basicf_by_fp(fp);
    switch (basic) {
      case basicf::invalid: break;
      case basicf::jump: return { op_kind::jump, basic, nullptr };
      case basicf::condjump: return { op_kind::branch_pop, basic, nullptr };
      case basicf::condjump_get: case basicf::condjumpt_get: return { op_kind::branch_peek, basic, nullptr };
      case basicf::andjump: case basicf::orjump: return { op_kind::branch_fold, basic, nullptr };
      case basicf::pushctxvalue: return { op_kind::read_saved, basic, nullptr };
      case basicf::pushargvalue: return { op_kind::read_arg, basic, nullptr };
      case basicf::pushroot: return { op_kind::read_root, basic, nullptr };
      case basicf::savectxlvalue: case basicf::setarglvalue: return { op_kind::store_scope, basic, nullptr };
      case basicf::cmpeq2: case basicf::cmplesseqd2: return { op_kind::compare, basic, nullptr };
      case basicf::chance: return { op_kind::chance, basic, nullptr };
      case basicf::savectxrvalue: case basicf::setargrvalue: case basicf::pushreturn: return { op_kind::run, basic, nullptr };
      case basicf::sumsetstack: case basicf::mulsetstack: return { op_kind::opaque, basic, nullptr };
      default: return { op_kind::plain, basic, nullptr };
    }

    if (scr->find_conversion(fp) != nullptr) return { op_kind::in_place, basic, nullptr };
    for (const auto& call : scr->calls) {
      if (call.fp != fp) continue;
      switch (call.type) {
        case call_info::kind::call: return { op_kind::call, basic, &call };
        case call_info::kind::iterator: return { op_kind::iterator, basic, &call };
        case call_info::kind::guard: return { op_kind::guard, basic, &call };
        case call_info::kind::in_place: return { op_kind::in_place, basic, &call };
        case call_info::kind::draw: return { op_kind::draw, basic, &call };
        case call_info::kind::trap: return { op_kind::trap, basic, &call };
      }
    }
    return { op_kind::opaque, basic, nullptr };
  }
};

struct node_result {
  any_stack value, result, scope;
  std::string error{};
  applies_t applies = applies_t::no;
  reason_t reason = reason_t::no_value;
  state_t state = state_t::unavailable;
  std::optional<script_float_t> chance;
};

// Results for the nodes of one script, or of one callback body when it repeats an element.
struct report {
  struct nested_report { size_t node; std::unique_ptr<report> inner; };

  const script_info* info;
  size_t first;
  size_t iteration;
  std::vector<node_result> nodes;
  std::vector<nested_report> nested;

  report(const script_info& info, const size_t first, const size_t count, const size_t iteration)
    : info(&info), first(first), iteration(iteration), nodes(count) {}
  node_result& at(const size_t node) { return nodes[node - first]; }
  const node_result& at(const size_t node) const { return nodes[node - first]; }
};

// Walk state of one node: its own commands between those of its children.
struct frame {
  const script_info* info;
  report* out;
  size_t node;    // SIZE_MAX for a whole script or a callback range
  size_t floor;   // first operand slot of the node, absolute
  size_t end;
  std::span<const size_t> kids;
  applies_t applies;

  size_t next = 0;   // first child not evaluated yet
  // Commands in [uncertain_from, uncertain_until) run or not depending on a missing value.
  size_t uncertain_from = 0, uncertain_until = 0;
  missing uncertain = missing::none;
  missing lost = missing::none;   // the node's own result is unknown whatever is on the stack
  reason_t reason = reason_t::none;
  std::string error{};
  bool opened = false;
  any_stack object{};

  const container& script() const { return *info->scr; }
};

struct snapshot {
  std::vector<stack_element> stack, saved, args;
  std::vector<std::string_view> stack_types, saved_types, args_types, list_types;
  std::vector<std::vector<stack_element>> lists;
  uint64_t prng_state, callback_calls;
};

}  // namespace

struct detail::describer {
  // Callbacks reported by the command being executed.
  struct running_callbacks {
    const frame* owner;
    size_t pc;
    std::vector<size_t> started;   // first command of every callback made
  };

  context work;
  const container::describe_options& options;
  size_t saved_count;
  std::unordered_map<const container*, std::unique_ptr<script_info>> infos;

  bool dead = false;                  // the script has thrown: nothing after that point applies
  missing filler = missing::absent;   // stands for slots that skipped commands would have pushed
  std::string failure;                // the latest error, repeated by the nodes that depend on it
  running_callbacks* running = nullptr;
  size_t raw_depth = 0;               // callbacks running without a walk
  bool each_rolls = false;            // inside a body described once: every element makes rolls of its own
  struct callee_entry { const container* script; const frame* caller; size_t pc; };
  std::optional<callee_entry> entering;
  std::vector<const container*> chain;

  static constexpr size_t npos = SIZE_MAX;

  describer(const context& ctx, const container& scr, const container::describe_options& options) : work(ctx), options(options), saved_count(scr.max_saved) {
    // A top-level run with a clean frame, and the list slots and stack room the script needs, whatever
    // state the caller's context is in.
    work.profile = nullptr;
    work.current_script = &scr;
    work.entering_script = nullptr;
    work.current_index = 0;
    work.frame_base = work.arg_base = work.saved_base = work.list_base = 0;
    work.execute_depth = 0;
    work.callback_calls = 0;
    work.stack.resize(0);
    if (work.stack._data.size() < scr.max_stack) { work.stack._data.resize(scr.max_stack); work.stack._types.resize(scr.max_stack); }
    if (work.saved_stack._data.size() < scr.max_saved) {
      work.saved_stack._data.resize(scr.max_saved);
      work.saved_stack._types.resize(scr.max_saved);
      work.saved_stack._size = scr.max_saved;
    }
    work.lists.reserve(std::max(scr.max_lists, scr.lists.size()));
    if (work.lists.size() < scr.lists.size()) work.lists.resize(scr.lists.size());
    work.list_types.reserve(work.lists.capacity());
    work.list_types.resize(work.lists.size());
    work.describing = true;
    work.describer = this;
  }

  const script_info& info_of(const container& scr) {
    auto& info = infos[&scr];
    if (!info) info = std::make_unique<script_info>(scr);
    return *info;
  }

  // --- operand stack ----------------------------------------------------------

  size_t size() const { return work.stack._size; }
  missing missing_at(const size_t slot) const { return slot < size() ? missing_of(work.stack._types[slot]) : missing::absent; }

  missing top_missing(const size_t count) const {
    missing m = missing::none;
    for (size_t i = size() - std::min(count, size()); i < size(); ++i) m = std::max(m, missing_at(i));
    return m;
  }

  // The slots stay above the node's own floor even if the walk has lost count of them.
  void drop(const frame& f, const size_t count) {
    if (size() > f.floor) work.stack._size = std::max(f.floor, size() - std::min(count, size()));
  }

  void push(const missing m) {
    stack_element el;
    el.invalidate();
    work.stack.push(tag_of(m), el);
  }

  void set_size(const size_t target) {
    if (size() > target) work.stack._size = target;
    while (size() < target) push(filler);
  }

  // --- snapshots --------------------------------------------------------------

  snapshot save() const {
    snapshot s;
    s.stack.assign(work.stack._data.begin(), work.stack._data.begin() + ptrdiff_t(size()));
    s.stack_types.assign(work.stack._types.begin(), work.stack._types.begin() + ptrdiff_t(size()));
    s.saved.assign(work.saved_stack._data.begin(), work.saved_stack._data.begin() + ptrdiff_t(saved_count));
    s.saved_types.assign(work.saved_stack._types.begin(), work.saved_stack._types.begin() + ptrdiff_t(saved_count));
    s.args = work.args_stack._data;
    s.args_types = work.args_stack._types;
    s.lists = work.lists;
    s.list_types = work.list_types;
    s.prng_state = work.prng_state;
    s.callback_calls = work.callback_calls;
    return s;
  }

  void restore_stack(const snapshot& s) {
    std::copy(s.stack.begin(), s.stack.end(), work.stack._data.begin());
    std::copy(s.stack_types.begin(), s.stack_types.end(), work.stack._types.begin());
    work.stack._size = s.stack.size();
  }

  void restore(const snapshot& s) {
    restore_stack(s);
    std::copy(s.saved.begin(), s.saved.end(), work.saved_stack._data.begin());
    std::copy(s.saved_types.begin(), s.saved_types.end(), work.saved_stack._types.begin());
    work.args_stack._data = s.args;
    work.args_stack._types = s.args_types;
    work.lists.resize(s.lists.size());   // keeps the reserved storage
    for (size_t i = 0; i < s.lists.size(); ++i) work.lists[i] = s.lists[i];
    work.list_types = s.list_types;
    work.prng_state = s.prng_state;
    work.callback_calls = s.callback_calls;
  }

  void lose_list(const size_t slot, const missing m) {
    if (slot >= work.lists.size()) return;
    work.lists[slot].clear();
    work.list_types[slot] = tag_of(m);
  }

  // Tags everything the commands [from, to) may have written.
  void lose_writes(const frame& f, const size_t from, const size_t to, const missing m) {
    const auto& cmds = f.script().cmds;
    const auto lose = [m](context::stack_t& slots, const size_t slot) {
      if (slot >= slots._types.size()) return;
      slots._types[slot] = tag_of(m);
      slots._data[slot].invalidate();
    };
    size_t checked_list = npos;
    for (size_t i = from; i < to; ++i) {
      const auto& op = f.info->ops[i];
      const auto fp = cmds[i].fp;
      const auto [low, high] = unpack2(cmds[i].arg);
      if (op.basic == basicf::savectxrvalue) lose(work.saved_stack, work.saved_base + size_t(cmds[i].arg));
      else if (op.basic == basicf::setargrvalue) lose(work.args_stack, work.arg_base + size_t(cmds[i].arg));
      else if (op.basic == basicf::savectxlvalue || fp == &internal::writeback_arg_to_saved) lose(work.saved_stack, work.saved_base + size_t(high));
      else if (op.basic == basicf::setarglvalue || fp == &internal::writeback_arg_to_arg) lose(work.args_stack, work.arg_base + size_t(high));
      else if (fp == &internal::swap_bound_list) lose_list(work.list_base + size_t(high), m);
      else if (op.kind == op_kind::list_check) checked_list = work.list_base + size_t(low);
      else if (op.kind == op_kind::call && op.call->list && !op.call->pushes) lose_list(checked_list, m);
      else if (op.kind == op_kind::list_operation && changes_list(container::list_pipeline_kind(low))) lose_list(work.list_base + size_t(high), m);
    }
  }

  static bool changes_list(const container::list_pipeline_kind kind) {
    using k = container::list_pipeline_kind;
    return kind == k::add_to || kind == k::clear || kind == k::filter || kind == k::map;
  }

  missing roll_missing() const { return !options.reveal_random ? missing::random : each_rolls ? missing::element : missing::none; }

  // Whether commands about to run without a walk would read a missing value or, unless it is to be
  // revealed, make a roll.
  missing missing_in(const frame& f, const size_t from, const size_t to) {
    const auto& cmds = f.script().cmds;
    missing m = missing::none;
    std::vector<size_t> written;
    const auto outer_slot = [&](const int64_t slot) {
      const size_t at = work.frame_base + size_t(slot);
      if (at < size()) m = std::max(m, missing_at(at));
    };
    const auto list = [&](const int32_t slot) {
      const size_t at = work.list_base + size_t(slot);
      if (at < work.list_types.size()) m = std::max(m, missing_of(work.list_types[at]));
    };
    for (size_t i = from; i < to; ++i) {
      const auto& op = f.info->ops[i];
      const int64_t arg = cmds[i].arg;
      const auto [low, high] = unpack2(arg);
      switch (op.kind) {
        case op_kind::call: case op_kind::iterator: if (op.call->scoped) outer_slot(arg); break;
        case op_kind::plain: if (op.basic == basicf::pushthis || op.basic == basicf::pushprev) outer_slot(arg); break;
        case op_kind::store_scope: outer_slot(low); break;
        case op_kind::read_saved:
          if (std::find(written.begin(), written.end(), size_t(arg)) == written.end())
            m = std::max(m, missing_of(work.saved_type(arg + int64_t(work.saved_base))));
          break;
        case op_kind::read_arg: m = std::max(m, missing_of(work.arg_type(arg + int64_t(work.arg_base)))); break;
        case op_kind::read_root: m = std::max(m, missing_of(work.arg_type(int64_t(work.arg_base)))); break;
        case op_kind::chance: m = std::max(m, roll_missing()); break;
        case op_kind::list_operation: list(high); break;
        case op_kind::list_check: list(low); break;
        case op_kind::execute: m = std::max(m, rolls(callee_of(cmds[i]))); break;
        case op_kind::run:
          if (op.basic == basicf::savectxrvalue) written.push_back(size_t(arg));
          else if (cmds[i].fp == &internal::swap_bound_list) list(high);
          break;
        default: break;
      }
    }
    return m;
  }

  static const script_container& callee_of(const script_container::command& cmd) {
    return *reinterpret_cast<const script_container*>(static_cast<intptr_t>(cmd.arg));
  }

  missing rolls(const script_container& scr) const {
    if (roll_missing() == missing::none) return missing::none;
    std::vector<const script_container*> scripts{ &scr };
    for (size_t i = 0; i < scripts.size(); ++i) {
      for (const auto& cmd : scripts[i]->cmds) {
        if (cmd.fp == &pushchance) return roll_missing();
        if (cmd.fp != &internal::execute_script) continue;
        const auto* callee = &callee_of(cmd);
        if (std::find(scripts.begin(), scripts.end(), callee) == scripts.end()) scripts.push_back(callee);
      }
    }
    return missing::none;
  }

  // --- the walk ---------------------------------------------------------------

  applies_t applies_at(const frame& f, const size_t pc) const {
    if (dead) return applies_t::no;
    return pc < f.uncertain_until ? std::min(f.applies, applies_t::unknown) : f.applies;
  }

  // A child whose scope is the node's own first slot runs inside an object the node has opened.
  void note_object(frame& f, const container::block_description& child) {
    if (f.opened || f.node == npos || child.scope_index < 0) return;
    const size_t slot = work.frame_base + size_t(child.scope_index);
    if (slot != f.floor || slot >= size() || is_service_scope(work.stack._types[slot])) return;
    f.object = work.stack.get<any_stack>(int64_t(slot));
    f.opened = true;
  }

  void walk(frame& f, size_t pc) {
    const auto& nodes = f.script().block_descs;
    for (;;) {
      if (f.uncertain_until != 0 && pc >= f.uncertain_until) {
        lose_writes(f, f.uncertain_from, f.uncertain_until, f.uncertain);
        f.uncertain_until = 0;
      }
      if (f.next < f.kids.size() && nodes[f.kids[f.next]].cmd_start <= pc) {
        const size_t kid = f.kids[f.next++];
        note_object(f, nodes[kid]);
        evaluate(*f.out, kid, applies_at(f, pc));
        pc = std::max(pc, nodes[kid].cmd_end);
        continue;
      }
      if (pc >= f.end) break;
      pc = step(f, pc);
    }
  }

  // Describes the children that start in [from, to), which the script does not run or may not run.
  void skip(frame& f, const size_t from, const size_t to, const applies_t applies, const missing fill) {
    const auto& nodes = f.script().block_descs;
    const auto pending = [&] { return f.next < f.kids.size() && nodes[f.kids[f.next]].cmd_start < to; };
    if (!pending()) return;

    const auto before = save();
    const auto outer_filler = std::exchange(filler, fill);
    size_t pos = from;
    for (bool first = true; pending(); first = false) {
      const size_t kid = f.kids[f.next++];
      // An unconditional jump between two children makes them alternatives: neither sees the other's
      // saved values. Without one they belong to the same skipped block.
      bool alternative = false;
      for (size_t i = pos; i < nodes[kid].cmd_start; ++i) alternative = alternative || f.info->ops[i].kind == op_kind::jump;
      if (alternative) restore(before);
      else if (!first) restore_stack(before);
      note_object(f, nodes[kid]);
      evaluate(*f.out, kid, std::min(f.applies, applies));
      pos = std::max(pos, nodes[kid].cmd_end);
    }
    filler = outer_filler;
    restore(before);
  }

  // Describes the callback bodies in [from, to) once: for an element that is not known, or as they are.
  void describe_bodies(frame& f, const size_t from, const size_t to, const applies_t applies, const bool per_element) {
    const auto& nodes = f.script().block_descs;
    const auto before = save();
    const auto outer_filler = std::exchange(filler, per_element ? missing::element : filler);
    const bool was_dead = dead;
    const bool outer_rolls = std::exchange(each_rolls, each_rolls || per_element);
    if (per_element) lose_writes(f, from, to, missing::element);   // by the elements before this one
    else work.prng_state = prng::mix(work.prng_state, work.callback_calls + 1);   // as the callback view does
    for (; f.next < f.kids.size() && nodes[f.kids[f.next]].cmd_start < to; ++f.next) {
      restore_stack(before);
      evaluate(*f.out, f.kids[f.next], applies);
    }
    if (per_element) dead = was_dead;   // whether an element gets there shows in the real run
    each_rolls = outer_rolls;
    filler = outer_filler;
    restore(before);
  }

  // The node threw or could not be called. Its other children are described as not applied.
  size_t fail(frame& f, const size_t pc, const size_t keep, const reason_t reason, const missing cause, std::string error) {
    const bool applied = applies_at(f, pc) == applies_t::yes;
    if (size() > keep) work.stack._size = keep;
    f.reason = reason;
    f.lost = cause;
    if (reason == reason_t::failed || applied) { f.error = std::move(error); failure = f.error; }
    if (applied) dead = true;
    skip(f, pc + 1, f.end, applies_t::no, cause);
    return f.end;
  }

  // Runs the command as it is. Returns the next command, or npos after a failure. `keep` is the stack
  // size without the command's operands.
  size_t execute(frame& f, const size_t pc, const size_t keep) {
    const auto& cmd = f.script().cmds[pc];
    std::string error;
    try {
      std::invoke(cmd.fp, cmd.arg, &work, f.info->scr);
      return std::clamp(work.current_index + 1, pc + 1, f.end);
    } catch (const std::exception& e) {
      error = e.what();
    } catch (...) {
      error = "unknown evaluation error";
    }
    fail(f, pc, keep, reason_t::failed, missing::failed, std::move(error));
    return npos;
  }

  size_t execute_or_end(frame& f, const size_t pc, const size_t keep) {
    const size_t next = execute(f, pc, keep);
    return next == npos ? f.end : next;
  }

  // The jump at `pc` leads to `target`; `cause` is set when it is not known whether it is taken.
  size_t branch(frame& f, const size_t pc, size_t target, const missing cause = missing::none) {
    target = std::clamp(target, pc + 1, f.end);
    if (cause == missing::none) {
      skip(f, pc + 1, target, applies_t::no, missing::absent);
      return target;
    }

    // Does the uncertain part leave a value, and does it end by jumping over what follows it?
    const auto& nodes = f.script().block_descs;
    size_t until = target;
    bool leaves = false;
    size_t pos = pc + 1;
    const auto own_commands = [&](const size_t to) {
      for (; pos < to; ++pos) {
        leaves = true;
        if (f.info->ops[pos].kind == op_kind::jump) until = std::max(until, std::min(size_t(f.script().cmds[pos].arg), f.end));
      }
    };
    for (size_t k = f.next; k < f.kids.size() && nodes[f.kids[k]].cmd_start < target; ++k) {
      own_commands(nodes[f.kids[k]].cmd_start);
      leaves = leaves || !nodes[f.kids[k]].type.empty();
      pos = std::max(pos, nodes[f.kids[k]].cmd_end);
    }
    own_commands(target);

    if (leaves) f.lost = std::max(f.lost, cause);
    if (f.uncertain_until == 0) f.uncertain_from = pc + 1;
    f.uncertain_until = std::max(f.uncertain_until, until);
    f.uncertain = std::max(f.uncertain, cause);
    skip(f, pc + 1, target, applies_t::unknown, cause);
    return target;
  }

  size_t step(frame& f, const size_t pc) {
    const auto& cmd = f.script().cmds[pc];
    const auto& op = f.info->ops[pc];
    const size_t before = size();
    work.current_index = pc;

    switch (op.kind) {
      case op_kind::plain: {
        const auto effect = detail::basic_stack_effect(op.basic);
        if (const auto m = top_missing(effect.pops); m != missing::none) {
          drop(f, effect.pops);
          if (effect.pushes) push(m);
          return pc + 1;
        }
        return execute_or_end(f, pc, before - std::min<size_t>(effect.pops, before));
      }

      case op_kind::run: return execute_or_end(f, pc, before);

      case op_kind::jump: return branch(f, pc, size_t(cmd.arg));

      case op_kind::branch_pop: {
        if (const auto m = top_missing(1); m != missing::none) {
          drop(f, 1);
          return branch(f, pc, size_t(cmd.arg), m);
        }
        const size_t next = execute(f, pc, before - 1);
        return next == npos ? f.end : branch_taken(f, pc, next);
      }

      case op_kind::branch_peek: case op_kind::branch_fold: {
        const size_t operands = op.kind == op_kind::branch_fold ? 2 : 1;
        if (const auto m = top_missing(operands); m != missing::none) {
          drop(f, operands);
          push(m);
          f.lost = std::max(f.lost, m);
          return branch(f, pc, size_t(cmd.arg), m);
        }
        const size_t next = execute(f, pc, before - std::min(operands, before));
        return next == npos ? f.end : branch_taken(f, pc, next);
      }

      case op_kind::branch_invalid: {
        if (const auto m = top_missing(1); m != missing::none) {
          f.lost = std::max(f.lost, m);
          const size_t next = branch(f, pc, size_t(cmd.arg), m);
          drop(f, 1);
          return next;
        }
        const size_t next = execute(f, pc, before);
        return next == npos ? f.end : branch_taken(f, pc, next);
      }

      case op_kind::guard: return guard(f, pc);

      case op_kind::read_saved: return read(f, pc, work.saved_type(cmd.arg + int64_t(work.saved_base)));
      case op_kind::read_arg: return read(f, pc, work.arg_type(cmd.arg + int64_t(work.arg_base)));
      case op_kind::read_root: return read(f, pc, work.arg_type(int64_t(work.arg_base)));

      case op_kind::store_scope: {
        const auto slot = int64_t(work.frame_base) + std::get<0>(unpack2(cmd.arg));
        f.object = work.stack.get<any_stack>(slot);
        f.opened = true;
        return execute_or_end(f, pc, before);
      }

      case op_kind::compare: {
        const auto [a, b] = unpack2(cmd.arg);
        const auto m = std::max(missing_at(work.frame_base + size_t(a)), missing_at(work.frame_base + size_t(b)));
        if (m == missing::none) return execute_or_end(f, pc, before);
        push(m);
        return pc + 1;
      }

      case op_kind::chance:
        if (roll_missing() == missing::none) return execute_or_end(f, pc, before);
        push(roll_missing());
        return pc + 1;

      case op_kind::in_place:
        if (top_missing(1) != missing::none) return pc + 1;
        return execute_or_end(f, pc, before - std::min<size_t>(1, before));

      case op_kind::call: return call(f, pc);
      case op_kind::iterator: return iterate(f, pc);

      case op_kind::draw: {
        const size_t first = work.frame_base + size_t(std::get<0>(unpack2(cmd.arg)));
        auto m = missing::none;
        for (size_t i = first; i < size(); ++i) m = std::max(m, missing_at(i));
        if (m == missing::none) return execute_or_end(f, pc, before);
        if (op.call->pushes) push(m);
        else if (first < size()) work.stack._types[first] = tag_of(m);
        return pc + 1;
      }

      case op_kind::trap: {
        const size_t operands = op.call->operands;
        if (top_missing(operands) == missing::none && applies_at(f, pc) == applies_t::yes) return execute_or_end(f, pc, before - std::min(operands, before));
        drop(f, operands);
        if (operands == 0) f.lost = std::max(f.lost, f.uncertain == missing::none ? missing::absent : f.uncertain);
        return pc + 1;
      }

      case op_kind::list_check: {
        const size_t slot = work.list_base + size_t(std::get<0>(unpack2(cmd.arg)));
        const auto m = slot < work.list_types.size() ? missing_of(work.list_types[slot]) : missing::none;
        if (m == missing::none) return execute_or_end(f, pc, before);
        work.stack._types[before - 1] = tag_of(m);   // the list scope just opened
        return pc + 1;
      }

      case op_kind::list_operation: return list_operation(f, pc);
      case op_kind::execute: return execute_script(f, pc);

      case op_kind::opaque: {
        auto m = missing::none;
        for (size_t i = f.floor; i < size(); ++i) m = std::max(m, missing_at(i));
        if (m == missing::none) return execute_or_end(f, pc, f.floor);
        for (size_t i = f.floor; i < size(); ++i) work.stack._types[i] = tag_of(m);
        f.lost = m;
        return pc + 1;
      }
    }
    return pc + 1;
  }

  size_t branch_taken(frame& f, const size_t pc, const size_t next) { return next == pc + 1 ? next : branch(f, pc, next); }

  size_t read(frame& f, const size_t pc, const std::string_view type) {
    const auto m = missing_of(type);
    if (m == missing::none) return execute_or_end(f, pc, size());
    push(m);
    return pc + 1;
  }

  size_t guard(frame& f, const size_t pc) {
    const size_t before = size();
    f.object = work.stack.get<any_stack>();
    f.opened = true;
    if (const auto m = top_missing(1); m != missing::none) {
      const size_t next = branch(f, pc, size_t(std::get<0>(unpack2(f.script().cmds[pc].arg))), m);
      f.lost = std::max(f.lost, m);
      drop(f, 1);
      return next;
    }
    const size_t next = execute(f, pc, before - 1);
    if (next == npos) return f.end;
    if (next == pc + 1) return next;
    // The value standing in for the body now lies where the body expects its scope.
    const bool stands_in = size() == before;
    const auto type = work.stack.type();
    const auto el = work.stack.element();
    work.stack._size = before - 1;
    branch(f, pc, next);
    if (stands_in) work.stack.push(type, el);
    return next;
  }

  missing scope_missing(const call_info& info, const int64_t arg) const {
    return info.scoped ? missing_at(work.frame_base + size_t(arg)) : missing::none;
  }

  size_t call(frame& f, const size_t pc) {
    const auto& info = *f.info->ops[pc].call;
    const int64_t arg = f.script().cmds[pc].arg;
    const size_t operands = size_t(info.operands) + size_t(info.named);
    const size_t keep = size() - std::min(operands, size());
    const auto scope = scope_missing(info, arg);
    if (scope == missing::absent) return no_scope(f, pc, keep);

    const auto m = std::max(scope, top_missing(operands));
    if (m == missing::none && info.check != nullptr) {
      const auto problem = info.check(&work, arg, info.named);
      if (problem == call_info::problem::scope) return no_scope(f, pc, keep);
      // A real run makes this call too, or never gets here: only the second case is ours to avoid.
      if (problem == call_info::problem::argument && info.pushes && applies_at(f, pc) != applies_t::yes)
        return fail(f, pc, keep, reason_t::failed, missing::failed, "an argument is not a valid object");
    }

    if (!info.pushes && !info.list) {
      drop(f, operands);
      f.reason = reason_t::effect;
      return pc + 1;
    }
    if (m == missing::none) return execute_or_end(f, pc, keep);

    drop(f, operands);
    if (info.pushes) push(m);
    else if (scope == missing::none) lose_list(work.stack.get<internal::thisctxlist>(int64_t(work.frame_base) + arg).idx, m);
    return pc + 1;
  }

  size_t no_scope(frame& f, const size_t pc, const size_t keep) {
    return fail(f, pc, keep, reason_t::invalid_scope, missing::absent, "the scope object is not valid");
  }

  size_t execute_with_callbacks(frame& f, const size_t pc, const size_t keep, running_callbacks& callbacks) {
    auto* const outer = std::exchange(running, &callbacks);
    const size_t outer_depth = std::exchange(raw_depth, 0);
    const size_t next = execute(f, pc, keep);
    running = outer;
    raw_depth = outer_depth;
    return next;
  }

  size_t iterate(frame& f, const size_t pc) {
    const auto& info = *f.info->ops[pc].call;
    const auto& cmds = f.script().cmds;
    const auto scope = scope_missing(info, cmds[pc].arg);
    if (scope == missing::absent || (scope == missing::none && info.check != nullptr && info.check(&work, cmds[pc].arg, false) == call_info::problem::scope))
      return no_scope(f, pc, size());

    size_t end = pc + 1 + info.operands;
    for (size_t i = pc + 1; i < pc + 1 + info.operands; ++i) if (cmds[i].arg != 0) end = size_t(cmds[i].arg);

    const auto m = std::max(scope, missing_in(f, pc + 1, end));
    describe_bodies(f, pc + 1, end, applies_at(f, pc), true);
    work.current_index = pc;

    if (!info.pushes) {
      f.reason = reason_t::effect;
      lose_writes(f, pc + 1, end, missing::element);
      return end;
    }
    if (m != missing::none) {
      lose_writes(f, pc + 1, end, m);
      push(m);
      return end;
    }
    running_callbacks callbacks{ &f, pc, {} };
    const size_t next = execute_with_callbacks(f, pc, size(), callbacks);
    return next == npos ? f.end : next;
  }

  size_t list_operation(frame& f, const size_t pc) {
    using k = container::list_pipeline_kind;
    const auto& cmds = f.script().cmds;
    const auto [kind_raw, list_index] = unpack2(cmds[pc].arg);
    const auto kind = k(kind_raw);
    const auto [value_start, value_end] = unpack2(cmds[pc + 1].arg);
    const auto [default_offset, end_offset] = unpack2(cmds[pc + 2].arg);
    const size_t default_start = pc + size_t(default_offset), end = pc + size_t(end_offset);
    const size_t slot = work.list_base + size_t(list_index);
    const auto applies = applies_at(f, pc);

    auto m = missing_in(f, pc + 4, end);
    if (kind != k::clear && slot < work.list_types.size()) m = std::max(m, missing_of(work.list_types[slot]));

    if (value_start != 0) describe_bodies(f, pc + size_t(value_start), pc + size_t(value_end), applies, true);
    const auto before = save();
    if (kind == k::add_to) {
      describe_bodies(f, default_start, end, applies, false);
      if (dead) m = missing::failed;
    }
    work.current_index = pc;

    running_callbacks callbacks{ &f, pc, {} };
    if (m == missing::none) {
      if (execute_with_callbacks(f, pc, size(), callbacks) == npos) return f.end;
    } else {
      lose_writes(f, pc + 4, end, m);
      if (changes_list(kind)) lose_list(slot, m);
      else push(m);
    }

    if (default_offset != 0 && kind != k::add_to) {
      const bool used = std::find(callbacks.started.begin(), callbacks.started.end(), default_start) != callbacks.started.end();
      const auto default_applies = m != missing::none ? std::min(applies, applies_t::unknown) : used ? applies : applies_t::no;
      const auto after = save();
      restore(before);
      describe_bodies(f, default_start, end, default_applies, false);
      restore(after);
    }
    return end;
  }

  size_t execute_script(frame& f, const size_t pc) {
    const auto& cmds = f.script().cmds;
    const auto& callee = callee_of(cmds[pc]);
    const size_t operands = uint32_t(std::get<0>(unpack2(cmds[pc + 1].arg))) & 0xffff;
    const size_t keep = size() - std::min(operands, size());

    const container* body = options.find_container && chain.size() <= options.execute_depth ? options.find_container(callee) : nullptr;
    if (body != nullptr && (std::find(chain.begin(), chain.end(), body) != chain.end() || body->cmds.size() != callee.cmds.size())) body = nullptr;

    if (body == nullptr) {
      auto m = top_missing(operands);
      for (const auto type : work.list_types) m = std::max(m, missing_of(type));
      m = std::max(m, rolls(callee));
      if (m != missing::none) {
        // Not run: whatever it would hand back through its arguments and lists is unknown too.
        for (size_t i = 0; i < operands; ++i) {
          const size_t slot = work.arg_base + f.script().args.size() + i;
          if (slot < work.args_stack._types.size()) { work.args_stack._types[slot] = tag_of(m); work.args_stack._data[slot].invalidate(); }
        }
        for (size_t i = 0; i < std::min(callee.lists.size(), work.lists.size()); ++i) lose_list(work.lists.size() - 1 - i, m);
        drop(f, operands);
        if (!type_is_void(callee.return_type)) push(m);
        return pc + 3;
      }
    } else {
      entering = callee_entry{ body, &f, pc };
    }

    auto* const outer = std::exchange(running, nullptr);
    const size_t next = execute(f, pc, keep);
    running = outer;
    entering.reset();
    return next == npos ? f.end : next;
  }

  void evaluate(report& out, const size_t node, applies_t applies) {
    const auto& info = *out.info;
    const auto& bd = info.scr->block_descs[node];
    if (dead) applies = applies_t::no;
    const size_t floor = work.frame_base + bd.stack_size;
    set_size(floor);

    auto& r = out.at(node);
    r.applies = applies;
    if (bd.scope_index >= 0) {
      const size_t slot = work.frame_base + size_t(bd.scope_index);
      if (slot < floor && missing_at(slot) == missing::none && !is_service_scope(work.stack._types[slot])) r.scope = work.stack.get<any_stack>(int64_t(slot));
    }

    frame f{ &info, &out, node, floor, std::max(bd.cmd_start, bd.cmd_end), info.children_of(node), applies };
    walk(f, bd.cmd_start);

    const bool leaves = !bd.type.empty();
    // The script has thrown inside the node: whatever is on the stack, the node has not finished.
    const bool aborted = applies == applies_t::yes && dead;
    auto m = aborted ? missing::failed : f.lost;
    if (leaves) {
      if (m == missing::none) m = size() > floor ? missing_at(size() - 1) : missing::failed;
      if (m == missing::none) {
        r.result = work.stack.get<any_stack>();
        if (size() > floor + 1) { work.stack._data[floor] = work.stack.element(); work.stack._types[floor] = work.stack.type(); }
        work.stack._size = floor + 1;
      } else {
        work.stack._size = std::min(size(), floor);
        push(m);
      }
    } else {
      work.stack._size = std::min(size(), floor);
    }

    r.value = f.opened ? f.object : r.result;
    const auto shown = f.opened ? missing_of(f.object.type()) : leaves ? m : missing::none;
    if (shown != missing::none) r.value = any_stack{};
    const bool has_value = !r.value.type().empty();

    if (f.reason != reason_t::none) r.reason = f.reason;
    else if (aborted) r.reason = reason_t::depends;
    else if (shown != missing::none) r.reason = reason_of(shown);
    else if (leaves && m != missing::none) r.reason = reason_of(m);
    else r.reason = has_value ? reason_t::none : reason_t::no_value;
    r.state = has_value ? state_t::value : r.reason == reason_t::per_element ? state_t::placeholder : state_t::unavailable;
    r.error = std::move(f.error);
    if (r.error.empty() && r.reason == reason_t::depends && (aborted || std::max(shown, m) == missing::failed)) r.error = failure;

    if (bd.kind == container::description_node_kind::control_flow && info.scr->get_string(bd.name) == "random") set_chances(out, f.kids);
  }

  // `random` compiles its weights first, then as many branches.
  static void set_chances(report& out, const std::span<const size_t> kids) {
    const size_t count = kids.size() / 2;
    std::vector<script_float_t> weights;
    script_float_t largest = 0;
    for (size_t i = 0; i < count; ++i) {
      const auto& v = out.at(kids[i]).result;
      script_float_t weight = -1;
      if (v.is<script_float_t>()) weight = v.get<script_float_t>();
      else if (v.is<script_int_t>()) weight = script_float_t(v.get<script_int_t>());
      else if (v.is<bool>()) weight = script_float_t(v.get<bool>());
      if (!(weight >= 0) || weight > std::numeric_limits<script_float_t>::max()) return;
      largest = std::max(largest, weight);
      weights.push_back(weight);
    }
    if (count == 0) return;
    if (largest == 0) weights[0] = largest = 1;   // all zero: the first branch is taken
    script_float_t sum = 0;
    for (auto& weight : weights) sum += weight /= largest;
    for (size_t i = 0; i < count; ++i) out.at(kids[count + i]).chance = weights[i] / sum;
  }

  // --- scripts and callbacks --------------------------------------------------

  std::unique_ptr<report> describe_script(const container& scr, const applies_t applies) {
    const auto& info = info_of(scr);
    auto out = std::make_unique<report>(info, 0, scr.block_descs.size(), container::no_iteration);
    chain.push_back(&scr);
    frame f{ &info, out.get(), npos, work.frame_base, scr.cmds.size(), info.roots, applies };
    walk(f, 0);
    chain.pop_back();
    // An error between the roots, such as a wrong root argument, has no node of its own.
    if (!f.error.empty()) for (const size_t root : info.roots) {
      auto& r = out->at(root);
      if (r.error.empty()) { r.error = f.error; r.reason = reason_t::failed; }
    }
    return out;
  }

  void run_callee(const script_container& callee) {
    if (!entering) return callee.process(&work);
    const auto [body, caller, pc] = *std::exchange(entering, std::nullopt);
    work.entering_script = nullptr;
    if (work.frame_base + body->max_stack > work.stack._data.size() || work.saved_base + body->max_saved > work.saved_stack._data.size())
      callee.error_at(&work, "the context has no room for this script");
    if (!type_is_void(callee.return_type)) work.set_return(tag_of(missing::failed), stack_element{});

    const auto* const outer_script = std::exchange(work.current_script, body);
    const auto outer_filler = std::exchange(filler, missing::absent);
    auto out = describe_script(*body, applies_at(*caller, pc));
    filler = outer_filler;
    work.current_script = outer_script;
    if (caller->node != npos) caller->out->nested.push_back({ caller->node, std::move(out) });
  }

  void run_callback(const container_view& view) {
    if (running != nullptr && raw_depth == 0) {
      const size_t made = size_t(std::count(running->started.begin(), running->started.end(), view.start));
      running->started.push_back(view.start);
      if (made < options.iterations && repeat_body(view, made)) return;
    }
    struct depth_guard { size_t& depth; explicit depth_guard(size_t& depth) : depth(++depth) {} ~depth_guard() { --depth; } } guard(raw_depth);
    for (work.current_index = view.start; work.current_index < view.end; ++work.current_index) {
      const auto& cmd = view.scr->cmds[work.current_index];
      std::invoke(cmd.fp, cmd.arg, &work, view.scr);
    }
  }

  // Walks the body for the element on the stack, leaving what a plain run would.
  bool repeat_body(const container_view& view, const size_t iteration) {
    const auto& owner = *running->owner;
    const auto& info = *owner.info;
    const auto& nodes = info.scr->block_descs;
    const auto body = std::find_if(owner.kids.begin(), owner.kids.end(), [&](const size_t kid) { return nodes[kid].cmd_start >= view.start && nodes[kid].cmd_start < view.end; });
    if (body == owner.kids.end()) return false;

    auto out = std::make_unique<report>(info, *body + 1 - nodes[*body].size, nodes[*body].size, iteration);
    auto* const target = out.get();
    owner.out->nested.push_back({ *body, std::move(out) });

    frame f{ &info, target, npos, size(), view.end, std::span(&*body, 1), applies_at(owner, running->pc) };
    auto* const outer = std::exchange(running, nullptr);
    const auto outer_filler = std::exchange(filler, missing::absent);
    const bool outer_rolls = std::exchange(each_rolls, false);
    walk(f, view.start);
    each_rolls = outer_rolls;
    filler = outer_filler;
    running = outer;
    // The native iterator reads the result without asking.
    if (dead || !f.error.empty()) throw std::runtime_error(failure);
    if (size() >= f.floor && top_missing(1) != missing::none) throw std::runtime_error(failure.empty() ? "the callback has no value" : failure);
    return true;
  }
};

namespace {

void visit(const report& out, const size_t node, const size_t nest_level, const container::description_callback_t& fn) {
  const auto& scr = *out.info->scr;
  const auto& bd = scr.block_descs[node];
  const auto& r = out.at(node);
  const container::description_entry entry{
    node, scr.get_string(bd.name), scr.get_string(bd.custom_description), nest_level, bd.kind, r.state, r.value, r.scope, r.error,
    r.result, bd.type, r.applies, r.reason, r.chance, out.iteration, &scr, bd.line, bd.column
  };
  std::invoke(fn, entry);
  if (!entry.custom_description.empty()) return;

  for (const size_t child : out.info->children_of(node)) {
    visit(out, child, nest_level + 1, fn);
    for (const auto& [owner, inner] : out.nested) if (owner == child && inner->iteration != container::no_iteration) visit(*inner, child, nest_level + 1, fn);
  }
  for (const auto& [owner, inner] : out.nested) {
    if (owner != node || inner->iteration != container::no_iteration) continue;
    for (const size_t root : inner->info->roots) visit(*inner, root, nest_level + 1, fn);
  }
}

}  // namespace

void detail::describe_callback(const container_view& view, context* ctx) { ctx->describer->run_callback(view); }
void detail::describe_execute(const script_container& callee, context* ctx) { ctx->describer->run_callee(callee); }

void container::describe(context* ctx, const description_callback_t& fn) const { describe(ctx, describe_options{}, fn); }

void container::describe(context* ctx, const describe_options& options, const description_callback_t& fn) const {
  if (block_descs.empty()) return;
  detail::describer walker(*ctx, *this, options);
  const auto out = walker.describe_script(*this, description_applies::yes);
  for (const size_t root : out->info->roots) visit(*out, root, 0, fn);
}

void container::make_table(context* ctx, std::vector<std::tuple<any_stack, any_stack>>& table) const {
  table.assign(block_descs.size(), {});
  describe(ctx, [&](const description_entry& entry) {
    if (entry.applies != description_applies::no) table[entry.node] = std::make_tuple(entry.value, entry.scope);
  });
}

void container::make_table(context* ctx, node_view& viewer) const {
  make_table(ctx, viewer.table);
}

}  // namespace devils_script
