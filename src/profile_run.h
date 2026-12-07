#pragma once

#include <cstddef>

// Interpreter entries of a profiled run (see profile.h). The plain process() has none: a run is
// profiled from script_profile::process, and the nested parts it reaches - callbacks and `execute` -
// check context::profile themselves.

namespace devils_script {
struct script_container;
struct context;

namespace detail {
// process() with every command counted.
void process_profiled(const script_container& script, context* ctx);
// The command loop of a profiled run: [ctx->current_index, end).
void run_profiled(const script_container& script, context* ctx, size_t end);
// A whole script under the profile, recorded as one of its runs.
void run_script_profiled(const script_container& script, context* ctx);
}
}
