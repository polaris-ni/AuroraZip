/// @file src/shell/api_host.cpp
/// @brief Dynamic azapi.dll loader for the shell extension (TASK.md T3.3).
///
/// Every COM entry point eventually calls one of these pointers; no engine symbol is
/// linked into azshext, which keeps explorer.exe free of LZMA tables and codecs
/// (codespec/specification/04 §1, ARCHITECTURE §1).

#include "az/shell/api_host.h"

#include <string>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace az::shell {
namespace {

#if defined(_WIN32)
using ModuleHandle = HMODULE;

auto open_module(const std::string &name, std::string &error, ModuleHandle &out) -> bool {
    int length = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), static_cast<int>(name.size()), nullptr, 0);
    if (length <= 0) {
        error = "cannot convert the module path from UTF-8";
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), static_cast<int>(name.size()), wide.data(), length);
    out = LoadLibraryW(wide.c_str());
    if (out == nullptr) {
        error = "LoadLibraryW failed with code " + std::to_string(GetLastError());
        return false;
    }
    return true;
}

void close_module(ModuleHandle module) noexcept {
    if (module != nullptr) {
        FreeLibrary(module);
    }
}

template <typename T>
auto bind(ModuleHandle module, const char *name, T &out, std::string &error) -> bool {
    const FARPROC symbol = GetProcAddress(module, name);
    if (symbol == nullptr) {
        error = "azapi is missing export " + std::string{name};
        return false;
    }
    out = reinterpret_cast<T>(symbol);
    return true;
}
#else
using ModuleHandle = void *;

auto open_module(const std::string &name, std::string &error, ModuleHandle &out) -> bool {
    out = dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (out == nullptr) {
        const char *why = dlerror();
        error = "dlopen failed: " + std::string{why == nullptr ? "unknown error" : why};
        return false;
    }
    return true;
}

void close_module(ModuleHandle module) noexcept {
    if (module != nullptr) {
        dlclose(module);
    }
}

template <typename T>
auto bind(ModuleHandle module, const char *name, T &out, std::string &error) -> bool {
    void *symbol = dlsym(module, name);
    if (symbol == nullptr) {
        error = "azapi is missing export " + std::string{name};
        return false;
    }
    out = reinterpret_cast<T>(symbol);
    return true;
}
#endif

}  // namespace

struct ApiHost::Impl {
    ModuleHandle module = nullptr;

    decltype(&az_version) version = nullptr;
    decltype(&az_jobspec_schema) jobspec_schema = nullptr;
    decltype(&az_job_validate) validate = nullptr;
    decltype(&az_job_from_json) from_json = nullptr;
    decltype(&az_job_execute) execute = nullptr;
    decltype(&az_job_set_password) set_password = nullptr;
    decltype(&az_task_start) start = nullptr;
    decltype(&az_task_wait) wait = nullptr;
    decltype(&az_task_status) status = nullptr;
    decltype(&az_task_id) id = nullptr;
    decltype(&az_task_cancel) cancel = nullptr;
    decltype(&az_task_answer) answer = nullptr;
    decltype(&az_task_free) free = nullptr;
    decltype(&az_last_error) last_error = nullptr;
};

ApiHost::ApiHost() : impl_(std::make_unique<Impl>()) {}
ApiHost::~ApiHost() { unload(); }

ApiHost::ApiHost(ApiHost &&other) noexcept = default;
auto ApiHost::operator=(ApiHost &&other) noexcept -> ApiHost & = default;

auto ApiHost::default_module_name() noexcept -> const char * {
#if defined(_WIN32)
    return "azapi.dll";
#else
    return "libazapi.so";
#endif
}

auto ApiHost::load(std::string &error) -> bool {
    return load(default_module_name(), error);
}

auto ApiHost::load(const std::string &module_name, std::string &error) -> bool {
    if (impl_ == nullptr) {
        impl_ = std::make_unique<Impl>();
    }
    if (impl_->module != nullptr) {
        return true;
    }
    ModuleHandle module = nullptr;
    if (!open_module(module_name, error, module)) {
        return false;
    }
    Impl table;
    table.module = module;
    const bool ok = bind(module, "az_version", table.version, error) &&
                    bind(module, "az_jobspec_schema", table.jobspec_schema, error) &&
                    bind(module, "az_job_validate", table.validate, error) &&
                    bind(module, "az_job_from_json", table.from_json, error) &&
                    bind(module, "az_job_execute", table.execute, error) &&
                    bind(module, "az_job_set_password", table.set_password, error) &&
                    bind(module, "az_task_start", table.start, error) &&
                    bind(module, "az_task_wait", table.wait, error) &&
                    bind(module, "az_task_status", table.status, error) &&
                    bind(module, "az_task_id", table.id, error) &&
                    bind(module, "az_task_cancel", table.cancel, error) &&
                    bind(module, "az_task_answer", table.answer, error) &&
                    bind(module, "az_task_free", table.free, error) &&
                    bind(module, "az_last_error", table.last_error, error);
    if (!ok) {
        close_module(module);
        return false;
    }
    impl_->module = table.module;
    impl_->version = table.version;
    impl_->jobspec_schema = table.jobspec_schema;
    impl_->validate = table.validate;
    impl_->from_json = table.from_json;
    impl_->execute = table.execute;
    impl_->set_password = table.set_password;
    impl_->start = table.start;
    impl_->wait = table.wait;
    impl_->status = table.status;
    impl_->id = table.id;
    impl_->cancel = table.cancel;
    impl_->answer = table.answer;
    impl_->free = table.free;
    impl_->last_error = table.last_error;
    return true;
}

void ApiHost::unload() noexcept {
    if (impl_ == nullptr || impl_->module == nullptr) {
        return;
    }
    close_module(impl_->module);
    impl_->module = nullptr;
    impl_->version = nullptr;
    impl_->jobspec_schema = nullptr;
    impl_->validate = nullptr;
    impl_->from_json = nullptr;
    impl_->execute = nullptr;
    impl_->set_password = nullptr;
    impl_->start = nullptr;
    impl_->wait = nullptr;
    impl_->status = nullptr;
    impl_->id = nullptr;
    impl_->cancel = nullptr;
    impl_->answer = nullptr;
    impl_->free = nullptr;
    impl_->last_error = nullptr;
}

auto ApiHost::loaded() const noexcept -> bool {
    return impl_ != nullptr && impl_->module != nullptr;
}

auto ApiHost::version() const -> const char * {
    return loaded() ? impl_->version() : nullptr;
}

auto ApiHost::jobspec_schema() const -> const char * {
    return loaded() ? impl_->jobspec_schema() : nullptr;
}

auto ApiHost::validate(const char *jobspec_json, az_error_info *err_out) const -> az_status {
    return loaded() ? impl_->validate(jobspec_json, err_out) : AZ_COMMAND_LINE;
}

auto ApiHost::from_json(const char *jobspec_json, az_error_info *err_out) const -> az_task {
    return loaded() ? impl_->from_json(jobspec_json, err_out) : nullptr;
}

auto ApiHost::execute(const char *jobspec_json, az_event_cb cb, void *user, az_status *status_out) const -> az_task {
    return loaded() ? impl_->execute(jobspec_json, cb, user, status_out) : nullptr;
}

auto ApiHost::set_password(az_task task, const char *utf8, size_t length, az_error_info *err_out) const
    -> az_status {
    return loaded() ? impl_->set_password(task, utf8, length, err_out) : AZ_COMMAND_LINE;
}

auto ApiHost::start(az_task task, az_event_cb cb, void *user, az_error_info *err_out) const -> az_status {
    return loaded() ? impl_->start(task, cb, user, err_out) : AZ_COMMAND_LINE;
}

auto ApiHost::wait(az_task task, uint32_t timeout_ms, az_error_info *err_out) const -> az_status {
    return loaded() ? impl_->wait(task, timeout_ms, err_out) : AZ_COMMAND_LINE;
}

auto ApiHost::status(az_task task) const -> az_status {
    return loaded() ? impl_->status(task) : AZ_COMMAND_LINE;
}

auto ApiHost::id(az_task task) const -> uint64_t {
    return loaded() ? impl_->id(task) : 0;
}

auto ApiHost::cancel(az_task task) const -> az_status {
    return loaded() ? impl_->cancel(task) : AZ_COMMAND_LINE;
}

auto ApiHost::answer(az_task task, int32_t kind, const char *payload, az_error_info *err_out) const -> az_status {
    return loaded() ? impl_->answer(task, kind, payload, err_out) : AZ_COMMAND_LINE;
}

void ApiHost::free(az_task task) const {
    if (loaded()) {
        impl_->free(task);
    }
}

auto ApiHost::last_error(az_error_info *err_out) const -> az_status {
    return loaded() ? impl_->last_error(err_out) : AZ_FATAL;
}

}  // namespace az::shell
