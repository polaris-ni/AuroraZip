#pragma once

/// @file az/az_api.h
/// @brief azapi C ABI: the only way a front-end drives the engine
///        (codespec/ARCHITECTURE.md §3.2, invariant I-2).
///
/// Handles are opaque, strings are UTF-8, structs carry a leading struct_size for
/// binary-compatible growth (append-only, never delete a field).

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

/// @brief Engine build version.
/// @return Static UTF-8 string "zipcore <ver> / azapi <ver>".
AZ_API const char *az_version(void);

/// @brief Wire schema id accepted by az_job_execute.
/// @return Static string, e.g. "az.jobspec.v1".
AZ_API const char *az_jobspec_schema(void);

/// @brief Validate a JobSpec JSON document without executing it.
/// @param jobspec_json UTF-8 JSON text.
/// @param err_out Optional error detail; may be NULL.
/// @return AZ_OK when the document is structurally valid.
AZ_API az_status az_job_validate(const char *jobspec_json, az_error_info *err_out);

/// @brief Fill the last error for the calling thread.
/// @param err_out Caller-allocated record; struct_size must be preset.
/// @return AZ_OK when an error was written, AZ_FATAL when none is recorded.
AZ_API az_status az_last_error(az_error_info *err_out);

/// @brief Execute a compiled task.
/// @param jobspec_json UTF-8 JobSpec JSON.
/// @param err_out Optional error detail; may be NULL.
/// @param task_out Handle written on accepted submission; may be NULL.
/// @return Status class suitable for direct process exit propagation.
AZ_API az_status az_job_execute(const char *jobspec_json, az_error_info *err_out, az_task *task_out);

/// @brief Request cancellation of a running task.
/// @param task Handle from az_job_execute.
/// @return AZ_OK when cancellation was accepted.
AZ_API az_status az_task_cancel(az_task task);

#ifdef __cplusplus
}  /* extern "C" */
#endif
