/// @file tests/utest_security.cpp
/// @brief Content-risk tests (TASK.md T2.5, FR-SEC-04 / FR-SEC-08, 05 §2/§5).
///
/// Three areas:
///  - password strength bands: the meter is advisory, so the cases pin ordering and the
///    documented cliffs (empty, short, common word, long mixed, repeated run);
///  - extension resolution: what the Windows loader ignores (trailing dots, alternate
///    streams, path prefixes) must not be able to hide an executable name;
///  - extract wiring: the scan emits one Warning per flagged entry, lists them in the
///    report, and `RiskyPolicy::skip` drops exactly those entries.

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "az/codec/codec.h"
#include "az/extract.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "az/security/risky.h"
#include "az/security/strength.h"

#ifndef AZ_SECURITY_DIR
#define AZ_SECURITY_DIR "."
#endif

namespace {

namespace fs = std::filesystem;
using az::AzErrorCode;
using az::extract::Report;
using az::format::EntryInfo;
using az::format::EntryKind;
using az::format::Format;
using az::security::RiskyPolicy;
using az::security::Strength;

int g_failures = 0;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables): 断言计数按本测试框架惯例集中一处

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto work_dir() -> fs::path {
    const fs::path root{AZ_SECURITY_DIR};
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    return root;
}

void build_zip(const fs::path &path, const std::vector<std::pair<std::string, std::string>> &files) {
    az::format::CreateOptions options;
    auto created = az::format::FormatRegistry::instance().create_writer(Format::Zip, path.string(), options);
    if (!created) {
        expect(false, "cannot create writer for " + path.string());
        return;
    }
    az::format::IArchiveWriter &writer = *created.value();
    for (const auto &[name, payload] : files) {
        EntryInfo info;
        info.path = name;
        info.kind = EntryKind::File;
        info.size = static_cast<int64_t>(payload.size());
        auto source = az::format::make_memory_reader(std::vector<uint8_t>(payload.begin(), payload.end()));
        if (auto added = writer.add(info, *source); !added) {
            expect(false, "cannot add " + name + ": " + added.error().message);
            return;
        }
    }
    if (auto finished = writer.finish(); !finished) {
        expect(false, "cannot finish " + path.string() + ": " + finished.error().message);
    }
}

void test_strength_bands() {
    using az::security::assess;
    expect(assess("").level == Strength::Empty, "empty password is Empty");
    expect(assess("abc").level != Strength::Strong && assess("abc").level != Strength::VeryStrong,
           "a three-letter password is never strong");
    expect(assess("password").level != Strength::Strong && assess("password").level != Strength::VeryStrong,
           "a shipped default word is not strong");
    expect(assess("Tr0ub4dor&3xKq").score > assess("tr0ub4dor").score, "classes raise the score");
    expect(assess("aaaaaaaaaaaaaaaa").level != Strength::VeryStrong, "a repeated run is penalised");
    expect(assess("1234567890123456").level != Strength::VeryStrong, "a sequence is penalised");
    const auto long_mixed = assess("Correct-Horse-Battery-Staple-42");
    expect(long_mixed.level == Strength::Strong || long_mixed.level == Strength::VeryStrong,
           "a long mixed passphrase reaches the top half");
    expect(long_mixed.score >= az::security::strength_floor(Strength::Strong), "score respects the documented floor");
    for (int i = 0; i < 6; ++i) {
        const auto level = static_cast<Strength>(i);
        expect(az::security::strength_slug(level) != nullptr, "every band has a slug");
    }
    expect(std::string{az::security::strength_slug(Strength::VeryWeak)} == "very-weak", "slug is stable");
}

void test_extension_resolution() {
    using az::security::extension_of;
    expect(extension_of("a/b/Setup.EXE") == "exe", "extension is lowercased");
    expect(extension_of("dir.with.dots/file.txt") == "txt", "dots in directories do not count");
    expect(extension_of("evil.exe.") == "exe", "a trailing dot does not hide the extension");
    expect(extension_of("evil.exe   ") == "exe", "trailing spaces do not hide the extension");
    expect(extension_of("evil.exe:hidden") == "exe", "an alternate stream does not hide the extension");
    expect(extension_of("README").empty(), "a name without a dot has no extension");
    expect(extension_of(".gitignore").empty(), "a leading dot is not an extension");
}

void test_policy_matching() {
    RiskyPolicy policy;
    expect(az::security::is_risky("a/setup.exe", policy), "exe is risky");
    expect(az::security::is_risky("a/x.ps1", policy), "ps1 is risky");
    expect(!az::security::is_risky("a/readme.txt", policy), "txt is not risky");
    policy.extra = az::security::parse_extension_list("*.xyz, foo");
    expect(az::security::is_risky("a/data.xyz", policy), "extra extensions widen the net");
    expect(az::security::is_risky("a/data.FOO", policy), "extra extensions are normalized");
    policy.allowed = {"exe"};
    expect(!az::security::is_risky("a/setup.exe", policy), "allowed extensions narrow the net");
    policy.warn = false;
    expect(!az::security::is_risky("a/setup.exe", policy), "warn=false disables the scan");
    const auto flagged = az::security::flagged({"a.exe", "b.txt", "c.bat", "a.exe"}, RiskyPolicy{});
    expect(flagged.size() == 2, "flagged de-duplicates");
}

void test_extract_warns() {
    const fs::path dir = work_dir() / "warn";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path archive = dir / "mixed.zip";
    build_zip(archive, {{"readme.txt", "hello"}, {"setup.exe", "MZ"}, {"tool/run.bat", "echo hi"}});

    az::EventStream stream;
    std::vector<std::string> warned;
    std::vector<AzErrorCode> codes;
    auto subscription = stream.subscribe([&warned, &codes](const az::AzEvent &event) {
        if (event.kind == az::AzEventKind::Warning) {
            warned.push_back(event.item);
            codes.push_back(event.code);
        }
    });

    az::extract::Request request;
    request.archive = archive.string();
    request.format = Format::Zip;
    request.options.mode = az::extract::Mode::Here;
    request.options.out_dir = (dir / "out").string();
    request.options.policy = az::extract::Policy::Overwrite;
    RiskyPolicy policy;
    request.options.risky = &policy;
    request.events = &stream;
    auto ran = az::extract::run(request);
    expect(static_cast<bool>(ran), "extraction succeeds with warnings");
    if (!ran) {
        return;
    }
    const Report &report = ran.value();
    expect(report.risky.size() == 2, "two entries are flagged");
    expect(warned.size() == 2, "one warning event per flagged entry");
    expect(codes.size() == 2 && codes[0] == AzErrorCode::RiskyEntry, "the warnings carry the risky-entry code");
    expect(report.extracted == 3, "flagged entries are still extracted when skip is off");
    expect(fs::exists(dir / "out" / "setup.exe"), "the executable landed");
}

void test_extract_skip() {
    const fs::path dir = work_dir() / "skip";
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path archive = dir / "mixed.zip";
    build_zip(archive, {{"readme.txt", "hello"}, {"setup.exe", "MZ"}, {"tool/run.bat", "echo hi"}});

    az::extract::Request request;
    request.archive = archive.string();
    request.format = Format::Zip;
    request.options.mode = az::extract::Mode::Here;
    request.options.out_dir = (dir / "out").string();
    request.options.policy = az::extract::Policy::Overwrite;
    RiskyPolicy policy;
    policy.skip = true;
    request.options.risky = &policy;
    auto ran = az::extract::run(request);
    expect(static_cast<bool>(ran), "extraction succeeds when risky entries are skipped");
    if (!ran) {
        return;
    }
    const Report &report = ran.value();
    expect(report.risky.size() == 2, "the report still names what was dropped");
    expect(report.risky_skipped == 2, "two entries were dropped");
    expect(report.extracted == 1, "only the harmless entry landed");
    expect(!fs::exists(dir / "out" / "setup.exe"), "the executable did not land");
    expect(fs::exists(dir / "out" / "readme.txt"), "the text file landed");
}

}  // namespace

int main() {
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::codec::register_lzma();
    az::format::register_builtin_containers();
    test_strength_bands();
    test_extension_resolution();
    test_policy_matching();
    test_extract_warns();
    test_extract_skip();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("utest_security: all checks passed\n");
    return 0;
}
