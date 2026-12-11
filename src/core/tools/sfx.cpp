/// @file src/core/tools/sfx.cpp
/// @brief Unsigned SFX packaging: PE overlay + footer (FR-FMT-03).

#include "az/tools/sfx.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "az/io/path.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace az::tools {
namespace {

namespace fs = std::filesystem;

constexpr std::array<char, 8> kSfxMagic{'A', 'Z', 'S', 'F', 'X', '0', '1', '\n'};
constexpr std::size_t kFooterSize = 48;

auto put_u32(std::uint8_t *out, std::uint32_t value) -> void {
    out[0] = static_cast<std::uint8_t>(value);
    out[1] = static_cast<std::uint8_t>(value >> 8);
    out[2] = static_cast<std::uint8_t>(value >> 16);
    out[3] = static_cast<std::uint8_t>(value >> 24);
}

auto put_u64(std::uint8_t *out, std::uint64_t value) -> void {
    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<std::uint8_t>(value >> (i * 8));
    }
}

auto get_u32(const std::uint8_t *in) -> std::uint32_t {
    return static_cast<std::uint32_t>(in[0]) | (static_cast<std::uint32_t>(in[1]) << 8) |
           (static_cast<std::uint32_t>(in[2]) << 16) | (static_cast<std::uint32_t>(in[3]) << 24);
}

auto get_u64(const std::uint8_t *in) -> std::uint64_t {
    std::uint64_t value = 0;
    for (int i = 7; i >= 0; --i) {
        value = (value << 8) | in[i];
    }
    return value;
}

auto seek_file(std::FILE *file, std::uint64_t offset) -> bool {
#ifdef _WIN32
    return _fseeki64(file, static_cast<__int64>(offset), SEEK_SET) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

auto copy_stream(std::FILE *from, std::FILE *to, std::uint64_t bytes) -> bool {
    std::array<std::uint8_t, 1U << 16U> buffer{};
    std::uint64_t left = bytes;
    while (left > 0) {
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(left, buffer.size()));
        const std::size_t got = std::fread(buffer.data(), 1, want, from);
        if (got != want) {
            return false;
        }
        if (std::fwrite(buffer.data(), 1, got, to) != got) {
            return false;
        }
        left -= got;
    }
    return true;
}

auto io_error(std::string message) -> Error {
    return make_error(AzErrorCode::Unknown, std::move(message));
}

#ifdef _WIN32

struct IconImage {
    std::uint8_t width = 0;
    std::uint8_t height = 0;
    std::uint8_t colors = 0;
    std::uint16_t planes = 1;
    std::uint16_t bit_count = 32;
    std::vector<std::uint8_t> bytes;
};

auto read_icon(const std::string &path, std::vector<IconImage> &images) -> bool {
    std::FILE *file = io::fopen_utf8(path, "rb");
    if (file == nullptr) {
        return false;
    }
    std::array<std::uint8_t, 6> header{};
    bool ok = std::fread(header.data(), 1, header.size(), file) == header.size();
    if (ok) {
        const std::uint16_t type = static_cast<std::uint16_t>(header[2] | (header[3] << 8));
        const std::uint16_t count = static_cast<std::uint16_t>(header[4] | (header[5] << 8));
        ok = type == 1 && count > 0 && count <= 256;
        // Read the whole directory before touching image bytes: each image lives at an
        // absolute offset, so seeking into one entry would otherwise misplace the next.
        std::vector<std::array<std::uint8_t, 16>> directory;
        for (std::uint16_t i = 0; ok && i < count; ++i) {
            std::array<std::uint8_t, 16> entry{};
            if (std::fread(entry.data(), 1, entry.size(), file) != entry.size()) {
                ok = false;
                break;
            }
            directory.push_back(entry);
        }
        for (std::size_t i = 0; ok && i < directory.size(); ++i) {
            const auto &entry = directory[i];
            IconImage image;
            image.width = entry[0];
            image.height = entry[1];
            image.colors = entry[2];
            image.planes = static_cast<std::uint16_t>(entry[4] | (entry[5] << 8));
            image.bit_count = static_cast<std::uint16_t>(entry[6] | (entry[7] << 8));
            const std::uint32_t size = get_u32(entry.data() + 8);
            const std::uint32_t offset = get_u32(entry.data() + 12);
            if (size == 0 || size > 16U * 1024U * 1024U) {
                ok = false;
                break;
            }
            image.bytes.resize(size);
            if (!seek_file(file, offset) || std::fread(image.bytes.data(), 1, size, file) != size) {
                ok = false;
                break;
            }
            images.push_back(std::move(image));
        }
    }
    std::fclose(file);
    return ok;
}

struct GroupSearch {
    WORD id = 0;
};

auto CALLBACK enum_group_proc(HMODULE, LPCWSTR, LPWSTR name, LONG_PTR param) -> BOOL {
    auto *search = reinterpret_cast<GroupSearch *>(param);
    if (search->id == 0 && name != nullptr && reinterpret_cast<ULONG_PTR>(name) <= 0xFFFFU) {
        search->id = static_cast<WORD>(reinterpret_cast<ULONG_PTR>(name));
    }
    return TRUE;
}

auto inject_icon(const std::string &path, const std::string &icon_path) -> Result<void> {
    std::vector<IconImage> images;
    if (!read_icon(icon_path, images) || images.empty()) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "cannot read the .ico file"));
    }
    const std::wstring wide_path = io::to_path(path).wstring();

    WORD group_id = 1;
    if (HMODULE module = LoadLibraryExW(wide_path.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE)) {
        GroupSearch search;
        (void)EnumResourceNamesW(module, MAKEINTRESOURCEW(14), enum_group_proc, reinterpret_cast<LONG_PTR>(&search));
        FreeLibrary(module);
        if (search.id != 0) {
            group_id = search.id;
        }
    }

    HANDLE update = BeginUpdateResourceW(wide_path.c_str(), FALSE);
    if (update == nullptr) {
        return Result<void>::failure(io_error("cannot open the SFX template for icon replacement"));
    }
    for (std::size_t i = 0; i < images.size(); ++i) {
        const WORD id = static_cast<WORD>(i + 1);
        if (UpdateResourceW(update, MAKEINTRESOURCEW(3), MAKEINTRESOURCEW(id), 0, images[i].bytes.data(),
                            static_cast<DWORD>(images[i].bytes.size())) == FALSE) {
            (void)EndUpdateResourceW(update, TRUE);
            return Result<void>::failure(io_error("cannot update the SFX icon resource"));
        }
    }

    std::vector<std::uint8_t> group(6 + images.size() * 14, 0);
    group[0] = 0;
    group[1] = 0;
    group[2] = 1;
    group[3] = 0;
    group[4] = static_cast<std::uint8_t>(images.size() & 0xFFU);
    group[5] = static_cast<std::uint8_t>((images.size() >> 8) & 0xFFU);
    for (std::size_t i = 0; i < images.size(); ++i) {
        std::uint8_t *entry = group.data() + 6 + i * 14;
        entry[0] = images[i].width;
        entry[1] = images[i].height;
        entry[2] = images[i].colors;
        entry[3] = 0;
        entry[4] = static_cast<std::uint8_t>(images[i].planes & 0xFFU);
        entry[5] = static_cast<std::uint8_t>((images[i].planes >> 8) & 0xFFU);
        entry[6] = static_cast<std::uint8_t>(images[i].bit_count & 0xFFU);
        entry[7] = static_cast<std::uint8_t>((images[i].bit_count >> 8) & 0xFFU);
        put_u32(entry + 8, static_cast<std::uint32_t>(images[i].bytes.size()));
        entry[12] = static_cast<std::uint8_t>((i + 1) & 0xFFU);
        entry[13] = static_cast<std::uint8_t>(((i + 1) >> 8) & 0xFFU);
    }
    if (UpdateResourceW(update, MAKEINTRESOURCEW(14), MAKEINTRESOURCEW(group_id), 0, group.data(),
                        static_cast<DWORD>(group.size())) == FALSE) {
        (void)EndUpdateResourceW(update, TRUE);
        return Result<void>::failure(io_error("cannot update the SFX icon group"));
    }
    if (EndUpdateResourceW(update, FALSE) == FALSE) {
        return Result<void>::failure(io_error("cannot commit the SFX icon"));
    }
    return Result<void>::success();
}

#else

auto inject_icon(const std::string &, const std::string &) -> Result<void> {
    return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "SFX icon injection is Windows-only"));
}

#endif

}  // namespace

auto current_executable() -> std::string {
#ifdef _WIN32
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return io::to_utf8(fs::path{buffer});
#else
    return {};
#endif
}

auto default_sfx_output(const std::string &archive) -> std::string {
    fs::path path = io::to_path(archive);
    path.replace_extension(".exe");
    return io::to_utf8(path);
}

auto read_sfx_info(const std::string &path) -> std::optional<SfxInfo> {
    std::error_code ec;
    const fs::path native = io::to_path(path);
    const std::uintmax_t file_size = fs::file_size(native, ec);
    if (ec || file_size < kFooterSize) {
        return std::nullopt;
    }
    std::FILE *file = io::fopen_utf8(path, "rb");
    if (file == nullptr) {
        return std::nullopt;
    }
    std::array<std::uint8_t, kFooterSize> footer{};
    bool read = seek_file(file, file_size - kFooterSize) &&
                std::fread(footer.data(), 1, footer.size(), file) == footer.size();
    std::string prompt;
    if (read && std::memcmp(footer.data(), kSfxMagic.data(), kSfxMagic.size()) == 0) {
        const std::uint64_t prompt_offset = get_u64(footer.data() + 24);
        const std::uint32_t prompt_size = get_u32(footer.data() + 32);
        if (prompt_size <= 1024U * 1024U && prompt_offset + prompt_size <= file_size - kFooterSize &&
            seek_file(file, prompt_offset)) {
            prompt.resize(prompt_size);
            if (prompt_size > 0 &&
                std::fread(prompt.data(), 1, prompt_size, file) != prompt_size) {
                read = false;
            }
        } else if (prompt_size > 0) {
            read = false;
        }
    }
    std::fclose(file);
    if (!read || std::memcmp(footer.data(), kSfxMagic.data(), kSfxMagic.size()) != 0) {
        return std::nullopt;
    }
    SfxInfo info;
    info.archive_offset = get_u64(footer.data() + 8);
    info.archive_size = get_u64(footer.data() + 16);
    info.prompt_offset = get_u64(footer.data() + 24);
    info.prompt_size = get_u32(footer.data() + 32);
    info.prompt = std::move(prompt);
    std::size_t suffix_length = 0;
    while (suffix_length < 8 && footer[40 + suffix_length] != 0) {
        ++suffix_length;
    }
    info.suffix.assign(reinterpret_cast<const char *>(footer.data() + 40), suffix_length);
    const std::uint64_t payload_end = info.archive_offset + info.archive_size;
    const std::uint64_t prompt_end = info.prompt_offset + info.prompt_size;
    if (info.archive_size == 0 || payload_end > file_size - kFooterSize ||
        prompt_end > file_size - kFooterSize || info.prompt_size > 1024U * 1024U) {
        return std::nullopt;
    }
    return info;
}

auto make_sfx(const std::string &archive, const std::string &output, const SfxOptions &options)
    -> Result<void> {
    std::error_code ec;
    const fs::path archive_path = io::to_path(archive);
    const fs::path output_path = io::to_path(output);
    const std::string template_path = options.template_exe.empty() ? current_executable() : options.template_exe;
    if (template_path.empty()) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported, "no SFX template executable"));
    }
    if (options.prompt.size() > 1024U * 1024U) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid, "the SFX prompt is too long"));
    }
    const fs::path template_native = io::to_path(template_path);
    if (!fs::is_regular_file(archive_path, ec) || ec) {
        return Result<void>::failure(io_error("the archive to wrap does not exist"));
    }
    if (!fs::is_regular_file(template_native, ec) || ec) {
        return Result<void>::failure(io_error("the SFX template does not exist"));
    }
    if (fs::equivalent(archive_path, output_path, ec) || fs::equivalent(template_native, output_path, ec)) {
        return Result<void>::failure(make_error(AzErrorCode::JobspecInvalid,
                                                "the SFX output must differ from its inputs"));
    }

    if (!fs::copy_file(template_native, output_path, fs::copy_options::overwrite_existing, ec) || ec) {
        return Result<void>::failure(io_error("cannot copy the SFX template"));
    }

    bool ok = true;
    if (!options.icon.empty()) {
        const auto injected = inject_icon(output, options.icon);
        ok = injected.ok();
        if (!ok) {
            (void)fs::remove(output_path, ec);
            return injected;
        }
    }

    const std::uintmax_t template_size = fs::file_size(output_path, ec);
    const std::uintmax_t archive_size = fs::file_size(archive_path, ec);
    if (ec || template_size == 0 || archive_size == 0) {
        (void)fs::remove(output_path, ec);
        return Result<void>::failure(io_error("cannot measure the SFX inputs"));
    }

    std::FILE *from_archive = io::fopen_utf8(archive, "rb");
    std::FILE *to = io::fopen_utf8(output, "ab");
    if (from_archive == nullptr || to == nullptr) {
        if (from_archive != nullptr) {
            std::fclose(from_archive);
        }
        if (to != nullptr) {
            std::fclose(to);
        }
        (void)fs::remove(output_path, ec);
        return Result<void>::failure(io_error("cannot open the SFX output"));
    }
    ok = copy_stream(from_archive, to, archive_size);
    std::fclose(from_archive);
    if (ok && !options.prompt.empty()) {
        ok = std::fwrite(options.prompt.data(), 1, options.prompt.size(), to) == options.prompt.size();
    }
    if (!ok) {
        std::fclose(to);
        (void)fs::remove(output_path, ec);
        return Result<void>::failure(io_error("cannot append the SFX payload"));
    }

    std::array<std::uint8_t, kFooterSize> footer{};
    std::memcpy(footer.data(), kSfxMagic.data(), kSfxMagic.size());
    put_u64(footer.data() + 8, template_size);
    put_u64(footer.data() + 16, archive_size);
    put_u64(footer.data() + 24, template_size + archive_size);
    put_u32(footer.data() + 32, static_cast<std::uint32_t>(options.prompt.size()));
    const std::string suffix = io::to_utf8(io::to_path(archive).extension());
    if (suffix.size() < 8) {
        std::memcpy(footer.data() + 40, suffix.data(), suffix.size());
    }
    ok = std::fwrite(footer.data(), 1, footer.size(), to) == footer.size();
    if (std::fclose(to) != 0) {
        ok = false;
    }
    if (!ok) {
        (void)fs::remove(output_path, ec);
        return Result<void>::failure(io_error("cannot write the SFX footer"));
    }
    return Result<void>::success();
}

auto extract_sfx_payload(const std::string &self, const SfxInfo &info, const std::string &output)
    -> Result<void> {
    std::FILE *from = io::fopen_utf8(self, "rb");
    std::FILE *to = io::fopen_utf8(output, "wb");
    if (from == nullptr || to == nullptr) {
        if (from != nullptr) {
            std::fclose(from);
        }
        if (to != nullptr) {
            std::fclose(to);
        }
        return Result<void>::failure(io_error("cannot open the SFX payload"));
    }
    bool ok = seek_file(from, info.archive_offset) && copy_stream(from, to, info.archive_size);
    std::fclose(from);
    if (std::fclose(to) != 0) {
        ok = false;
    }
    if (!ok) {
        std::error_code ec;
        (void)fs::remove(io::to_path(output), ec);
        return Result<void>::failure(io_error("cannot extract the SFX payload"));
    }
    return Result<void>::success();
}

}  // namespace az::tools
