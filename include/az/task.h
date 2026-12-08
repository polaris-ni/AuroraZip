#pragma once

/// @file az/task.h
/// @brief Task-layer hooks and outcome for one JobSpec run (TASK.md T3.1).
///
/// `task::run` is the single dispatcher between a compiled JobSpec and the reader,
/// writer and tool layers. The azapi worker calls it with the hooks below; the plain
/// `jobspec_run` convenience overload passes empty hooks (no progress, no prompts).
///
/// Every pointer is optional and non-owning: the caller keeps the control/gate/stream
/// alive for the whole call. A null gate means prompts apply their documented fallback
/// (skip a conflict, keep the best code page guess), never block.

#include <cstdint>
#include <string>

#include "az/error.h"
#include "az/events.h"
#include "az/extract.h"
#include "az/interact.h"
#include "az/jobspec.h"

namespace az::task {

/// @brief Host-side services available to one run.
struct Hooks {
    extract::Control *control = nullptr;  ///< pause/cancel state machine
    interact::Gate *gate = nullptr;       ///< reverse prompts (password/overwrite/codepage)
    EventStream *events = nullptr;        ///< progress and prompt events
    std::uint64_t task_id = 0;            ///< stamped onto every event
};

/// @brief Outcome of one run.
struct Report {
    AzExit exit = AzExit::Ok;  ///< process exit-code class
    std::string summary;       ///< one-line ASCII summary for the host log
};

/// @brief Dispatch one JobSpec onto the engine.
///
/// Validates the job first, then runs exactly one action. A per-entry failure inside a
/// container is a warning (exit 1); a structural failure is propagated as a `Result`.
/// @param job Compiled task.
/// @param hooks Optional control/gate/event services.
/// @param report Exit class and summary written on every return path.
/// @return Success for a completed run (possibly with warnings), or the first hard error.
[[nodiscard]] auto run(const JobSpec &job, const Hooks &hooks, Report &report) -> Result<void>;

}  // namespace az::task
