/// @file tests/utest_scan.cpp
/// @brief Advisory pre-scan hook (TASK.md T9.3, FR-EXT-08).
///
/// A fake scanner encodes its verdict in the scanned file's first byte, so exit-code
/// mapping, the timeout path and the "no scanner" path are all pinned without touching
/// a real Defender installation. Every non-clean verdict must degrade to a warning.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "az/tools/scan.h"

#ifndef AZ_FAKE_SCANNER
#define AZ_FAKE_SCANNER ""
#endif
#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

void spit(const fs::path &path, const std::string &bytes) {
    std::ofstream stream(path, std::ios::binary);
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

}  // namespace

int main() {
    const fs::path dir{AZ_INTEROP_DIR};
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    az::tools::ScanSettings settings;
    settings.command = AZ_FAKE_SCANNER;
    settings.timeout_ms = 5000;

    const std::string clean_path = (dir / "clean.bin").string();
    spit(dir / "clean.bin", "Cpayload");
    const auto clean = az::tools::scan_file(clean_path, settings);
    expect(clean.verdict == az::tools::ScanVerdict::Clean, "exit 0 maps to Clean");
    expect(clean.exit_code == 0, "the clean exit code is reported");

    spit(dir / "threat.bin", "Tpayload");
    const auto threat = az::tools::scan_file((dir / "threat.bin").string(), settings);
    expect(threat.verdict == az::tools::ScanVerdict::Threat, "exit 2 maps to Threat");
    expect(threat.exit_code == 2, "the threat exit code is reported");

    spit(dir / "failed.bin", "Fpayload");
    const auto failed = az::tools::scan_file((dir / "failed.bin").string(), settings);
    expect(failed.verdict == az::tools::ScanVerdict::Failed, "an unexpected exit code maps to Failed");

    settings.timeout_ms = 300;
    spit(dir / "hang.bin", "Hpayload");
    const auto started = std::chrono::steady_clock::now();
    const auto timed_out = az::tools::scan_file((dir / "hang.bin").string(), settings);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    expect(timed_out.verdict == az::tools::ScanVerdict::Failed, "a stuck scanner is a warning, not a block");
    expect(elapsed < 5000, "the wait is bounded by the configured timeout");
    expect(timed_out.message.find("timed out") != std::string::npos, "the timeout is named in the message");

    settings.command = (dir / "does-not-exist.exe").string();
    const auto missing = az::tools::scan_file(clean_path, settings);
    expect(missing.verdict == az::tools::ScanVerdict::Unavailable, "a missing scanner is Unavailable");

    settings.command.clear();
    const std::string detected = az::tools::default_scanner();
    const auto auto_detected = az::tools::scan_file(clean_path, settings);
    expect(detected.empty() ? auto_detected.verdict == az::tools::ScanVerdict::Unavailable
                            : auto_detected.scanner == detected,
           "auto-detection either finds Defender or degrades honestly");

    settings.command = AZ_FAKE_SCANNER;
    settings.timeout_ms = 5000;
    const auto missing_file = az::tools::scan_file((dir / "no-such-archive.bin").string(), settings);
    expect(missing_file.verdict == az::tools::ScanVerdict::Failed, "a missing target file is not a clean verdict");

    if (g_failures != 0) {
        std::fprintf(stderr, "%d scan assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_scan: all assertions passed\n");
    return 0;
}
