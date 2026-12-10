/// @file src/gui/archive_io.cpp
/// @brief C ABI bridge behind the GUI listing and drag-out paths (03-gui.md
/// §3/§4).
///
/// The only engine contact here is `az::az_api.h`: no engine header is
/// included, the entry records arrive in the versioned C structs and are copied
/// into the plain `EntryInfo` snapshot the list model owns.

#include "gui/archive_io.h"

#include <cstddef>
#include <string>

#include "az/az_api.h"

namespace azgui {
namespace {

/// @brief Copy one C entry record into the UI snapshot.
/// @param record Record delivered by the callback.
/// @return Entry fields for `build_entry_order` / the row renderer.
auto to_entry(const az_entry_info &record) -> EntryInfo {
    EntryInfo entry;
    entry.name = record.name != nullptr ? record.name : "";
    entry.size = record.size;
    entry.packed = record.packed;
    entry.modified = record.modified;
    entry.directory = record.kind == AZ_ENTRY_DIRECTORY;
    entry.encrypted = record.encrypted != 0;
    return entry;
}

}  // namespace

auto list_archive(const std::string &path, const az::SecureBuffer *password) -> ArchiveListResult {
    ArchiveListResult result;
    const az_entry_cb collect = [](const az_entry_info *entry, void *user) {
        if (entry == nullptr || user == nullptr) {
            return;
        }
        if (entry->struct_size != sizeof(az_entry_info)) {
            return;
        }
        static_cast<std::vector<EntryInfo> *>(user)->push_back(to_entry(*entry));
    };

    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    const char *secret = nullptr;
    std::size_t secret_length = 0;
    if (password != nullptr && !password->empty()) {
        const auto bytes = password->bytes();
        secret = reinterpret_cast<const char *>(bytes.data());
        secret_length = bytes.size();
    }
    const az_status status = az_archive_list(path.c_str(), secret, secret_length, collect, &result.entries, &detail);
    result.status = static_cast<int>(status);
    if (status != AZ_OK && status != AZ_WARNING) {
        result.entries.clear();
        result.error =
            detail.message != nullptr && *detail.message != '\0' ? detail.message : "cannot list the archive";
        result.code = detail.code;
        if (detail.suggestion != nullptr && *detail.suggestion != '\0') {
            result.error += " (" + std::string{detail.suggestion} + ")";
        }
        return result;
    }

    // 容器级事实与条目列表同批取；失败只让详情退回「未知」，不影响浏览。
    az_archive_meta meta{};
    meta.struct_size = sizeof(az_archive_meta);
    az_error_info meta_detail = {};
    if (az_archive_meta_read(path.c_str(), secret, secret_length, &meta, &meta_detail) == AZ_OK) {
        result.meta.format = meta.format;
        result.meta.total_size = meta.total_size;
        result.meta.packed_size = meta.packed_size;
        result.meta.entry_count = meta.entry_count;
        result.meta.solid = meta.solid != 0;
        result.meta.encrypted_names = meta.encrypted_names != 0;
        result.meta.volumes = meta.volumes != 0;
        result.meta.truncated = meta.truncated != 0;
        result.meta.index_rebuilt = meta.index_rebuilt != 0;
        result.meta.comment = meta.comment;
        result.has_meta = true;
    }
    return result;
}

auto extract_entries(const std::string &archive, const std::string &out_dir, const std::vector<std::string> &names,
                     const az::SecureBuffer *password) -> ArchiveExtractResult {
    ArchiveExtractResult result;
    std::vector<const char *> pointers;
    pointers.reserve(names.size());
    for (const auto &name : names) {
        pointers.push_back(name.c_str());
    }

    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    const char *secret = nullptr;
    std::size_t secret_length = 0;
    if (password != nullptr && !password->empty()) {
        const auto bytes = password->bytes();
        secret = reinterpret_cast<const char *>(bytes.data());
        secret_length = bytes.size();
    }
    const az_status status =
        az_archive_extract(archive.c_str(), out_dir.c_str(), pointers.empty() ? nullptr : pointers.data(),
                           pointers.size(), secret, secret_length, &detail);
    result.status = static_cast<int>(status);
    result.ok = status == AZ_OK || status == AZ_WARNING;
    if (!result.ok) {
        result.error = detail.message != nullptr && *detail.message != '\0' ? detail.message
                                                                            : "cannot extract the selected entries";
        if (detail.suggestion != nullptr && *detail.suggestion != '\0') {
            result.error += " (" + std::string{detail.suggestion} + ")";
        }
    }
    return result;
}

}  // namespace azgui
