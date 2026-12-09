/// @file tests/utest_gui_archive.cpp
/// @brief GUI archive bridge tests (TASK.md T5.7, 03-gui.md §3/§4).
///
/// Two behaviours the front-end depends on and nothing more:
///  - `list_archive` turns a real container into the plain `EntryInfo` snapshot
///  the
///    list model consumes, including directory flags and nested names;
///  - `extract_entries` materialises exactly the dragged names (a directory
///  takes its
///    subtree), so a drag-out hands the OS real files instead of placeholders.
///
/// The fixtures are built here through the engine writer (zip + 7z), then read
/// back through the same C ABI the GUI uses, so the test exercises the bridge
/// rather than the engine internals.

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "az/engine.h"
#include "az/format/archive.h"
#include "az/format/format.h"
#include "az/format/registry.h"
#include "gui/archive_io.h"

namespace {

namespace fs = std::filesystem;
using az::format::EntryKind;
using az::format::Format;

int g_failures = 0;

void expect(bool condition, const std::string &what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

auto work_dir() -> fs::path {
    const fs::path dir = fs::temp_directory_path() / "aurora_gui_archive_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

struct Spec {
    std::string name;
    EntryKind kind = EntryKind::File;
    std::string payload;
};

auto dir_entry(std::string name) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.kind = EntryKind::Directory;
    return spec;
}

auto file_entry(std::string name, std::string payload) -> Spec {
    Spec spec;
    spec.name = std::move(name);
    spec.payload = std::move(payload);
    return spec;
}

void build_archive(const fs::path &path, Format format, const std::vector<Spec> &specs) {
    az::format::CreateOptions options;
    auto created = az::format::FormatRegistry::instance().create_writer(format, path.string(), options);
    if (!created) {
        expect(false, "cannot create writer for " + path.string());
        return;
    }
    az::format::IArchiveWriter &writer = *created.value();
    for (const auto &spec : specs) {
        az::format::EntryInfo info;
        info.path = spec.name;
        info.kind = spec.kind;
        info.size = spec.kind == EntryKind::File ? static_cast<std::int64_t>(spec.payload.size()) : 0;
        auto source =
            az::format::make_memory_reader(std::vector<std::uint8_t>(spec.payload.begin(), spec.payload.end()));
        auto added = writer.add(info, *source);
        if (!added) {
            expect(false, "cannot add " + spec.name);
        }
    }
    expect(static_cast<bool>(writer.finish()), "archive finish: " + path.string());
}

auto find_entry(const std::vector<azgui::EntryInfo> &entries, const std::string &name) -> const azgui::EntryInfo * {
    for (const auto &entry : entries) {
        if (entry.name == name) {
            return &entry;
        }
    }
    return nullptr;
}

auto slurp(const fs::path &path) -> std::string {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// @brief Listing: names, directory flags and sizes arrive as the model
/// expects.
void test_list(const fs::path &dir) {
    const fs::path archive = dir / "list.zip";
    build_archive(archive, Format::Zip,
                  {dir_entry("docs"), file_entry("docs/a.txt", "alpha"), file_entry("b.bin", "0123456789")});

    auto listed = azgui::list_archive(archive.string(), nullptr);
    expect(listed.error.empty(), "listing a real archive reports no error");
    expect(listed.status == 0, "listing reports AZ_OK");
    expect(listed.entries.size() == 3, "three entries are reported");

    const azgui::EntryInfo *directory = find_entry(listed.entries, "docs");
    expect(directory != nullptr && directory->directory, "the directory flag survives the bridge");
    const azgui::EntryInfo *nested = find_entry(listed.entries, "docs/a.txt");
    expect(nested != nullptr && !nested->directory && nested->size == 5, "the nested file size survives");
    const azgui::EntryInfo *flat = find_entry(listed.entries, "b.bin");
    expect(flat != nullptr && flat->size == 10, "the top-level file size survives");

    auto missing = azgui::list_archive((dir / "absent.zip").string(), nullptr);
    expect(!missing.error.empty(), "a missing archive reports an error");
    expect(missing.entries.empty(), "a failed listing carries no entries");

    // Seven-zip goes through the same bridge (different container, same
    // snapshot).
    const fs::path seven = dir / "list.7z";
    build_archive(seven, Format::SevenZip, {file_entry("solo.txt", "payload")});
    auto seven_listed = azgui::list_archive(seven.string(), nullptr);
    expect(seven_listed.error.empty() && seven_listed.entries.size() == 1, "the bridge works for 7z as well");
}

/// @brief Materialisation: only the dragged names land, directories bring their
/// subtree.
void test_extract(const fs::path &dir) {
    const fs::path archive = dir / "drag.zip";
    build_archive(archive, Format::Zip,
                  {dir_entry("docs"), file_entry("docs/a.txt", "alpha"), file_entry("docs/sub/b.txt", "beta"),
                   file_entry("other.txt", "gamma")});

    auto materialised = azgui::extract_entries(archive.string(), (dir / "drag_file").string(), {"docs/a.txt"}, nullptr);
    expect(materialised.ok, "a file drag materialises");
    expect(slurp(dir / "drag_file" / "docs" / "a.txt") == "alpha", "the dragged file is on disk");
    expect(!fs::exists(dir / "drag_file" / "docs" / "sub" / "b.txt"), "a sibling stays out");
    expect(!fs::exists(dir / "drag_file" / "other.txt"), "an unrelated entry stays out");

    auto subtree = azgui::extract_entries(archive.string(), (dir / "drag_dir").string(), {"docs"}, nullptr);
    expect(subtree.ok, "a directory drag materialises");
    expect(slurp(dir / "drag_dir" / "docs" / "a.txt") == "alpha", "the subtree file is on disk");
    expect(slurp(dir / "drag_dir" / "docs" / "sub" / "b.txt") == "beta", "the nested file is on disk");
    expect(!fs::exists(dir / "drag_dir" / "other.txt"), "the subtree drag excludes other roots");

    auto broken =
        azgui::extract_entries((dir / "absent.zip").string(), (dir / "drag_absent").string(), {"docs/a.txt"}, nullptr);
    expect(!broken.ok, "a missing archive fails the materialisation");
    expect(!broken.error.empty(), "the failure carries text for the status bar");
}

}  // namespace

/// @brief Test entry.
/// @return Number of failed assertions.
auto main() -> int {
    try {
        az::engine_init();
        const fs::path dir = work_dir();
        test_list(dir);
        test_extract(dir);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "FAIL: unexpected exception: %s\n", error.what());
        ++g_failures;
    }
    if (g_failures == 0) {
        std::printf("utest_gui_archive: all checks passed\n");
    }
    return g_failures;
}
