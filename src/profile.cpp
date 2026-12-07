#include "devils_script/profile.h"

#include <algorithm>
#include <format>
#include <map>
#include <tuple>
#include "devils_script/container.h"
#include "devils_script/context.h"
#include "profile_run.h"

namespace devils_script {

void script_profile::clear() noexcept {
  scripts.clear();
}

void script_profile::process(const script_container& script, context* ctx) {
  // The context carries the profile into callbacks and called scripts for this run only.
  struct profile_guard {
    context* ctx;
    script_profile* previous;
    ~profile_guard() { ctx->profile = previous; }
  } guard{ ctx, ctx->profile };
  ctx->profile = this;
  detail::process_profiled(script, ctx);
}

script_profile::script_stats& script_profile::stats(const script_container* script) {
  auto& s = scripts[script];
  if (s.counts.size() < script->cmds.size()) s.counts.resize(script->cmds.size());
  return s;
}

uint64_t script_profile::runs(const script_container* script) const {
  const auto itr = scripts.find(script);
  return itr == scripts.end() ? 0 : itr->second.runs;
}

std::span<const uint64_t> script_profile::counts(const script_container* script) const {
  const auto itr = scripts.find(script);
  return itr == scripts.end() ? std::span<const uint64_t>() : std::span<const uint64_t>(itr->second.counts);
}

std::vector<script_profile::source_stat> script_profile::by_source() const {
  std::map<std::tuple<const script_container*, uint32_t, uint32_t>, source_stat> rows;
  for (const auto& [script, s] : scripts) {
    for (size_t i = 0; i < s.counts.size(); ++i) {
      if (s.counts[i] == 0) continue;
      const auto loc = i < script->locs.size() ? script->locs[i] : script_container::src_loc{ 0, 0 };
      auto [row, inserted] = rows.try_emplace(std::make_tuple(script, loc.line, loc.column), source_stat{ script, loc.line, loc.column, 0, 0 });
      if (inserted) row->second.calls = s.counts[i];
      row->second.commands += s.counts[i];
    }
  }

  std::vector<source_stat> out;
  out.reserve(rows.size());
  for (auto& [key, row] : rows) out.push_back(row);
  std::stable_sort(out.begin(), out.end(), [](const source_stat& a, const source_stat& b) {
    return std::tie(a.commands, a.calls) > std::tie(b.commands, b.calls);
  });
  return out;
}

std::string script_profile::report(const size_t limit) const {
  const auto rows = by_source();
  uint64_t commands = 0;
  for (const auto& r : rows) commands += r.commands;

  std::string out;
  for (const auto& [script, s] : scripts) out += std::format("{}: {} runs\n", script->get_name(), s.runs);
  out += std::format("{:>10} {:>12} {:>7}  {}\n", "calls", "commands", "share", "where");
  for (size_t i = 0; i < rows.size() && i < limit; ++i) {
    const auto& r = rows[i];
    const double share = commands == 0 ? 0.0 : 100.0 * double(r.commands) / double(commands);
    const auto where = r.line == 0 ? std::format("{} @ ?", r.script->get_name()) : std::format("{} @ {}:{}", r.script->get_name(), r.line, r.column);
    out += std::format("{:>10} {:>12} {:>6.1f}%  {}\n", r.calls, r.commands, share, where);
  }
  if (rows.size() > limit) out += std::format("... {} more\n", rows.size() - limit);
  return out;
}

namespace detail {
void run_profiled(const script_container& script, context* ctx, const size_t end) {
  // A reference into the map stays valid while nested scripts add their own entries.
  auto& counts = ctx->profile->stats(&script).counts;
  while (ctx->current_index < end) {
    const size_t i = ctx->current_index;
    counts[i] += 1;
    const auto& cmd = script.cmds[i];
    std::invoke(cmd.fp, cmd.arg, ctx, &script);
    ++ctx->current_index;
  }
}

void run_script_profiled(const script_container& script, context* ctx) {
  ctx->profile->stats(&script).runs += 1;
  run_profiled(script, ctx, script.cmds.size());
}
}  // namespace detail

}
