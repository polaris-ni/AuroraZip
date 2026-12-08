#pragma once

/// @file az/shell/api_host.h
/// @brief Dynamic loader for `azapi.dll` used by azshext (TASK.md T3.3,
///        codespec/specification/04 §1: never statically link the engine into explorer).
///
/// The COM entry points own no engine logic: they compile a JobSpec and call through
/// this small table of C ABI function pointers. Loading is explicit so registration,
/// repair and tests can report a precise failure instead of crashing on import.

#include <memory>
#include <string>

#include "az/az_api.h"

namespace az::shell {

/// @brief One loaded azapi module and its resolved C ABI table.
///
/// Not copyable; one instance per process (or per test) is enough. Destruction
/// unloads the module, so no handle may outlive this object.
class ApiHost {
  public:
    ApiHost();
    ~ApiHost();

    ApiHost(const ApiHost &) = delete;
    auto operator=(const ApiHost &) -> ApiHost & = delete;
    ApiHost(ApiHost &&other) noexcept;
    auto operator=(ApiHost &&other) noexcept -> ApiHost &;

    /// @brief Platform default module name (`azapi.dll` / `libazapi.so`).
    /// @return Static string.
    [[nodiscard]] static auto default_module_name() noexcept -> const char *;

    /// @brief Load the module and resolve every exported function.
    /// @param error Receives a human-readable reason on failure.
    /// @return true when all symbols are available.
    [[nodiscard]] auto load(std::string &error) -> bool;

    /// @brief Load a specific module path (UTF-8).
    /// @param module_name File name or absolute path.
    /// @param error Receives a human-readable reason on failure.
    /// @return true when all symbols are available.
    [[nodiscard]] auto load(const std::string &module_name, std::string &error) -> bool;

    /// @brief Unload the module; safe to call repeatedly.
    void unload() noexcept;

    /// @brief Whether all C ABI symbols are currently resolved.
    [[nodiscard]] auto loaded() const noexcept -> bool;

    [[nodiscard]] auto version() const -> const char *;
    [[nodiscard]] auto jobspec_schema() const -> const char *;
    [[nodiscard]] auto validate(const char *jobspec_json, az_error_info *err_out) const -> az_status;
    [[nodiscard]] auto from_json(const char *jobspec_json, az_error_info *err_out) const -> az_task;
    [[nodiscard]] auto execute(const char *jobspec_json, az_event_cb cb, void *user,
                               az_status *status_out) const -> az_task;
    [[nodiscard]] auto set_password(az_task task, const char *utf8, size_t length, az_error_info *err_out) const
        -> az_status;
    [[nodiscard]] auto start(az_task task, az_event_cb cb, void *user, az_error_info *err_out) const -> az_status;
    [[nodiscard]] auto wait(az_task task, uint32_t timeout_ms, az_error_info *err_out) const -> az_status;
    [[nodiscard]] auto status(az_task task) const -> az_status;
    [[nodiscard]] auto id(az_task task) const -> uint64_t;
    [[nodiscard]] auto cancel(az_task task) const -> az_status;
    [[nodiscard]] auto answer(az_task task, int32_t kind, const char *payload, az_error_info *err_out) const
        -> az_status;
    void free(az_task task) const;
    [[nodiscard]] auto last_error(az_error_info *err_out) const -> az_status;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace az::shell
