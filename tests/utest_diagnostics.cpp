/// @file tests/utest_diagnostics.cpp
/// @brief Diagnostics module tests (T7.4, FR-DEP-06/08).
///
/// The real crash-dump write runs in a self-spawned child process: with
/// `--crash-self <dir>` this same binary installs the handler and raises an
/// access violation, so the parent can assert a `.dmp` landed and still
/// survive itself.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <windows.h>

#include "az/diagnostics/diagnostics.h"

// Test hook (diagnostics.cpp, live Windows builds only): drive the minidump
// path with a synthetic EXCEPTION_POINTERS so the real MiniDumpWriteDump call
// is exercised without relying on the unhandled-exception filter.
namespace az::diagnostics::detail {
auto force_crash_dump(EXCEPTION_POINTERS *info) -> bool;
}  // namespace az::diagnostics::detail

namespace {

int failures = 0;

void expect(bool condition, const std::string &what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

auto temp_dir(const char *name) -> std::filesystem::path {
  wchar_t base[MAX_PATH];
  GetTempPathW(MAX_PATH, base);
  const auto dir = std::filesystem::path{base} / "azdiag-utest" / name;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

auto read_file(const std::filesystem::path &file) -> std::string {
  std::ifstream in(file, std::ios::binary);
  return std::string{std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>()};
}

/// Child entry: install the handler, then crash hard (never returns cleanly).
auto run_crash_self(const wchar_t *dump_dir) -> int {
  if (!az::diagnostics::install_crash_handler(dump_dir, 5)) {
    return 2;
  }
  volatile int *poison = nullptr;
  *poison = 42;  // deliberate unhandled access violation
  return 0;
}

}  // namespace

auto main(int argc, char **argv) -> int {
  // Self-spawn mode used by the real-crash test below.
  if (argc == 3 && std::string(argv[1]) == "--crash-self") {
    const int wide_len =
        MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, nullptr, 0);
    std::wstring dir(static_cast<std::size_t>(wide_len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, dir.data(), wide_len);
    return run_crash_self(dir.c_str());
  }

  using az::diagnostics::install_crash_handler;
  using az::diagnostics::last_crash_dump;
  using az::diagnostics::record_usage;
  using az::diagnostics::set_usage_enabled;
  using az::diagnostics::usage_enabled;

  // --- usage recording is opt-in (FR-DEP-06): nothing lands until enabled ---
  {
    const auto log = temp_dir("usage-gate") / "usage.jsonl";
    set_usage_enabled(false);
    expect(!usage_enabled(), "usage starts disabled");
    expect(!record_usage(log, "task.extract.ok"),
           "disabled recording drops events");
    expect(!std::filesystem::exists(log),
           "disabled recording creates no file");

    set_usage_enabled(true);
    expect(usage_enabled(), "usage can be enabled");
    expect(record_usage(log, "task.extract.ok"), "enabled recording writes");
    expect(std::filesystem::exists(log), "usage log created on first event");
    set_usage_enabled(false);
  }

  // --- records are bare tags + UTC timestamp, no paths or file contents ---
  {
    const auto log = temp_dir("usage-format") / "usage.jsonl";
    set_usage_enabled(true);
    expect(record_usage(log, "archive.open"), "first tag accepted");
    expect(record_usage(log, "task.compress.fail"), "second tag accepted");
    set_usage_enabled(false);

    const auto body = read_file(log);
    expect(body.find("\"event\":\"archive.open\"") != std::string::npos,
           "record carries the event tag");
    expect(body.find("\"event\":\"task.compress.fail\"") != std::string::npos,
           "second record carries its tag");
    expect(body.find("\"ts\":\"") != std::string::npos,
           "record carries a UTC timestamp");
    // Privacy contract: no drive paths, no separators, no profile fragments.
    expect(body.find(":\\") == std::string::npos, "no drive paths in records");
    expect(body.find('/') == std::string::npos, "no slash paths in records");
    expect(body.find("Users") == std::string::npos,
           "no user profile fragments in records");
  }

  // --- tags that could smuggle paths or free text are rejected unwritten ---
  {
    const auto log = temp_dir("usage-reject") / "usage.jsonl";
    set_usage_enabled(true);
    expect(!record_usage(log, "../evil"), "dot-dot tag rejected");
    expect(!record_usage(log, "has space"), "space tag rejected");
    expect(!record_usage(log, ""), "empty tag rejected");
    expect(!record_usage(log, "quote\"inside"), "quote tag rejected");
    expect(!record_usage(log, std::string(80, 'a')), "overlong tag rejected");
    expect(!std::filesystem::exists(log), "rejected tags write nothing");
    set_usage_enabled(false);
  }

  // --- crash dump discovery: empty dir -> none; newest *.dmp wins ---
  {
    const auto dir = temp_dir("dump-discovery");
    expect(!last_crash_dump(dir).has_value(), "empty dir reports no dumps");
    { std::ofstream(dir / "aurorazip-20260101-000000.dmp") << "old"; }
    { std::ofstream(dir / "aurorazip-20260102-000000.dmp") << "new"; }
    const auto found = last_crash_dump(dir);
    expect(found.has_value(), "existing dump discovered");
    expect(found->filename() == "aurorazip-20260102-000000.dmp",
           "newest dump reported");
  }

  // --- install semantics first: the process holds one filter slot ---
  {
    const auto dir = temp_dir("dump-install");
    expect(install_crash_handler(dir, 5),
           "crash handler installs on a fresh directory");
    expect(!install_crash_handler(dir, 5),
           "second install is refused (single filter slot)");
    EXCEPTION_RECORD record{};
    record.ExceptionCode = 0xC0000005;
    record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_FULL;
    GetThreadContext(GetCurrentThread(), &context);
    EXCEPTION_POINTERS pointers{&record, &context};
    expect(az::diagnostics::detail::force_crash_dump(&pointers),
           "forced dump write succeeds");
    const auto forced = last_crash_dump(dir);
    expect(forced.has_value(), "forced run produced a minidump");
    if (forced.has_value()) {
      expect(forced->extension() == ".dmp", "forced artifact is a .dmp");
      std::error_code ec;
      expect(std::filesystem::file_size(*forced, ec) > 0,
             "forced minidump is non-empty");
    }
  }

  // --- end-to-end self-spawned child crash (skipped when a JIT debugger is
  //     registered: developer machines route unhandled exceptions through
  //     vsjitdebugger before the user filter ever runs) ---
  // (The forced-dump run above already drove MiniDumpWriteDump; the child
  //  test covers the real filter->dump chain on machines without a JIT.)
  {
    char jit[512] = {0};
    DWORD jit_len = sizeof(jit);
    const bool jit_registered =
        RegGetValueA(HKEY_LOCAL_MACHINE,
                     "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\AeDebug",
                     "Debugger", RRF_RT_REG_SZ, nullptr, jit, &jit_len) ==
            ERROR_SUCCESS &&
        jit[0] != '\0';
    if (jit_registered) {
      std::cout << "skip: real-crash test (JIT debugger registered)\n";
    } else {
      const auto dir = temp_dir("dump-real");
      wchar_t exe[MAX_PATH];
      expect(GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0,
             "resolve self path for child spawn");
      const std::wstring cmd =
          std::wstring(L"\"") + exe + L"\" --crash-self \"" + dir.wstring() +
          L"\"";
      STARTUPINFOW si{};
      si.cb = sizeof(si);
      PROCESS_INFORMATION pi{};
      std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
      mutable_cmd.push_back(L'\0');
      const BOOL spawned = CreateProcessW(nullptr, mutable_cmd.data(), nullptr,
                                          nullptr, FALSE, 0, nullptr, nullptr,
                                          &si, &pi);
      expect(spawned != FALSE, "child process spawned");
      if (spawned != FALSE) {
        WaitForSingleObject(pi.hProcess, 15000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        expect(code != 0u, "child died from the unhandled exception");
        const auto found = last_crash_dump(dir);
        expect(found.has_value(), "child produced a minidump");
        if (found.has_value()) {
          expect(found->extension() == ".dmp", "artifact is a .dmp");
          std::error_code ec;
          expect(std::filesystem::file_size(*found, ec) > 0,
                 "minidump is non-empty");
        }
      }
    }
  }

  if (failures == 0) {
    std::cout << "utest_diagnostics: all checks passed\n";
    return 0;
  }
  std::cerr << "utest_diagnostics: " << failures << " failure(s)\n";
  return 1;
}
