#pragma once

/// @file az/az_api.h
/// @brief azapi C ABI: the only way a front-end drives the engine
///        (codespec/ARCHITECTURE.md §3.2, invariant I-2).
///
/// Handles are opaque, strings are UTF-8, structs carry a leading struct_size for
/// binary-compatible growth (append-only, never delete a field).
///
/// Task lifecycle:
///   az_job_from_json -> az_task_start -> (events / az_task_wait) -> az_task_free
/// `az_job_execute` is the one-call convenience form: compile, start and return the
/// handle. A task is single-use; a second start returns AZ_COMMAND_LINE.

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#if defined(AZ_API_SHARED) && defined(AZ_API_BUILDING)
#define AZ_API __declspec(dllexport)
#elif defined(AZ_API_SHARED)
#define AZ_API __declspec(dllimport)
#else
#define AZ_API  /* static linkage: no decoration needed */
#endif
#else
#define AZ_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/// @brief Opaque task handle.
typedef struct az_task_s *az_task;

/// @brief Status codes mirroring az::Result at the ABI edge.
typedef enum az_status {
    AZ_OK = 0,
    AZ_WARNING = 1,
    AZ_FATAL = 2,
    AZ_PENDING = 3,  ///< task exists and has not reached a terminal state
    AZ_TIMEOUT = 4,  ///< az_task_wait deadline expired before completion
    AZ_COMMAND_LINE = 7,
    AZ_OUT_OF_MEMORY = 8,
    AZ_CANCELLED = 255
} az_status;

/// @brief Structured error record (versioned by struct_size).
typedef struct az_error_info {
    uint32_t struct_size;  ///< set to sizeof(az_error_info) by the caller
    int32_t code;          ///< az::AzErrorCode value
    const char *slug;      ///< stable kebab-case slug
    const char *message;   ///< human-readable text
    const char *suggestion;///< repair hint, may be empty
} az_error_info;

/// @brief Event kinds, mirroring az::AzEventKind.
typedef enum az_event_kind {
    AZ_EVENT_STARTED = 0,
    AZ_EVENT_PROGRESS = 1,
    AZ_EVENT_ITEM_DONE = 2,
    AZ_EVENT_WARNING = 3,
    AZ_EVENT_ERROR = 4,
    AZ_EVENT_NEEDS_PASSWORD = 5,
    AZ_EVENT_NEEDS_OVERWRITE = 6,
    AZ_EVENT_NEEDS_CODEPAGE = 7,
    AZ_EVENT_FINISHED = 8,
    AZ_EVENT_CANCELLED = 9
} az_event_kind;

/// @brief One event delivered on the engine thread (structured, versioned).
///
/// `item`/`message` point into storage owned by the delivery call; copy them before
/// returning. The event carries no password (invariant I-4).
typedef struct az_event_info {
    uint32_t struct_size;  ///< sizeof(az_event_info)
    int32_t kind;          ///< az_event_kind
    int32_t code;          ///< az::AzErrorCode for Warning/Error/Needs*
    uint64_t task_id;      ///< owner id, also readable through az_task_id
    uint64_t prompt;       ///< Needs* prompt id, 0 otherwise
    double done;           ///< completed work
    double total;          ///< denominator, <= 0 means unknown
    const char *item;      ///< UTF-8 entry/path context, may be empty
    const char *message;   ///< UTF-8 detail, may be empty
    const char *target;    ///< NeedsOverwrite destination path; empty otherwise
    uint64_t entry_mtime;  ///< NeedsOverwrite archive entry time (Unix seconds, 0 unknown)
    uint64_t existing_mtime; ///< NeedsOverwrite destination time (Unix seconds, 0 unknown)
} az_event_info;

/// @brief Event callback. Runs on an engine thread; do not block it.
typedef void (*az_event_cb)(const az_event_info *event, void *user);

/// @brief Answer kinds, mirroring az::interact::AnswerKind.
typedef enum az_answer_kind {
    AZ_ANSWER_PASSWORD = 0,  ///< payload = UTF-8 secret; copied into a SecureBuffer
    AZ_ANSWER_SKIP = 1,
    AZ_ANSWER_OVERWRITE = 2,
    AZ_ANSWER_RENAME = 3,
    AZ_ANSWER_KEEP_NEWER = 4,
    AZ_ANSWER_CODEPAGE = 5  ///< payload = code page number or slug
} az_answer_kind;

/// @brief What one archive entry represents (mirrors az::format::EntryKind).
typedef enum az_entry_kind {
    AZ_ENTRY_FILE = 0,
    AZ_ENTRY_DIRECTORY = 1,
    AZ_ENTRY_SYMLINK = 2,
    AZ_ENTRY_OTHER = 3
} az_entry_kind;

/// @brief One archive entry as the entry-list reader reports it (versioned by struct_size).
///
/// `name` points into storage owned by the delivery call; copy it before returning. Sizes
/// and times are the container's own declarations: `size`/`packed` are 0 when the container
/// does not know them yet, `modified` is Unix seconds UTC (0 = no timestamp).
typedef struct az_entry_info {
    uint32_t struct_size;  ///< sizeof(az_entry_info)
    const char *name;      ///< UTF-8 entry path, '/' separated
    uint64_t size;         ///< uncompressed bytes; 0 when unknown
    uint64_t packed;       ///< stored bytes; 0 when unknown
    int64_t modified;      ///< modification time, Unix seconds UTC; 0 when absent
    int32_t kind;          ///< az_entry_kind
    int32_t encrypted;     ///< payload needs a password (non-zero when true)
} az_entry_info;

/// @brief Entry callback. Runs on the calling thread; do not block it.
typedef void (*az_entry_cb)(const az_entry_info *entry, void *user);

/// @brief Engine build version.
/// @return Static UTF-8 string "zipcore <ver> / azapi <ver>".
AZ_API const char *az_version(void);

/// @brief Wire schema id accepted by the task entry points.
/// @return Static string, e.g. "az.jobspec.v1".
AZ_API const char *az_jobspec_schema(void);

/// @brief Validate a JobSpec JSON document without executing it.
/// @param jobspec_json UTF-8 JSON text.
/// @param err_out Optional error detail; may be NULL.
/// @return AZ_OK when the document is structurally valid.
AZ_API az_status az_job_validate(const char *jobspec_json, az_error_info *err_out);

/// @brief Compile a JobSpec JSON document into a task handle in the ready state.
/// @param jobspec_json UTF-8 JSON text.
/// @param err_out Optional error detail; may be NULL.
/// @return Handle, or NULL on invalid input (owned by the caller; az_task_free).
AZ_API az_task az_job_from_json(const char *jobspec_json, az_error_info *err_out);

/// @brief Compile, start and return a task in one call.
/// @param jobspec_json UTF-8 JSON text.
/// @param cb Optional event callback.
/// @param user Callback context.
/// @param status_out Optional submission status; AZ_OK when a handle is returned.
/// @return Handle, or NULL when validation failed or allocation failed.
AZ_API az_task az_job_execute(const char *jobspec_json, az_event_cb cb, void *user, az_status *status_out);

/// @brief Attach password bytes to a ready task before it starts (FR-CLI-04).
/// @param task Handle from az_job_from_json in the ready state.
/// @param utf8 Password bytes; may be NULL only when length is 0.
/// @param length Byte count; embedded NULs are preserved.
/// @param err_out Optional error detail.
/// @return AZ_OK when stored in a SecureBuffer; AZ_COMMAND_LINE for NULL/already-started.
/// @note The bytes are copied once and never enter the JobSpec JSON (invariant I-4).
AZ_API az_status az_job_set_password(az_task task, const char *utf8, size_t length, az_error_info *err_out);

/// @brief Start a task previously built by az_job_from_json.
/// @param task Handle in the ready state.
/// @param cb Optional event callback.
/// @param user Callback context.
/// @param err_out Optional error detail.
/// @return AZ_OK when the worker was started; AZ_COMMAND_LINE when already started.
AZ_API az_status az_task_start(az_task task, az_event_cb cb, void *user, az_error_info *err_out);

/// @brief Wait for a task to finish.
/// @param task Handle; may be NULL (returns AZ_COMMAND_LINE).
/// @param timeout_ms 0 waits indefinitely, otherwise the deadline in milliseconds.
/// @param err_out Optional error detail; on AZ_TIMEOUT it says the task is still running.
/// @return Terminal AZ_OK/AZ_WARNING/AZ_FATAL/AZ_CANCELLED, or AZ_TIMEOUT.
AZ_API az_status az_task_wait(az_task task, uint32_t timeout_ms, az_error_info *err_out);

/// @brief Current state without waiting.
/// @param task Handle; may be NULL.
/// @return AZ_PENDING while running, the terminal status afterwards, AZ_COMMAND_LINE for NULL.
AZ_API az_status az_task_status(az_task task);

/// @brief Stable numeric id stamped onto events.
/// @param task Handle; may be NULL.
/// @return Task id, 0 for NULL.
AZ_API uint64_t az_task_id(az_task task);

/// @brief Request cancellation; the engine observes it at block boundaries (<= 1 s).
/// @param task Handle; NULL is accepted as a no-op.
/// @return AZ_OK when accepted, AZ_COMMAND_LINE for an unknown handle.
AZ_API az_status az_task_cancel(az_task task);

/// @brief Park the task at the next block boundary (FR-EXT-05).
///
/// The request is asynchronous: the worker acknowledges by parking, so
/// progress may still advance by one block. Pause is idempotent and also works
/// on a ready handle (the task then starts parked).
/// @param task Handle; NULL is accepted as a no-op.
/// @return AZ_OK when accepted, AZ_COMMAND_LINE for an unknown handle.
AZ_API az_status az_task_pause(az_task task);

/// @brief Leave the paused state; no-op when the task is not paused.
/// @param task Handle; NULL is accepted as a no-op.
/// @return AZ_OK when accepted, AZ_COMMAND_LINE for an unknown handle.
AZ_API az_status az_task_resume(az_task task);

/// @brief Answer one parked Needs* prompt.
/// @param task Handle.
/// @param kind az_answer_kind value.
/// @param payload UTF-8 text; password or code page for those kinds, otherwise ignored.
/// @param err_out Optional error detail.
/// @return AZ_OK when the answer matched a pending prompt, AZ_COMMAND_LINE otherwise.
AZ_API az_status az_task_answer(az_task task, int32_t kind, const char *payload, az_error_info *err_out);

/// @brief Answer a specific parked prompt, optionally applying the choice to all.
/// @param task Handle.
/// @param prompt Prompt id from the Needs* event; 0 answers the oldest prompt.
/// @param kind az_answer_kind value.
/// @param payload UTF-8 bytes; password or code page for those kinds, otherwise ignored.
/// @param payload_length Byte count; embedded NULs are preserved for passwords.
/// @param apply_to_all Non-zero records the choice as the task-wide session answer
///        (overwrite/keep policy), so the engine stops asking for the same kind.
/// @param err_out Optional error detail.
/// @return AZ_OK when the answer matched the prompt, AZ_COMMAND_LINE otherwise.
AZ_API az_status az_task_answer_ex(az_task task, uint64_t prompt, int32_t kind, const char *payload,
                                   size_t payload_length, int32_t apply_to_all, az_error_info *err_out);

/// @brief Wait and release a task handle. Safe on NULL; never call from a callback.
/// @param task Handle to release.
AZ_API void az_task_free(az_task task);

/// @brief Enumerate one archive without starting a task (GUI listing, 03-gui.md §3).
///
/// Read-only convenience for front-ends that need the entry list before the user picks an
/// action (`-l` still goes through a JobSpec). The call is synchronous and owns a private
/// reader: it may be made from a worker thread while the UI keeps painting.
/// @param archive_utf8 Archive path (or first volume), UTF-8.
/// @param password_utf8 Password bytes; may be NULL only when length is 0.
/// @param password_length Byte count; copied into a SecureBuffer for the read.
/// @param cb Entry callback; may be NULL to only validate the archive.
/// @param user Callback context.
/// @param err_out Optional error detail.
/// @return AZ_OK when the listing was delivered; otherwise the failure status.
AZ_API az_status az_archive_list(const char *archive_utf8, const char *password_utf8, size_t password_length,
                                 az_entry_cb cb, void *user, az_error_info *err_out);

/// @brief Container-level facts for the details pane / `-i` (versioned by struct_size).
///
/// `format` mirrors `az::format::Format` (0 = unknown); sizes are -1 when the container cannot
/// report them; `comment` is copied into the record (UTF-8, truncated to the field size).
typedef struct az_archive_meta {
    uint32_t struct_size;      ///< sizeof(az_archive_meta)
    int32_t format;            ///< az::format::Format value
    int64_t total_size;        ///< sum of uncompressed sizes; -1 when not scanned
    int64_t packed_size;       ///< stored payload bytes; -1 when unknown
    uint64_t entry_count;      ///< entries in the index
    int32_t solid;             ///< entries share compression state
    int32_t encrypted_names;   ///< header/name encryption in use
    int32_t volumes;           ///< part of a split set
    int32_t truncated;         ///< structure ended early
    int32_t index_rebuilt;     ///< index was rebuilt by scanning headers
    char comment[256];         ///< archive comment slot (UTF-8, NUL-terminated)
} az_archive_meta;

/// @brief Read container-level facts without starting a task (details pane, FR-GUI-13).
///
/// Same private-reader path as `az_archive_list`; callable from a worker thread.
/// @param archive_utf8 Archive path (or first volume), UTF-8.
/// @param password_utf8 Password bytes; may be NULL only when length is 0.
/// @param password_length Byte count.
/// @param meta_out Caller-allocated record; `struct_size` must be preset.
/// @param err_out Optional error detail.
/// @return AZ_OK when filled; otherwise the failure status.
AZ_API az_status az_archive_meta_read(const char *archive_utf8, const char *password_utf8, size_t password_length,
                                      az_archive_meta *meta_out, az_error_info *err_out);

/// @brief Extract named entries into a directory (GUI drag-out materialisation).
///
/// Same engine path as `-x`: directory names select their subtree, layout is `Here`
/// (structure preserved under `out_dir`), conflicts overwrite. Front-ends use it to put the
/// dragged rows on disk before handing their paths to the OS drag session.
/// @param archive_utf8 Archive path, UTF-8.
/// @param out_dir_utf8 Destination directory, UTF-8; created when missing.
/// @param entries Entry names to extract (canonical, as reported by az_archive_list).
/// @param entry_count Entry count; 0 means "every entry".
/// @param password_utf8 Password bytes; may be NULL only when length is 0.
/// @param password_length Byte count.
/// @param err_out Optional error detail.
/// @return AZ_OK, AZ_WARNING when some entries failed, or the failure status.
AZ_API az_status az_archive_extract(const char *archive_utf8, const char *out_dir_utf8, const char *const *entries,
                                    size_t entry_count, const char *password_utf8, size_t password_length,
                                    az_error_info *err_out);

/// @brief Fill the last error for the calling thread.
/// @param err_out Caller-allocated record; struct_size must be preset.
/// @return AZ_OK when an error was written, AZ_FATAL when none is recorded.
AZ_API az_status az_last_error(az_error_info *err_out);

#ifdef __cplusplus
}  /* extern "C" */
#endif
