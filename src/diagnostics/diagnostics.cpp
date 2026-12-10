/// @file src/diagnostics/diagnostics.cpp
/// @brief Crash-report and anonymous-usage diagnostics (ARCH §6, FR-DEP-06).
///
/// Windows implementation: unhandled-exception filter writing a minidump via
/// dbghelp, plus an opt-in JSON-Lines usage log. Compiled to no-ops when
/// `AZ_ENABLE_DIAGNOSTICS` is OFF ("compile-time removable", ARCH §6); the
/// stub builds keep zero dbghelp references so the removal actually shrinks
/// the binary and its dependencies.

#include "az/diagnostics/diagnostics.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#if defined(AZ_ENABLE_DIAGNOSTICS) && AZ_ENABLE_DIAGNOSTICS
#define AZ_DIAGNOSTICS_LIVE 1
#else
#define AZ_DIAGNOSTICS_LIVE 0
#endif

#if AZ_DIAGNOSTICS_LIVE && defined(_WIN32)
#define AZ_DIAGNOSTICS_WIN 1
#include <windows.h>
#include <dbghelp.h>
#else
#define AZ_DIAGNOSTICS_WIN 0
#endif

namespace az::diagnostics {

namespace {

/// @brief Event tags allow exactly these characters (bare identifiers only,
///        no separators that could smuggle paths or free text).
[[nodiscard]] auto valid_event_tag(std::string_view event) -> bool {
  if (event.empty() || event.size() > 64) {
    return false;
  }
  for (const char c : event) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

#if AZ_DIAGNOSTICS_WIN

struct CrashHandlerState {
  std::filesystem::path dump_dir;
  std::size_t keep_dumps = 5;
};

CrashHandlerState g_crash;                     // set once by install_crash_handler
bool g_crash_installed = false;                // guards the single filter slot
std::mutex g_usage_mutex;                      // serializes usage log appends
bool g_usage_enabled = false;                  // default off (FR-DEP-06)

/// @brief UTC timestamp "yyyymmdd-hhmmss" for dump file names.
[[nodiscard]] auto utc_stamp() -> std::wstring {
  SYSTEMTIME st{};
  GetSystemTime(&st);
  wchar_t buf[32];
  swprintf_s(buf, L"%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
  return buf;
}

/// @brief Enumerate `*.dmp` files under a directory, oldest first.
[[nodiscard]] auto dump_files(const std::filesystem::path &dir)
    -> std::vector<std::filesystem::path> {
  std::error_code ec;
  std::vector<std::filesystem::path> found;
  for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
    if (entry.is_regular_file() && entry.path().extension() == L".dmp") {
      found.push_back(entry.path());
    }
  }
  std::sort(found.begin(), found.end(),
            [](const auto &a, const auto &b) { return a < b; });
  return found;
}

/// @brief Write one minidump for @p info under the configured dump dir and
///        prune old dumps. Shared by the exception filter and by tests that
///        drive the dump path with a synthetic exception context (the JIT
///        debugger registered on a developer machine swallows unhandled
///        exceptions before the user filter ever runs).
[[nodiscard]] auto write_crash_dump(EXCEPTION_POINTERS *info) -> bool {
  const std::filesystem::path file =
      g_crash.dump_dir / (L"aurorazip-" + utc_stamp() + L".dmp");
  const HANDLE process = GetCurrentProcess();
  const DWORD process_id = GetCurrentProcessId();
  bool written = false;
  // dbghelp is documented for in-filter use; nothing else runs here.
  if (const HANDLE dump = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
      dump != INVALID_HANDLE_VALUE) {
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = GetCurrentThreadId();
    mei.ExceptionPointers = info;
    mei.ClientPointers = FALSE;
    written = MiniDumpWriteDump(process, process_id, dump, MiniDumpNormal, &mei,
                                nullptr, nullptr) != FALSE;
    CloseHandle(dump);
  }
  if (!written) {
    std::error_code ec;
    std::filesystem::remove(file, ec);
    return false;
  }
  // Keep at most keep_dumps newest dumps.
  const auto dumps = dump_files(g_crash.dump_dir);
  const std::size_t keep = std::max<std::size_t>(1, g_crash.keep_dumps);
  if (dumps.size() > keep) {
    for (std::size_t i = 0; i + keep < dumps.size(); ++i) {
      std::error_code ec;
      std::filesystem::remove(dumps[i], ec);
    }
  }
  return true;
}

/// @brief Top-level filter: write one minidump, prune old ones, terminate.
auto WINAPI crash_filter(EXCEPTION_POINTERS *info) -> LONG {
  write_crash_dump(info);
  return EXCEPTION_EXECUTE_HANDLER;
}

#endif  // AZ_DIAGNOSTICS_WIN

}  // namespace

namespace detail {

/// @brief Test hook: drive the minidump path with a synthetic context.
///        Windows-only, live builds only; resolved at link time.
auto force_crash_dump(EXCEPTION_POINTERS *info) -> bool {
#if AZ_DIAGNOSTICS_WIN
  return write_crash_dump(info);
#else
  (void)info;
  return false;
#endif
}

}  // namespace az::diagnostics::detail

auto install_crash_handler(const std::filesystem::path &dump_dir,
                           std::size_t keep_dumps) -> bool {
#if AZ_DIAGNOSTICS_WIN
  if (g_crash_installed) {
    return false;
  }
  std::error_code ec;
  std::filesystem::create_directories(dump_dir, ec);
  if (ec) {
    return false;
  }
  g_crash.dump_dir = dump_dir;
  g_crash.keep_dumps = keep_dumps;
  SetUnhandledExceptionFilter(crash_filter);
  g_crash_installed = true;
  return true;
#else
  (void)dump_dir;
  (void)keep_dumps;
  return false;
#endif
}

auto last_crash_dump(const std::filesystem::path &dump_dir)
    -> std::optional<std::filesystem::path> {
#if AZ_DIAGNOSTICS_WIN
  const auto dumps = dump_files(dump_dir);
  if (dumps.empty()) {
    return std::nullopt;
  }
  return dumps.back();
#else
  (void)dump_dir;
  return std::nullopt;
#endif
}

auto set_usage_enabled(const bool enabled) -> void {
#if AZ_DIAGNOSTICS_WIN
  std::lock_guard lock(g_usage_mutex);
  g_usage_enabled = enabled;
#else
  (void)enabled;
#endif
}

auto usage_enabled() -> bool {
#if AZ_DIAGNOSTICS_WIN
  std::lock_guard lock(g_usage_mutex);
  return g_usage_enabled;
#else
  return false;
#endif
}

auto record_usage(const std::filesystem::path &log_file,
                  const std::string_view event) -> bool {
#if AZ_DIAGNOSTICS_WIN
  {
    std::lock_guard lock(g_usage_mutex);
    if (!g_usage_enabled) {
      return false;  // opt-in only; dropped without touching the disk
    }
  }
  if (!valid_event_tag(event)) {
    return false;
  }
  // UTC timestamp so cross-timezone sessions sort naturally.
  SYSTEMTIME st{};
  GetSystemTime(&st);
  char ts[32];
  snprintf(ts, sizeof(ts), "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear,
           st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  FILE *out = nullptr;
  if (_wfopen_s(&out, log_file.c_str(), L"ab") != 0 || out == nullptr) {
    return false;
  }
  const std::string record =
      std::string("{\"ts\":\"") + ts + "\",\"event\":\"" +
      std::string(event) + "\"}\n";
  const bool ok =
      fwrite(record.data(), 1, record.size(), out) == record.size() &&
      fflush(out) == 0;
  fclose(out);
  return ok;
#else
  (void)log_file;
  (void)event;
  return false;
#endif
}

}  // namespace az::diagnostics
