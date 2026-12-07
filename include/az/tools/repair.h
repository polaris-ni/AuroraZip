#pragma once

/// @file az/tools/repair.h
/// @brief Index recovery for damaged archives (FR-TOOL-04, 01 §10).
///
/// The path this implements is the one the spec names: when the container's own index is
/// unreadable, ask the reader to rebuild it from the entry headers (`supports_repair()`,
/// zip scans local headers), verify every entry, and write a **new** archive containing
/// only the entries that decoded and passed their checksum. The damaged original is never
/// modified, and the report names what was left behind -- the contract is "no promise of
/// total recovery", not a silent best-effort.
///
/// Recovered payloads are recompressed by the container writer rather than copied, so a
/// broken compressed stream can never leak into the repaired archive. Two consequences
/// are documented on `RepairRequest`: the output path must not exist yet, and entries
/// whose local header carried no sizes (streaming writers) cannot be bounded, so they are
/// reported as unrecoverable instead of guessed at.

#include <cstdint>
#include <string>
#include <vector>

#include "az/error.h"
#include "az/events.h"
#include "az/extract.h"
#include "az/format/format.h"

namespace az::tools {

/// @brief One repair run.
struct RepairRequest {
    std::string archive;                            ///< damaged archive (UTF-8)
    std::string output;                             ///< new archive; an existing path is refused
    std::string codec;                              ///< recompression codec slug; empty = container default
    int level = 5;                                  ///< recompression level
    int threads = 0;                                ///< writer workers; 0 = hardware concurrency
    extract::Control *control = nullptr;            ///< optional pause/cancel handle
    EventStream *events = nullptr;                  ///< optional progress stream
    std::uint64_t task_id = 0;                      ///< event owner id
};

/// @brief One entry that could not be recovered.
struct RepairFailure {
    std::uint64_t index = 0;         ///< ordinal in the recovered listing
    std::string entry;               ///< entry name as stored (UTF-8)
    AzErrorCode code = AzErrorCode::Unknown;
    std::string message;             ///< ASCII-safe detail from the reader
};

/// @brief What the repair produced.
struct RepairReport {
    format::Format format = format::Format::Unknown;  ///< container that was repaired
    bool index_rebuilt = false;      ///< the listing came from a header scan, not the index
    bool truncated = false;          ///< a payload ended past EOF; those entries fail
    std::uint64_t entries = 0;       ///< entries the listing offered
    std::uint64_t recovered = 0;     ///< entries written to the output
    std::uint64_t failed = 0;        ///< entries left behind (== failures.size())
    std::uint64_t bytes = 0;         ///< plaintext bytes verified and rewritten
    std::string output;              ///< output archive path; empty when nothing was written
    std::vector<RepairFailure> failures;  ///< per-entry reasons, in listing order
    bool cancelled = false;

    /// @brief Whether every listed entry made it into the output.
    /// @return true when nothing failed and the run was not cancelled.
    [[nodiscard]] auto ok() const -> bool { return !cancelled && failures.empty(); }
};

/// @brief Rebuild a damaged archive into a new file.
///
/// Verification happens before writing (decode, checksum, declared size), so an entry
/// either lands in the output whole or is reported as a failure. Cancellation during the
/// verification pass returns a report without an output; cancellation during the write
/// pass removes the partial output and clears `output` in the report.
///
/// @param request Source, destination, recompression settings, control and events.
/// @return Report, or an error when the archive cannot be opened even in recovery mode,
///         the container has no repair path, the output exists, or writing fails.
[[nodiscard]] auto repair(const RepairRequest &request) -> Result<RepairReport>;

}  // namespace az::tools
