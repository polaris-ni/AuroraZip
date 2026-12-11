/// @file src/core/tools/scan.cpp
/// @brief Optional Defender command-line pre-scan (FR-EXT-08).

#include "az/tools/scan.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <system_error>
#include <vector>

#include "az/io/path.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace az::tools {
namespace {

namespace fs = std::filesystem;

#ifdef _WIN32

auto wide_to_utf8(const std::wstring &text) -> std::string {
    if (text.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

auto utf8_to_wide(const std::string &text) -> std::wstring {
    if (text.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

auto env_path(const wchar_t *name) -> fs::path {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return {};
    }
    std::wstring value(static_cast<std::size_t>(needed), L'\0');
    const DWORD written = GetEnvironmentVariableW(name, value.data(), needed);
    if (written == 0 || written >= needed) {
        return {};
    }
    value.resize(written);
    return fs::path{value};
}

/// @brief Quote one Windows command-line argument (CommandLineToArgvW rules).
auto quote_argument(const std::wstring &argument) -> std::wstring {
    if (argument.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return argument;
    }
    std::wstring out;
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, L'\\');
        backslashes = 0;
        out.push_back(ch);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

#endif

}  // namespace

auto default_scanner() -> std::string {
#ifdef _WIN32
    const fs::path program_files = env_path(L"ProgramFiles");
    if (!program_files.empty()) {
        const fs::path classic = program_files / L"Windows Defender" / L"MpCmdRun.exe";
        std::error_code ec;
        if (fs::is_regular_file(classic, ec) && !ec) {
            return io::to_utf8(classic);
        }
    }
    const fs::path program_data = env_path(L"ProgramData");
    if (!program_data.empty()) {
        const fs::path platform = program_data / L"Microsoft" / L"Windows Defender" / L"Platform";
        std::error_code ec;
        fs::path best;
        for (fs::directory_iterator it{platform, ec}, end; !ec && it != end; it.increment(ec)) {
            const fs::path candidate = it->path() / L"MpCmdRun.exe";
            std::error_code file_ec;
            if (!fs::is_regular_file(candidate, file_ec) || file_ec) {
                continue;
            }
            if (best.empty() || it->path().filename().wstring() > best.parent_path().filename().wstring()) {
                best = candidate;
            }
        }
        if (!best.empty()) {
            return io::to_utf8(best);
        }
    }
    return {};
#else
    return {};
#endif
}

auto scan_file(const std::string &path, const ScanSettings &settings) -> ScanResult {
    ScanResult result;
    result.exit_code = -1;
#ifdef _WIN32
    const std::string scanner = settings.command.empty() ? default_scanner() : settings.command;
    result.scanner = scanner;
    if (scanner.empty()) {
        result.verdict = ScanVerdict::Unavailable;
        result.message = "no Windows Defender command line found";
        return result;
    }
    std::error_code ec;
    if (!fs::is_regular_file(io::to_path(scanner), ec) || ec) {
        result.verdict = ScanVerdict::Unavailable;
        result.message = "scanner executable does not exist";
        return result;
    }

    const std::wstring executable = utf8_to_wide(scanner);
    const std::wstring archive = utf8_to_wide(io::to_utf8(io::to_path(path)));
    std::wstring command = quote_argument(executable) +
                           L" -Scan -ScanType 3 -File " + quote_argument(archive) +
                           L" -DisableRemediation";
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');

    STARTUPINFOW start_info{};
    start_info.cb = sizeof(start_info);
    PROCESS_INFORMATION process_info{};
    const BOOL started = CreateProcessW(executable.c_str(), mutable_command.data(), nullptr, nullptr,
                                        FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start_info,
                                        &process_info);
    if (started == FALSE) {
        result.verdict = ScanVerdict::Failed;
        result.message = "cannot start the scanner process";
        return result;
    }

    const DWORD timeout = settings.timeout_ms == 0 ? 60000U : settings.timeout_ms;
    const DWORD waited = WaitForSingleObject(process_info.hProcess, timeout);
    if (waited == WAIT_TIMEOUT) {
        (void)TerminateProcess(process_info.hProcess, 0xFFFFFFFFU);
        (void)WaitForSingleObject(process_info.hProcess, 5000);
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        result.verdict = ScanVerdict::Failed;
        result.message = "scanner timed out";
        return result;
    }
    if (waited != WAIT_OBJECT_0) {
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        result.verdict = ScanVerdict::Failed;
        result.message = "cannot wait for the scanner process";
        return result;
    }

    DWORD exit_code = 0;
    if (GetExitCodeProcess(process_info.hProcess, &exit_code) == FALSE) {
        exit_code = 0xFFFFFFFFU;
    }
    CloseHandle(process_info.hThread);
    CloseHandle(process_info.hProcess);
    result.exit_code = static_cast<int>(exit_code);
    if (exit_code == 0) {
        result.verdict = ScanVerdict::Clean;
        result.message = "scan clean";
    } else if (exit_code == 2) {
        result.verdict = ScanVerdict::Threat;
        result.message = "scanner reported a threat (exit code 2)";
    } else {
        result.verdict = ScanVerdict::Failed;
        result.message = "scanner returned an unexpected exit code";
    }
    return result;
#else
    (void)path;
    (void)settings;
    result.verdict = ScanVerdict::Unavailable;
    result.message = "antivirus scanning is only wired for Windows Defender";
    return result;
#endif
}

}  // namespace az::tools
