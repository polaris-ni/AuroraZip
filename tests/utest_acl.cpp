/// @file tests/utest_acl.cpp
/// @brief NTFS attributes + ACL preservation (TASK.md T9.3, FR-CMP-07).
///
/// Windows-only: the test walks a real file, stores it through the update pipeline into
/// zip (0x4453 self-relative SECURITY_DESCRIPTOR + external attribute bits) and 7z
/// (WIN_ATTRIBUTES), then checks the listing and the extracted file. The DACL is compared
/// as SDDL with the auto-inherited marker normalised, because SetFileSecurity does not
/// carry SE_DACL_AUTO_INHERITED across a new file.

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#endif

#include "az/codec/codec.h"
#include "az/extract.h"
#include "az/format/registry.h"
#include "az/fs/enumerate.h"
#include "az/update.h"

#ifndef AZ_INTEROP_DIR
#define AZ_INTEROP_DIR "."
#endif

namespace {

namespace fs = std::filesystem;
using az::format::EntryInfo;
using az::format::Format;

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

#ifdef _WIN32
auto sddl_of(const fs::path &path) -> std::string {
    constexpr DWORD kInfo = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD needed = 0;
    (void)::GetFileSecurityW(path.c_str(), kInfo, nullptr, 0, &needed);
    if (needed == 0) {
        return {};
    }
    std::string raw(needed, '\0');
    DWORD got = 0;
    if (::GetFileSecurityW(path.c_str(), kInfo, raw.data(), needed, &got) == FALSE || got == 0) {
        return {};
    }
    LPWSTR text = nullptr;
    if (::ConvertSecurityDescriptorToStringSecurityDescriptorW(
            raw.data(), SDDL_REVISION_1, kInfo, &text, nullptr) == FALSE) {
        return {};
    }
    const int units = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string out(units > 0 ? static_cast<std::size_t>(units - 1) : 0, '\0');
    if (units > 1) {
        (void)::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), units, nullptr, nullptr);
    }
    ::LocalFree(text);
    return out;
}

/// Strip the SE_DACL_AUTO_INHERITED marker so a re-applied DACL compares by content.
auto normalized_sddl(const std::string &sddl) -> std::string {
    std::string out = sddl;
    const std::string marker = "D:AI";
    const auto at = out.find(marker);
    if (at != std::string::npos) {
        out.erase(at + 2, 2);
    }
    return out;
}
#endif

auto input_from(const az::fs::EnumEntry &entry) -> az::update::Input {
    az::update::Input input;
    input.name = entry.name;
    input.path = entry.path;
    input.kind = entry.kind;
    input.size = entry.size;
    input.mtime = entry.mtime;
    input.mode_bits = entry.mode;
    input.win_attributes = entry.win_attributes;
    input.ntfs_acl = entry.ntfs_acl;
    return input;
}

}  // namespace

int main() {
#ifndef _WIN32
    std::printf("utest_acl: skipped (Windows-only metadata)\n");
    return 0;
#else
    az::codec::register_builtins();
    az::codec::register_thirdparty();
    az::codec::register_lzma();
    az::format::register_builtin_containers();

    const fs::path dir{AZ_INTEROP_DIR};
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    fs::create_directories(dir / "src", ec);

    for (int i = 1; i <= 3; ++i) {
        spit(dir / "src" / ("f" + std::to_string(i) + ".txt"), "payload " + std::to_string(i));
    }
    const fs::path hidden = dir / "src" / "f2.txt";
    expect(::SetFileAttributesW(hidden.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE) != FALSE,
           "the second source file becomes hidden");

    az::fs::EnumOptions options;
    options.base_dir = (dir / "src").string();
    auto walked = az::fs::enumerate({(dir / "src").string()}, options);
    expect(static_cast<bool>(walked), "the source directory enumerates");
    if (!walked) {
        return 1;
    }
    std::vector<az::update::Input> inputs;
    bool saw_hidden = false;
    bool saw_acl = false;
    for (const auto &entry : walked.value().entries) {
        if (entry.kind == az::format::EntryKind::File) {
            saw_hidden = saw_hidden || (entry.win_attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
            saw_acl = saw_acl || !entry.ntfs_acl.empty();
            inputs.push_back(input_from(entry));
        }
    }
    expect(saw_hidden, "enumeration samples FILE_ATTRIBUTE_HIDDEN");
    expect(saw_acl, "enumeration samples the security descriptor");

    const std::string source_sddl = normalized_sddl(sddl_of(hidden));
    expect(!source_sddl.empty(), "the source descriptor prints as SDDL");

    for (const Format format : {Format::Zip, Format::SevenZip}) {
        const fs::path archive = dir / (format == Format::Zip ? "acl.zip" : "acl.7z");
        az::update::Request request;
        request.mode = az::update::Mode::Add;
        request.archive = archive.string();
        request.format = format;
        request.inputs = inputs;
        request.create.codec = "store";
        request.create.solid = false;
        request.create.threads = 1;
        const auto applied = az::update::apply(request);
        expect(static_cast<bool>(applied), "the update pipeline writes the archive");
        if (!applied) {
            std::fprintf(stderr, "  detail: %s\n", applied.error().message.c_str());
            continue;
        }

        az::format::OpenOptions open;
        open.path = archive.string();
        auto reader = az::format::FormatRegistry::instance().open_reader(format, open);
        expect(static_cast<bool>(reader), "the archive reopens");
        if (!reader) {
            continue;
        }
        auto listed = reader.value()->list();
        expect(static_cast<bool>(listed) && listed.value().size() == 3, "all three entries list");
        if (!listed) {
            continue;
        }
        bool list_hidden = false;
        bool list_acl = false;
        for (const EntryInfo &entry : listed.value()) {
            list_hidden = list_hidden || (entry.win_attributes & FILE_ATTRIBUTE_HIDDEN) != 0;
            list_acl = list_acl || !entry.ntfs_acl.empty();
        }
        expect(list_hidden, "the listing carries FILE_ATTRIBUTE_HIDDEN");
        if (format == Format::Zip) {
            expect(list_acl, "the zip listing carries the 0x4453 descriptor");
            const auto found = std::find_if(listed.value().begin(), listed.value().end(),
                                            [](const EntryInfo &entry) { return entry.path.ends_with("f2.txt"); });
            expect(found != listed.value().end() && !found->ntfs_acl.empty(),
                   "the descriptor follows the correct entry");
        }

        const fs::path out = dir / (format == Format::Zip ? "out-zip" : "out-7z");
        az::extract::Request extract;
        extract.archive = archive.string();
        extract.format = format;
        extract.options.mode = az::extract::Mode::Here;
        extract.options.policy = az::extract::Policy::Overwrite;
        extract.options.out_dir = out.string();
        const auto report = az::extract::run(extract);
        expect(static_cast<bool>(report) && !report.value().partial(), "extraction succeeds");
        const fs::path target = out / "f2.txt";
        expect(fs::exists(target), "the hidden file is extracted");
        if (!fs::exists(target)) {
            continue;
        }
        const DWORD attributes = ::GetFileAttributesW(target.c_str());
        expect(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_HIDDEN) != 0,
               "FILE_ATTRIBUTE_HIDDEN is restored");
        if (format == Format::Zip) {
            expect(normalized_sddl(sddl_of(target)) == source_sddl, "the DACL content is restored");
        }
    }

    if (g_failures != 0) {
        std::fprintf(stderr, "%d ACL assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("utest_acl: all assertions passed\n");
    return 0;
#endif
}
