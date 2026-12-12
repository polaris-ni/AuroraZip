/// @file src/core/extract/extract.cpp
/// @brief Extraction side: smart layout, conflict policy, control, best-effort (01 §4).
///
/// The reader is treated as a pure entry source: everything this file does happens before
/// an entry is opened (layout, conflict decision) or between block reads (checkpoint), so
/// no container has to know about policies or cancellation.
///
/// Failure split, which is the whole point of FR-EXT-07:
///  - **archive level** -- cannot probe, open or list: the task fails and says so;
///  - **entry level** -- a damaged payload, a refused symlink, an illegal name: recorded
///    in `Report::failures`, the partial output removed, the next entry still runs.
/// Cancellation is neither: it is reported through `Report::cancelled` with the entries
/// already written left in place.

#include "az/extract.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "az/codepage.h"
#include "az/format/registry.h"
#include "az/fs/sanitize.h"
#include "az/io/archive.h"
#include "az/io/path.h"
#include "az/io/tempdir.h"
#include "az/io/volume.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace az::extract {
namespace {

/// @brief Park the task on a password prompt and return the secret it produced.
/// @param gate Reverse-interaction gate; null means the host cannot ask.
/// @param item Entry or archive the secret is for.
/// @param code Error the caller saw (`CryptoHeadEncrypted` or `CryptoWrongPassword`).
/// @return The secret, or a cancelled/unanswered error. Never a plaintext string.
auto ask_password(interact::Gate *gate, const std::string &item, AzErrorCode code)
    -> Result<std::shared_ptr<SecureBuffer>> {
    if (gate == nullptr) {
        return Result<std::shared_ptr<SecureBuffer>>::failure(
            make_error(code, "extract: password required but no prompt gate is attached",
                       "run interactively or pass -p/--password"));
    }
    const interact::Reply reply = gate->ask(interact::Question{
        .kind = interact::Prompt::Password,
        .item = item,
        .code = code,
    });
    if (reply.outcome == interact::Outcome::Cancelled) {
        return Result<std::shared_ptr<SecureBuffer>>::failure(
            make_error(AzErrorCode::CancelledByUser, "extract: cancelled while waiting for a password"));
    }
    if (!reply.answered() || reply.answer.secret == nullptr) {
        return Result<std::shared_ptr<SecureBuffer>>::failure(
            make_error(code, "extract: the password prompt was not answered",
                       "supply the archive password and retry"));
    }
    return Result<std::shared_ptr<SecureBuffer>>::success(reply.answer.secret);
}

/// @brief Whether a reader error means "ask for a password and retry".
auto wants_password(const Error &error) noexcept -> bool {
    return error.code == AzErrorCode::CryptoHeadEncrypted ||
           error.code == AzErrorCode::CryptoWrongPassword;
}

}  // namespace
namespace {

namespace fs = std::filesystem;

using format::EntryInfo;
using format::EntryKind;
using format::Format;

/// Bytes moved between the sink and the output file before a checkpoint. Small enough
/// that a cancel is seen well inside the 1 s budget even on a slow disk (FR-EXT-05).
constexpr std::size_t AURORA_K_BLOCK_BYTES = std::size_t{64} * 1024U;
/// Probe window; covers every magic number in `format::probe` (tar's sits at 257).
constexpr std::string_view AURORA_K_DEFAULT_WRAPPER = "archive";

/// @brief UTF-8 bytes to a filesystem path.
///
/// `fs::path` built from `std::string` uses the ANSI code page on Windows, which would
/// mangle every non-ASCII entry name; building from a `u8string` is the C++20 way to say
/// "these bytes are UTF-8" on both platforms.
auto to_path(std::string_view utf8) -> fs::path {
    std::u8string text;
    text.reserve(utf8.size());
    for (const char byte : utf8) {
        text.push_back(static_cast<char8_t>(static_cast<unsigned char>(byte)));
    }
    return fs::path{text};
}

/// @brief Filesystem path back to UTF-8 bytes for reports and events.
auto to_utf8(const fs::path &path) -> std::string {
    const std::u8string text = path.u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): char8_t 与 char 同为 8 位字符类型，u8string 的字节即 UTF-8 字节
}

/// @brief Open a file for truncated binary writing, UTF-8 path safe on Windows.
auto open_output(const fs::path &path) -> std::FILE * {
#ifdef _WIN32
    return ::_wfopen(path.c_str(), L"wb");
#else
    return std::fopen(path.c_str(), "wb");
#endif
}

/// @brief File name of an archive without its last extension ("a.tar.gz" -> "a.tar").
auto archive_stem(const std::string &archive) -> std::string {
    const std::string name = to_utf8(to_path(archive).filename());
    const std::size_t dot = name.rfind('.');
    const std::string stem = (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
    return stem.empty() ? std::string{AURORA_K_DEFAULT_WRAPPER} : stem;
}

/// @brief Keep only the positions named by `Options::selection` (empty = keep all).
///
/// A selection item matches its own entry and, when it names a directory, every `item/...`
/// descendant -- a host that drags a folder out of the listing means the folder's
/// contents. Comparison is byte-exact on the '/'-separated names: the GUI hands over names
/// it read from this same listing, so no case folding or wildcard layer is needed here.
/// Positions are returned instead of moved entries because `IArchiveReader::open_entry`
/// is index-based: filtering the metadata must not shift the index used to read payload.
/// @param entries Full listing, untouched.
/// @param selection Entry names to keep; empty means "no filter" (every position).
/// @return Positions of the kept entries in archive order.
auto select_positions(const std::vector<EntryInfo> &entries, const std::vector<std::string> &selection)
    -> std::vector<std::size_t> {
    std::vector<std::size_t> positions;
    positions.reserve(entries.size());
    if (selection.empty()) {
        for (std::size_t i = 0; i < entries.size(); ++i) {
            positions.push_back(i);
        }
        return positions;
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        std::string name = entries[i].path;
        while (!name.empty() && name.back() == '/') {
            name.pop_back();
        }
        const bool wanted = std::any_of(selection.begin(), selection.end(), [&name](const std::string &item) {
            if (item.empty()) {
                return false;
            }
            if (name == item) {
                return true;
            }
            return name.size() > item.size() && name.compare(0, item.size(), item) == 0 &&
                   name[item.size()] == '/';
        });
        if (wanted) {
            positions.push_back(i);
        }
    }
    return positions;
}

/// @brief Whether something (file, directory, or a dangling link) already occupies `path`.
auto occupied(const fs::path &path) -> bool {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    return !ec && status.type() != fs::file_type::not_found;
}

/// @brief Modification time in Unix seconds; 0 when it cannot be read.
auto disk_mtime(const fs::path &path) -> std::uint64_t {
    std::error_code ec;
    const auto write_time = fs::last_write_time(path, ec);
    if (ec) {
        return 0;
    }
    const auto offset = fs::file_time_type::clock::now().time_since_epoch() -
                        std::chrono::system_clock::now().time_since_epoch();
    const auto unix_time = write_time.time_since_epoch() - offset;
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(unix_time).count();
    return seconds < 0 ? 0 : static_cast<std::uint64_t>(seconds);
}

/// @brief Apply an archive timestamp to a freshly written path.
void apply_mtime(const fs::path &path, std::uint64_t unix_seconds) {
    if (unix_seconds == 0) {
        return;
    }
    const auto offset = fs::file_time_type::clock::now().time_since_epoch() -
                        std::chrono::system_clock::now().time_since_epoch();
    const auto point = std::chrono::duration_cast<fs::file_time_type::duration>(
        std::chrono::seconds{static_cast<std::int64_t>(unix_seconds)} + offset);
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type{point}, ec);
}

/// @brief Apply POSIX permission bits when the entry carries them.
void apply_mode(const fs::path &path, std::uint32_t mode) {
#ifndef _WIN32
    if (mode == 0) {
        return;
    }
    std::error_code ec;
    fs::permissions(path, static_cast<fs::perms>(mode), fs::perm_options::replace, ec);
#else
    static_cast<void>(path);
    static_cast<void>(mode);
#endif
}

/// @brief Best-effort NTFS attributes and DACL restore (FR-CMP-07).
///
/// The descriptor is untrusted input: only a valid self-relative SECURITY_DESCRIPTOR is
/// passed to Windows, OWNER/GROUP/DACL are tried first and DACL alone is the fallback
/// (owner restore may need SeRestorePrivilege). Attribute bits outside the user-visible
/// set are ignored so REPARSE_POINT/DEVICE cannot be forged by an archive. No failure is
/// fatal: an extracted file is better than a failed task when metadata cannot be applied.
void apply_ntfs_metadata(const fs::path &path, std::uint32_t attributes, const std::string &acl) {
#ifdef _WIN32
    if (!acl.empty() && acl.size() >= SECURITY_DESCRIPTOR_MIN_LENGTH) {
        auto *descriptor = reinterpret_cast<PSECURITY_DESCRIPTOR>(const_cast<char *>(acl.data()));
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        if (::GetSecurityDescriptorControl(descriptor, &control, &revision) != FALSE &&
            (control & SE_SELF_RELATIVE) != 0) {
            constexpr SECURITY_INFORMATION kFull =
                OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
            if (::SetFileSecurityW(path.c_str(), kFull, descriptor) == FALSE) {
                (void)::SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, descriptor);
            }
        }
    }
    if (attributes != 0) {
        const DWORD current = ::GetFileAttributesW(path.c_str());
        if (current != INVALID_FILE_ATTRIBUTES) {
            constexpr DWORD kManaged = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
                                       FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED |
                                       FILE_ATTRIBUTE_TEMPORARY;
            const DWORD desired = (current & ~kManaged) | (attributes & kManaged);
            (void)::SetFileAttributesW(path.c_str(), desired);
        }
    }
#else
    static_cast<void>(path);
    static_cast<void>(attributes);
    static_cast<void>(acl);
#endif
}

struct DirectoryMetadata {
    fs::path path;
    std::uint64_t mtime = 0;
    std::uint32_t attributes = 0;
    std::string acl;
};

/// @brief Publish one event when a stream is attached.
void emit(EventStream *stream, AzEventKind kind, std::uint64_t task, double done, double total,
          const std::string &item, AzErrorCode code = AzErrorCode::Unknown, const std::string &message = {}) {
    if (stream == nullptr) {
        return;
    }
    AzEvent event;
    event.kind = kind;
    event.task_id = task;
    event.done = done;
    event.total = total;
    event.item = item;
    event.code = code;
    event.message = message;
    stream->emit(event);
}

/// @brief What the conflict policy machine decided for one entry.
enum class Choice : std::uint8_t { Write = 0, Skip, Rename };

/// @brief One conflict outcome plus why it had to fall back.
struct Decision {
    Choice choice = Choice::Skip;
    bool unanswered = false;  ///< no host could answer: the caller warns once
    bool cancelled = false;   ///< the task was cancelled while parked on the prompt
};

/// @brief Map a host reply onto the policy it selects.
/// @param kind Reply kind accepted for an overwrite prompt.
/// @return Matching policy; Skip for anything that cannot occur.
auto policy_of(interact::AnswerKind kind) noexcept -> Policy {
    switch (kind) {
    case interact::AnswerKind::Overwrite:
        return Policy::Overwrite;
    case interact::AnswerKind::Rename:
        return Policy::Rename;
    case interact::AnswerKind::KeepNewer:
        return Policy::KeepNewer;
    case interact::AnswerKind::Skip:
    case interact::AnswerKind::Password:
    case interact::AnswerKind::Codepage:
        break;
    }
    return Policy::Skip;
}

/// @brief Conflict resolution state: policy, session answer, asker, diagnostics.
class Decider {
  public:
    Decider(Policy policy, Asker asker, interact::Gate *gate)
        : policy_(policy), asker_(std::move(asker)), gate_(gate) {}

    /// @brief Effective policy, honouring an "apply to all" answer.
    /// @return The policy in force for this conflict.
    [[nodiscard]] auto policy() const -> Policy { return session_.value_or(policy_); }

    /// @brief Whether a session-wide answer was recorded.
    /// @return true once "apply to all" was answered.
    [[nodiscard]] auto has_session() const -> bool { return session_.has_value(); }

    /// @brief Resolve one conflict.
    ///
    /// Two host shapes share one policy machine: a gate parks the task and accepts an
    /// answer from any thread (01 §5), while `Asker` answers synchronously inside the
    /// calling thread. With neither attached the entry is skipped and the caller warns
    /// once -- the engine never blocks on a dialog nobody can see.
    /// @param conflict Entry/target/mtime triple handed to the host.
    /// @return What to do, plus whether the host was missing or the task was cancelled.
    auto decide(const Conflict &conflict) -> Decision {
        Policy effective = policy();
        if (effective == Policy::Ask) {
            if (gate_ != nullptr) {
                const interact::Reply reply = gate_->ask(interact::Question{
                    .kind = interact::Prompt::Overwrite,
                    .item = conflict.entry,
                    .target = conflict.target,
                    .entry_mtime = conflict.entry_mtime,
                    .existing_mtime = conflict.existing_mtime,
                });
                if (reply.outcome == interact::Outcome::Cancelled) {
                    return Decision{.choice = Choice::Skip, .cancelled = true};
                }
                if (!reply.answered()) {
                    return Decision{.choice = Choice::Skip, .unanswered = true};
                }
                effective = policy_of(reply.answer.kind);
                if (reply.answer.apply_to_all) {
                    session_ = effective;
                }
            } else if (asker_) {
                const Answer answer = asker_(conflict);
                effective = answer.policy == Policy::Ask ? Policy::Skip : answer.policy;
                if (answer.apply_to_all) {
                    session_ = effective;
                }
            } else {
                return Decision{.choice = Choice::Skip, .unanswered = true};
            }
        }
        switch (effective) {
            case Policy::Skip:
                return Decision{.choice = Choice::Skip};
            case Policy::Rename:
                return Decision{.choice = Choice::Rename};
            case Policy::KeepNewer:
                // Unknown source time cannot be proved older, so it replaces: losing an
                // entry because a container stores no mtime is worse than a rewrite.
                if (conflict.entry_mtime != 0 && conflict.entry_mtime <= conflict.existing_mtime) {
                    return Decision{.choice = Choice::Skip};
                }
                return Decision{.choice = Choice::Write};
            case Policy::Overwrite:
            case Policy::Ask:
            default:
                return Decision{.choice = Choice::Write};
        }
    }

  private:
    Policy policy_;
    Asker asker_;
    interact::Gate *gate_;
    std::optional<Policy> session_;
};

/// @brief One extraction run; owns the per-entry state so `run()` stays readable.
class Extractor {
  public:
    Extractor(format::IArchiveReader &reader, const Request &request, std::vector<EntryInfo> entries,
              std::vector<std::size_t> positions, PasswordRef password)
        : reader_(&reader),
          request_(&request),
          entries_(std::move(entries)),
          positions_(std::move(positions)),
          password_(password),
          decider_(request.options.policy, request.options.ask, request.options.gate) {}

    /// @brief Walk every entry, isolating failures.
    /// @return Success; per-entry errors live in the report.
    auto run() -> Result<Report> {
        // Started goes out before any prompt: a front-end must know which task is asking
        // before it can put the question in that task's context. The denominator is only
        // known after layout planning, hence 0 here ("unknown") and the real total on the
        // progress ticks that follow.
        emit(request_->events, AzEventKind::Started, request_->task_id, 0, 0, {}, AzErrorCode::Unknown,
             "extracting " + std::string{format::slug(request_->format)});
        if (auto named = resolve_names(); !named) {
            if (named.error().code == AzErrorCode::CancelledByUser) {
                report_.cancelled = true;
                emit(request_->events, AzEventKind::Cancelled, request_->task_id, done_, total_, {},
                     named.error().code, named.error().message);
                return Result<Report>::success(std::move(report_));
            }
            return Result<Report>::failure(named.error());
        }
        auto planned = plan();
        if (!planned) {
            return Result<Report>::failure(planned.error());
        }
        for (std::size_t position : positions_) {
            if (auto ready = checkpoint(); !ready) {
                report_.cancelled = true;
                emit(request_->events, AzEventKind::Cancelled, request_->task_id, done_,
                     total_, {}, ready.error().code, ready.error().message);
                break;
            }
            extract_entry(position, entries_[position]);
            report_.bytes_written = static_cast<std::uint64_t>(done_);
            emit(request_->events, AzEventKind::Progress, request_->task_id, done_, total_, {});
            if (report_.cancelled) {
                // The prompt or a block boundary observed the cancel; stop here instead of
                // opening one more entry, and let the caller see an explicit Cancelled.
                emit(request_->events, AzEventKind::Cancelled, request_->task_id, done_, total_, {},
                     AzErrorCode::CancelledByUser, "extract: cancelled by the user");
                break;
            }
        }
        if (!report_.cancelled) {
            emit(request_->events, AzEventKind::Finished, request_->task_id, done_, total_, {},
                 report_.partial() ? AzErrorCode::FormatCorruptPartial : AzErrorCode::Unknown,
                 report_.partial() ? "finished with entries that could not be extracted" : "finished");
        }
        apply_directory_times();
        return Result<Report>::success(std::move(report_));
    }

  private:
    /// @brief Decode entry names from the archive code page into UTF-8 (FR-EXT-04).
    ///
    /// Runs before layout planning because layout reads the names, and before anything is
    /// written because the destination paths are built from them. When the guess falls
    /// below the confidence threshold the best candidate is still used -- a non-interactive
    /// run must make progress -- and the report carries the ambiguity so the caller can
    /// offer the choice (TASK.md T1.14 owns the prompt itself).
    auto resolve_names() -> Result<void> {
        std::vector<az::codepage::Sample> samples;
        samples.reserve(entries_.size());
        for (const auto &entry : entries_) {
            samples.push_back(az::codepage::Sample{.bytes = entry.path, .flagged_utf8 = entry.name_utf8});
        }
        const auto detected = az::codepage::detect(samples, request_->options.codepage, az::codepage::system_ansi());
        report_.name_codepage = detected.cp == 0 ? az::codepage::kUtf8 : detected.cp;
        report_.name_confidence = detected.confidence;
        report_.name_ambiguous = detected.ambiguous();
        if (report_.name_ambiguous && request_->options.gate != nullptr) {
            // Below the threshold the host may know better, so park the task and ask
            // (01 §5). The guess stays in the report until an answer replaces it, which
            // makes a timeout cost nothing beyond the warning below.
            const interact::Reply reply = request_->options.gate->ask(interact::Question{
                .kind = interact::Prompt::Codepage,
                .item = request_->archive,
                .suggested_codepage = report_.name_codepage,
                .confidence = report_.name_confidence,
                .code = AzErrorCode::JobspecInvalid,
            });
            if (reply.outcome == interact::Outcome::Cancelled) {
                return Result<void>::failure(make_error(AzErrorCode::CancelledByUser, "extract: cancelled by the user"));
            }
            if (reply.answered()) {
                unsigned chosen = 0;
                if (az::codepage::parse(reply.answer.payload, chosen) && chosen != 0) {
                    report_.name_codepage = chosen;
                    report_.name_confidence = 1.0;
                    report_.name_ambiguous = false;
                } else {
                    emit(request_->events, AzEventKind::Warning, request_->task_id, 0.0, 0.0, {},
                         AzErrorCode::JobspecInvalid,
                         "unrecognised answer \"" + reply.answer.payload + "\"; keeping " +
                             az::codepage::slug(report_.name_codepage));
                }
            }
        }
        if (report_.name_codepage == az::codepage::kUtf8) {
            return Result<void>::success();
        }
        for (auto &entry : entries_) {
            if (entry.name_utf8) {
                continue;  // the container already declared these bytes UTF-8
            }
            entry.path = az::codepage::decode(entry.path, report_.name_codepage);
            if (!entry.link_target.empty()) {
                entry.link_target = az::codepage::decode(entry.link_target, report_.name_codepage);
            }
        }
        if (report_.name_ambiguous) {
            emit(request_->events, AzEventKind::Warning, request_->task_id, 0.0, 0.0, {},
                 AzErrorCode::JobspecInvalid,
                 "entry names are not UTF-8; assuming " + az::codepage::slug(report_.name_codepage) + " (confidence " +
                     std::to_string(static_cast<int>(report_.name_confidence * 100.0)) +
                     "%), pass --codepage=<cp> to override");
        }
        return Result<void>::success();
    }

    /// @brief Resolve the destination root and the wrapper prefix.
    auto plan() -> Result<void> {
        std::error_code ec;
        fs::path root = request_->options.out_dir.empty() ? to_path(request_->archive).parent_path()
                                                         : to_path(request_->options.out_dir);
        if (root.empty()) {
            root = fs::current_path(ec);
            if (ec) {
                return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "extract: cannot resolve the current directory",
                                                        "pass -o/--out explicitly"));
            }
        }
        fs::create_directories(root, ec);
        if (ec) {
            return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                    "extract: cannot create \"" + to_utf8(root) + "\"",
                                                    "check the destination permissions"));
        }
        root_ = fs::absolute(root, ec);
        if (ec) {
            root_ = root;
        }
        report_.root = to_utf8(root_);
        // Layout reads the entry names, so a filtered run plans from the filtered set: a
        // one-entry selection then lands like a one-entry archive instead of inheriting the
        // wrapper the whole archive would have needed.
        std::vector<EntryInfo> planned;
        planned.reserve(positions_.size());
        for (std::size_t position : positions_) {
            planned.push_back(entries_[position]);
        }
        prefix_ = plan_prefix(planned.empty() ? entries_ : planned, request_->options.mode, request_->archive);
        std::int64_t largest = 0;
        for (const auto &entry : planned) {
            if (entry.size > 0) {
                total_ += static_cast<double>(entry.size);
                largest = std::max(largest, entry.size);
            }
        }
        // Pre-flight (01 §6): the run cannot succeed if even the biggest single entry does
        // not fit. A full-output estimate is the compression task's business, not this one.
        auto space = io::ensure_space(report_.root, static_cast<std::uint64_t>(largest));
        if (!space) {
            return Result<void>::failure(space.error());
        }
        return Result<void>::success();
    }

    /// @brief Forward the control checkpoint (no control = free running).
    [[nodiscard]] auto checkpoint() const -> Result<void> {
        return request_->control == nullptr ? Result<void>::success() : request_->control->checkpoint();
    }

    /// @brief Destination-relative name for one entry under the chosen layout.
    auto relative_name(const EntryInfo &entry) -> std::string {
        std::string name = entry.path;
        std::replace(name.begin(), name.end(), '\\', '/');
        while (!name.empty() && name.back() == '/') {
            name.pop_back();
        }
        if (name.empty()) {
            return name;
        }
        if (request_->options.mode == Mode::Flat) {
            const std::size_t slash = name.rfind('/');
            return slash == std::string::npos ? name : name.substr(slash + 1);
        }
        return prefix_ + name;
    }

    /// @brief One entry, from policy decision to counters.
    void extract_entry(std::size_t index, const EntryInfo &entry) {
        if (entry.kind == EntryKind::Other) {
            ++report_.skipped;
            return;
        }
        auto safe = az::fs::sanitize_path(io::to_utf8(root_), relative_name(entry));
        if (!safe) {
            fail(entry.path, safe.error().code, safe.error().message);
            return;
        }
        if (request_->options.mode == Mode::Flat && entry.kind == EntryKind::Directory) {
            // Flat has no structure to restore; the directory entry itself is a no-op.
            ++report_.skipped;
            return;
        }
        fs::path target = safe.value().full;
        const bool exists = occupied(target);
        Choice choice = Choice::Write;
        if (exists) {
            const Conflict conflict{.entry = entry.path,
                                    .target = to_utf8(target),
                                    .entry_mtime = entry.mtime,
                                    .existing_mtime = disk_mtime(target)};
            const Decision decided = decider_.decide(conflict);
            if (decided.cancelled) {
                report_.cancelled = true;
                return;
            }
            if (decided.unanswered && !warned_no_asker_) {
                warned_no_asker_ = true;
                emit(request_->events, AzEventKind::Warning, request_->task_id, done_, total_,
                     entry.path, AzErrorCode::JobspecInvalid,
                     "conflict policy is ask but no answer channel is attached; skipping conflicts");
            }
            choice = decided.choice;
        }
        if (choice == Choice::Skip) {
            ++report_.skipped;
            return;
        }
        std::string renamed_from;
        if (choice == Choice::Rename) {
            auto fresh = free_name(safe.value().name);
            if (!fresh) {
                fail(entry.path, fresh.error().code, fresh.error().message);
                return;
            }
            renamed_from = safe.value().name;
            auto renamed = az::fs::sanitize_path(io::to_utf8(root_), fresh.value());
            if (!renamed) {
                fail(entry.path, renamed.error().code, renamed.error().message);
                return;
            }
            target = renamed.value().full;
        }
        auto written = materialize(index, entry, target);
        if (!written) {
            if (written.error().code == AzErrorCode::CancelledByUser) {
                report_.cancelled = true;
                return;
            }
            fail(entry.path, written.error().code, written.error().message);
            return;
        }
        ++report_.extracted;
        if (choice == Choice::Rename) {
            ++report_.renamed;
        } else if (exists) {
            ++report_.replaced;
        }
        if (!renamed_from.empty()) {
            emit(request_->events, AzEventKind::Warning, request_->task_id, done_, total_,
                 entry.path, AzErrorCode::Unknown, "existing target kept; wrote " + renamed_from + " as a new name");
        }
        emit(request_->events, AzEventKind::ItemDone, request_->task_id, done_, total_,
             to_utf8(target));
    }

    /// @brief Write one entry to `target`.
    auto materialize(std::size_t index, const EntryInfo &entry, const fs::path &target) -> Result<void> {
        std::error_code ec;
        if (entry.kind == EntryKind::Directory) {
            fs::create_directories(target, ec);
            if (ec) {
                return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "extract: cannot create \"" + to_utf8(target) + "\"",
                                                        "check the destination permissions"));
            }
            apply_mode(target, entry.mode);
            directory_times_.push_back({target, entry.mtime, entry.win_attributes, entry.ntfs_acl});
            return Result<void>::success();
        }
        const fs::path parent = target.parent_path();
        if (!parent.empty()) {
            fs::create_directories(parent, ec);
            if (ec) {
                return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "extract: cannot create \"" + to_utf8(parent) + "\"",
                                                        "check the destination permissions"));
            }
        }
        if (entry.kind == EntryKind::Symlink) {
            return materialize_link(index, entry, target);
        }
        return materialize_file(index, entry, target);
    }

    /// @brief Current password: the caller's, or the one a prompt produced.
    [[nodiscard]] auto password() const -> PasswordRef {
        return prompted_ != nullptr ? prompted_.get() : password_;
    }

    /// @brief Open one entry, asking for a password when the reader reports it missing.
    auto open_entry(std::size_t index, const std::string &item)
        -> Result<std::unique_ptr<format::DecompressSink>> {
        for (;;) {
            auto opened = reader_->open_entry(index, password());
            if (opened) {
                return opened;
            }
            if (opened.error().code != AzErrorCode::CryptoWrongPassword ||
                request_->options.gate == nullptr) {
                return opened;
            }
            auto secret = ask_password(request_->options.gate, item, opened.error().code);
            if (!secret) {
                return Result<std::unique_ptr<format::DecompressSink>>::failure(
                    secret.error());
            }
            prompted_ = std::move(secret.value());
        }
    }

    /// @brief Stream one entry's plaintext into a file, checkpointing per block.
    auto materialize_file(std::size_t index, const EntryInfo &entry, const fs::path &target) -> Result<void> {
        auto opened = open_entry(index, entry.path);
        if (!opened) {
            return Result<void>::failure(opened.error());
        }
        format::DecompressSink &sink = *opened.value();
        std::FILE *file = open_output(target);
        if (file == nullptr) {
            return Result<void>::failure(make_error(AzErrorCode::IoDiskFull, "extract: cannot create \"" + to_utf8(target) + "\"",
                                                    "check the destination permissions and free space"));
        }
        std::array<std::uint8_t, AURORA_K_BLOCK_BYTES> buffer{};
        Result<void> outcome = Result<void>::success();
        for (;;) {
            if (auto ready = checkpoint(); !ready) {
                outcome = ready;
                break;
            }
            std::size_t got = 0;
            auto read = sink.read(buffer.data(), buffer.size(), got);
            if (!read) {
                outcome = Result<void>::failure(read.error());
                break;
            }
            if (got == 0) {
                auto finished = sink.finish();
                if (!finished) {
                    outcome = Result<void>::failure(finished.error());
                }
                break;
            }
            if (std::fwrite(buffer.data(), 1, got, file) != got) {
                outcome = Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                           "extract: cannot write \"" + to_utf8(target) + "\"",
                                                           "free space on the destination volume"));
                break;
            }
            done_ += static_cast<double>(got);
        }
        if (std::fflush(file) != 0 && outcome.ok()) {
            outcome = Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                                       "extract: cannot flush \"" + to_utf8(target) + "\"",
                                                       "free space on the destination volume"));
        }
        std::fclose(file);
        if (!outcome) {
            // Best-effort recovery keeps no half-written file behind (01 §4): the entry is
            // reported as failed and looks absent rather than truncated.
            std::error_code ec;
            fs::remove(target, ec);
            return outcome;
        }
        apply_mode(target, entry.mode);
        apply_mtime(target, entry.mtime);
        apply_ntfs_metadata(target, entry.win_attributes, entry.ntfs_acl);
        return Result<void>::success();
    }

    /// @brief Symlink target: metadata when the container carries it, else the payload.
    ///
    /// zip stores the target as the entry payload (unix convention) and its reader
    /// reports only the kind, so extraction resolves it here; 7z/tar fill the field while
    /// listing. Both paths end up in the same escape check.
    auto link_target_of(std::size_t index, const EntryInfo &entry) -> Result<std::string> {
        if (!entry.link_target.empty()) {
            return Result<std::string>::success(entry.link_target);
        }
        auto opened = open_entry(index, entry.path);
        if (!opened) {
            return Result<std::string>::failure(opened.error());
        }
        format::DecompressSink &sink = *opened.value();
        std::string text;
        std::array<std::uint8_t, 256> buffer{};
        for (;;) {
            std::size_t got = 0;
            auto read = sink.read(buffer.data(), buffer.size(), got);
            if (!read) {
                return Result<std::string>::failure(read.error());
            }
            if (got == 0) {
                break;
            }
            text.append(reinterpret_cast<const char *>(buffer.data()), got);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): uint8_t 缓冲区按字节原样拼进字符串
            if (text.size() > AURORA_K_BLOCK_BYTES) {
                return Result<std::string>::failure(make_error(AzErrorCode::FormatCorrupt,
                                                               "extract: symlink \"" + entry.path + "\" has an oversized target",
                                                               "report the archive to its author"));
            }
        }
        auto finished = sink.finish();
        if (!finished) {
            return Result<std::string>::failure(finished.error());
        }
        if (text.empty()) {
            return Result<std::string>::failure(make_error(AzErrorCode::FormatCorrupt,
                                                           "extract: symlink \"" + entry.path + "\" has no target",
                                                           "report the archive to its author"));
        }
        return Result<std::string>::success(std::move(text));
    }

    /// @brief Create a symlink, refusing targets that leave the extraction root.
    auto materialize_link(std::size_t index, const EntryInfo &entry, const fs::path &target) -> Result<void> {
        auto resolved = link_target_of(index, entry);
        if (!resolved) {
            return Result<void>::failure(resolved.error());
        }
        const std::string &link = resolved.value();
        if (az::fs::link_target_escapes(link)) {
            return Result<void>::failure(make_error(AzErrorCode::PathEscapeDetected,
                                                    "extract: symlink \"" + entry.path + "\" points outside the target",
                                                    "refuse the archive or report it to its author"));
        }
        std::error_code ec;
        if (occupied(target)) {
            fs::remove_all(target, ec);
            ec.clear();
        }
        fs::create_symlink(to_path(link), target, ec);
        if (ec) {
            return Result<void>::failure(make_error(AzErrorCode::Unknown,
                                                    "extract: cannot create symlink \"" + to_utf8(target) + "\": " + ec.message(),
                                                    "symbolic links need developer mode or SeCreateSymbolicLinkPrivilege on Windows"));
        }
        return Result<void>::success();
    }

    /// @brief First free `name (n).ext` under the root.
    auto free_name(const std::string &name) -> Result<std::string> {
        for (unsigned attempt = 2; attempt < 1000; ++attempt) {
            std::string candidate = rename_candidate(name, attempt);
            if (!occupied(root_ / to_path(candidate))) {
                return Result<std::string>::success(std::move(candidate));
            }
        }
        return Result<std::string>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                       "extract: no free name left for \"" + name + "\"",
                                                       "clear some of the existing copies first"));
    }

    /// @brief Record one per-entry failure and keep going.
    void fail(const std::string &entry, AzErrorCode code, const std::string &message) {
        ++report_.failed;
        report_.failures.push_back(Failure{.entry = entry, .code = code, .message = message});
        emit(request_->events, AzEventKind::Error, request_->task_id, done_, total_, entry, code, message);
    }

    /// @brief Directory timestamps last, in reverse order, so children do not bump them.
    void apply_directory_times() {
        for (auto it = directory_times_.rbegin(); it != directory_times_.rend(); ++it) {
            apply_mtime(it->path, it->mtime);
            apply_ntfs_metadata(it->path, it->attributes, it->acl);
        }
    }

    format::IArchiveReader *reader_;
    const Request *request_;
    std::vector<EntryInfo> entries_;
    std::vector<std::size_t> positions_;  ///< reader positions this run may touch
    Decider decider_;
    PasswordRef password_ = nullptr;
    std::shared_ptr<SecureBuffer> prompted_;  ///< owns a secret produced by a NeedsPassword answer
    Report report_{};
    fs::path root_;
    std::string prefix_;
    double total_ = 0.0;
    double done_ = 0.0;
    bool warned_no_asker_ = false;
    std::vector<DirectoryMetadata> directory_times_;
};

}  // namespace

auto plan_prefix(const std::vector<EntryInfo> &entries, Mode mode, const std::string &archive) -> std::string {
    if (mode == Mode::Here || mode == Mode::Flat) {
        return {};
    }
    if (mode == Mode::NamedDir) {
        return archive_stem(archive) + "/";
    }
    // Smart: one root directory lands directly; several roots (or a lone file) get a wrapper.
    std::string root_of_all;
    std::size_t root_count = 0;
    bool root_is_directory = false;
    for (const auto &entry : entries) {
        std::string name = entry.path;
        std::replace(name.begin(), name.end(), '\\', '/');
        while (!name.empty() && name.back() == '/') {
            name.pop_back();
        }
        const std::size_t slash = name.find('/');
        const std::string root = slash == std::string::npos ? name : name.substr(0, slash);
        if (root.empty()) {
            continue;
        }
        if (root_count == 0) {
            root_of_all = root;
            root_count = 1;
            root_is_directory = slash != std::string::npos || entry.kind == EntryKind::Directory;
            continue;
        }
        if (root != root_of_all) {
            ++root_count;
            break;
        }
    }
    if (root_count == 1 && root_is_directory) {
        return {};
    }
    return archive_stem(archive) + "/";
}

auto rename_candidate(const std::string &name, unsigned attempt) -> std::string {
    std::string dir;
    std::string leaf = name;
    const std::size_t slash = name.rfind('/');
    if (slash != std::string::npos) {
        dir = name.substr(0, slash + 1);
        leaf = name.substr(slash + 1);
    }
    const std::size_t dot = leaf.rfind('.');
    const std::string suffix = std::to_string(attempt);
    if (dot == std::string::npos || dot == 0) {
        return dir + leaf + " (" + suffix + ")";
    }
    return dir + leaf.substr(0, dot) + " (" + suffix + ")" + leaf.substr(dot);
}

auto run(const Request &request) -> Result<Report> {
    // Entry points may be a volume set (a.7z.001 or the base name). Readers take one path,
    // so a multi-part set is joined into a task temp file first; TASK.md T1.13 owns both
    // halves of that contract.
    // Volumes, probing and the reader factory live in io::open_archive: the integrity
    // test starts the same way, and both must agree on what "this archive" means.
    PasswordRef password = request.options.password;
    std::shared_ptr<SecureBuffer> prompt_password;
    auto opened = io::open_archive(request.archive, request.format, request.task_id, false, password);
    while (!opened && wants_password(opened.error()) && request.options.gate != nullptr) {
        // An encrypted 7z header cannot even be listed without the key, so the prompt
        // happens before the reader exists. A wrong retry comes back as
        // CryptoWrongPassword and asks again (FR-EXT-09).
        auto secret = ask_password(request.options.gate, request.archive, opened.error().code);
        if (!secret) {
            return Result<Report>::failure(secret.error());
        }
        prompt_password = std::move(secret.value());
        password = prompt_password.get();
        opened = io::open_archive(request.archive, request.format, request.task_id, false, password);
    }
    if (!opened) {
        return Result<Report>::failure(opened.error());
    }
    if (io::placeholder_state(opened.value().path) != io::Placeholder::No) {
        emit(request.events, AzEventKind::Warning, request.task_id, 0.0, 0.0, request.archive,
             AzErrorCode::IoCloudPlaceholder,
             "the archive is a cloud placeholder; reading it may block while it is downloaded");
    }
    const Format format = opened.value().format;
    format::IArchiveReader &reader = *opened.value().reader;
    auto listed = reader.list();
    if (!listed) {
        Error error = listed.error();
        error.message = "extract: cannot list \"" + request.archive + "\": " + error.message;
        if (error.suggestion.empty()) {
            error.suggestion = "the repair path for a lost index belongs to the repair tool (TASK.md T1.15)";
        }
        return Result<Report>::failure(std::move(error));
    }
    Request resolved = request;
    resolved.format = format;
    resolved.options.password = password;
    // A parked prompt must not outlive a cancel (01 §4/§5): the control wakes the gate,
    // which releases every waiter at once. The hook is removed on the way out so a
    // caller-owned control never keeps a pointer to a gate that may already be gone.
    const bool wake_on_cancel = request.control != nullptr && request.options.gate != nullptr;
    if (wake_on_cancel) {
        interact::Gate *gate = request.options.gate;
        request.control->set_waker([gate] { gate->cancel(); });
    }
    const std::vector<EntryInfo> listed_entries = std::move(listed.value());
    auto positions = select_positions(listed_entries, request.options.selection);
    // FR-SEC-08 (05 §5): flag entries whose extension makes an accidental open run code.
    // The scan is advisory — one Warning per entry — and only `RiskyPolicy::skip`, which
    // the host sets after the pre-extract dialog, actually drops them from the run.
    std::vector<std::string> risky;
    std::uint64_t risky_skipped = 0;
    if (request.options.risky != nullptr) {
        const security::RiskyPolicy &policy = *request.options.risky;
        std::vector<std::size_t> kept;
        kept.reserve(positions.size());
        for (const std::size_t position : positions) {
            const EntryInfo &entry = listed_entries[position];
            if (entry.kind == EntryKind::File && security::is_risky(entry.path, policy)) {
                if (std::find(risky.begin(), risky.end(), entry.path) == risky.end()) {
                    risky.push_back(entry.path);
                    emit(request.events, AzEventKind::Warning, request.task_id, 0.0, 0.0, entry.path,
                         AzErrorCode::RiskyEntry,
                         "this entry would run code when opened; extract it only from a source you trust");
                }
                if (policy.skip) {
                    ++risky_skipped;
                    continue;
                }
            }
            kept.push_back(position);
        }
        positions = std::move(kept);
    }
    Extractor extractor(reader, resolved, listed_entries, std::move(positions), password);
    auto result = extractor.run();
    if (result) {
        result.value().risky = std::move(risky);
        result.value().risky_skipped = risky_skipped;
    }
    if (wake_on_cancel) {
        request.control->set_waker({});
    }
    return result;
}

void Control::pause() {
    std::function<void()> waker;
    {
        const std::scoped_lock lock(mutex_);
        if (state_ == State::Running) {
            state_ = State::Paused;
            waker = waker_;
        }
    }
    wake_.notify_all();
    if (waker) {
        waker();
    }
}

void Control::resume() {
    std::function<void()> waker;
    {
        const std::scoped_lock lock(mutex_);
        if (state_ == State::Paused) {
            state_ = State::Running;
            waker = waker_;
        }
    }
    wake_.notify_all();
    if (waker) {
        waker();
    }
}

void Control::cancel() {
    std::function<void()> waker;
    {
        const std::scoped_lock lock(mutex_);
        if (state_ != State::Cancelled) {
            state_ = State::Cancelling;
            waker = waker_;
        }
    }
    wake_.notify_all();
    if (waker) {
        waker();
    }
}

void Control::set_waker(std::function<void()> waker) {
    const std::scoped_lock lock(mutex_);
    waker_ = std::move(waker);
}

auto Control::state() const -> State {
    const std::scoped_lock lock(mutex_);
    return state_;
}

auto Control::is_cancelled() const -> bool {
    const std::scoped_lock lock(mutex_);
    return state_ == State::Cancelled;
}

auto Control::checkpoint() -> Result<void> {
    std::unique_lock lock(mutex_);
    while (state_ == State::Paused) {
        wake_.wait(lock);
    }
    if (state_ == State::Cancelling) {
        state_ = State::Cancelled;
        return Result<void>::failure(make_error(AzErrorCode::CancelledByUser, "extract: cancelled by the user"));
    }
    if (state_ == State::Cancelled) {
        return Result<void>::failure(make_error(AzErrorCode::CancelledByUser, "extract: cancelled by the user"));
    }
    return Result<void>::success();
}

}  // namespace az::extract
