#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

// Execution counts of scalar runs, by source position.
//
// script_profile::process runs a script like script_container::process and counts every command it
// executes, including iterator and list callbacks and the scripts reached through `execute`. The
// counts are exact. They show how often each part of a script runs - an iterator multiplies its body,
// a condition cuts it - and the number of commands executed at a position is the interpreter's work
// there. Time is left to the caller, around whole runs: a single command costs less than reading a
// clock.
//
// The plain process() has no profiling code; callbacks and `execute`, which are costly anyway,
// check context::profile once per call. process_batch() and describe() are not profiled. A profile
// belongs to one context at a time. Keep every profiled container, including scripts called through
// `execute`, alive at the same address until the profile is destroyed or cleared. Call clear()
// before recompiling a container in place so counts refer to the source that produced them.

namespace devils_script {

struct script_container;
struct context;

struct script_profile {
  // One source position: `calls` counts its first command, how often the position was entered (later
  // ones may repeat, like the scope exit an iterator runs per element); `commands` counts them all.
  struct source_stat {
    const script_container* script;
    uint32_t line;     // 0: commands without a position
    uint32_t column;
    uint64_t calls;
    uint64_t commands;
  };

  void clear() noexcept;

  // script.process(ctx), counted. Runs accumulate until clear().
  void process(const script_container& script, context* ctx);

  // How often a script ran, called scripts included.
  uint64_t runs(const script_container* script) const;
  // Per command of the script; empty for a script that has not run under this profile.
  std::span<const uint64_t> counts(const script_container* script) const;
  // Most commands first, then most calls.
  std::vector<source_stat> by_source() const;
  // The first `limit` rows of by_source() as a table.
  std::string report(const size_t limit = 20) const;

  // Interpreter state.
  struct script_stats {
    uint64_t runs = 0;
    std::vector<uint64_t> counts;
  };
  script_stats& stats(const script_container* script);
private:
  std::unordered_map<const script_container*, script_stats> scripts;
};

}
