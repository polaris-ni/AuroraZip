/// @file src/core/format/format.cpp
/// @brief Format registry: magic sniffing, capability table and the create-path guard.
///
/// Pure standard library. RAR has no writer row anywhere in this table, which is how
/// "cannot create RAR" (SPEC.md table 3-4 / Q5) is enforced structurally rather than
/// by a runtime refusal (codespec/specification/01 §2, 05 §1, AGENTS.md rule 7).

#include "az/format/format.h"

#include <algorithm>
#include <cctype>

namespace az::format {
namespace {

struct Row {
    Format format;
    const char *slug;
    const char *extension;
    Caps caps;
};

/// @brief The single capability table. Append-only (ABI rule).
constexpr Row kTable[] = {
    // clang-format off
    {Format::Zip,      "zip",  "zip",  {true,  true,  true,  false, false, true,  "zip"}},
    {Format::SevenZip, "7z",   "7z",   {true,  true,  true,  true,  true,  true,  "7z"}},
    {Format::Tar,      "tar",  "tar",  {true,  true,  false, false, false, false, "tar"}},
    {Format::Gzip,     "gz",   "gz",   {true,  true,  false, false, false, false, "gz"}},
    {Format::BZip2,    "bz2",  "bz2",  {true,  true,  false, false, false, false, "bz2"}},
    {Format::Xz,       "xz",   "xz",   {true,  true,  false, false, false, false, "xz"}},
    {Format::Zstd,     "zstd", "zst",  {true,  true,  false, false, false, false, "zst"}},
    {Format::Lz4,      "lz4",  "lz4",  {true,  true,  false, false, false, false, "lz4"}},
    {Format::Brotli,   "br",   "br",   {true,  true,  false, false, false, false, "br"}},
    {Format::Cab,      "cab",  "cab",  {false, true,  false, false, false, false, "cab"}},
    {Format::Iso,      "iso",  "iso",  {false, true,  false, false, false, false, "iso"}},
    {Format::Wim,      "wim",  "wim",  {true,  true,  false, false, false, false, "wim"}},
    {Format::Esd,      "esd",  "esd",  {false, true,  false, false, false, false, "esd"}},
    {Format::Chm,      "chm",  "chm",  {false, true,  false, false, false, false, "chm"}},
    {Format::Vhd,      "vhd",  "vhd",  {false, true,  false, false, false, false, "vhd"}},
    // Decode-only, and deliberately no writer row (structural RAR ban).
    {Format::Rar4,     "rar",  "rar",  {false, true,  false, false, true,  true,  "rar"}},
    {Format::Rar5,     "rar5", "rar",  {false, true,  false, false, true,  true,  "rar"}},
    // Package containers: read-only, both built on structures this tree owns.
    {Format::Rpm,      "rpm",  "rpm",  {false, true,  false, false, false, false, "rpm"}},
    {Format::Deb,      "deb",  "deb",  {false, true,  false, false, false, false, "deb"}},
    {Format::Cpio,     "cpio", "cpio", {false, true,  false, false, false, false, "cpio"}},
    {Format::Ar,       "ar",   "ar",   {false, true,  false, false, false, false, "ar"}},
    {Format::Msi,      "msi",  "msi",  {false, true,  false, false, false, false, "msi"}},
    // clang-format on
};

constexpr Caps kUnknownCaps{{}, false, false, false, false, false, ""};

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return text;
}

/// @brief Extension of a path (no dot); empty when absent.
std::string extension_of(const std::string &path) {
    const std::size_t slash = path.find_last_of("/\\");
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return {};
    }
    return lower(path.substr(dot + 1));
}

bool starts_with(const std::vector<uint8_t> &header, std::size_t offset, std::initializer_list<int> magic) {
    if (header.size() < offset + magic.size()) {
        return false;
    }
    std::size_t i = offset;
    for (const int byte : magic) {
        if (header[i++] != static_cast<uint8_t>(byte)) {
            return false;
        }
    }
    return true;
}

}  // namespace

auto probe(const std::vector<uint8_t> &header, const std::string &path_hint) -> Format {
    // Magic numbers win over extensions: a mislabelled file must still open (FR-FMT-05).
    if (starts_with(header, 0, {0x50, 0x4B, 0x03, 0x04}) || starts_with(header, 0, {0x50, 0x4B, 0x05, 0x06}) ||
        starts_with(header, 0, {0x50, 0x4B, 0x07, 0x08})) {
        return Format::Zip;
    }
    if (starts_with(header, 0, {0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C})) {
        return Format::SevenZip;
    }
    if (starts_with(header, 0, {0x1F, 0x8B})) {
        return Format::Gzip;
    }
    if (starts_with(header, 0, {0x42, 0x5A, 0x68})) {  // "BZh"
        return Format::BZip2;
    }
    if (starts_with(header, 0, {0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00})) {
        return Format::Xz;
    }
    if (starts_with(header, 0, {0x28, 0xB5, 0x2F, 0xFD})) {
        return Format::Zstd;
    }
    if (starts_with(header, 0, {0x04, 0x22, 0x4D, 0x18})) {
        return Format::Lz4;
    }
    if (starts_with(header, 0, {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00})) {
        return Format::Rar5;  // RAR5 signature
    }
    if (starts_with(header, 0, {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00})) {
        return Format::Rar4;  // RAR4 signature
    }
    if (starts_with(header, 0, {0x4D, 0x53, 0x43, 0x46})) {  // "MSCF"
        return Format::Cab;
    }
    if (starts_with(header, 0, {0x49, 0x54, 0x53, 0x46})) {  // "ITSF" (compiled HTML help)
        return Format::Chm;
    }
    if (starts_with(header, 0, {0x4D, 0x53, 0x57, 0x49, 0x4D, 0x00, 0x00, 0x00})) {  // "MSWIM\0\0\0"
        return Format::Wim;
    }
    if (starts_with(header, 0, {0xED, 0xAB, 0xEE, 0xDB})) {  // RPM lead magic
        return Format::Rpm;
    }
    if (starts_with(header, 0, {0x30, 0x37, 0x30, 0x37, 0x30, 0x31}) ||  // "070701" newc
        starts_with(header, 0, {0x30, 0x37, 0x30, 0x37, 0x30, 0x32}) ||  // "070702" crc
        starts_with(header, 0, {0x30, 0x37, 0x30, 0x37, 0x30, 0x37})) {  // "070707" odc
        return Format::Cpio;
    }
    if (starts_with(header, 0, {0x21, 0x3C, 0x61, 0x72, 0x63, 0x68, 0x3E, 0x0A})) {  // "!<arch>\n"
        // The same signature covers .deb packages and static libraries; the name decides
        // which row presents it, exactly as the extension fallback below does.
        return extension_of(path_hint) == "deb" ? Format::Deb : Format::Ar;
    }
    if (starts_with(header, 257, {0x75, 0x73, 0x74, 0x61, 0x72})) {  // "ustar"
        return Format::Tar;
    }
    if (starts_with(header, 0, {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1})) {
        // CFB signature is shared with .doc/.xls and friends; only the extension
        // decides the identity, mirroring the ar/deb split above.
        return extension_of(path_hint) == "msi" ? Format::Msi : Format::Unknown;
    }

    // Extension fallback, ordered longest-compound first for tar.gz style names.
    const std::string ext = extension_of(path_hint);
    if (ext == "zip") {
        return Format::Zip;
    }
    if (ext == "7z") {
        return Format::SevenZip;
    }
    if (ext == "gz") {
        return Format::Gzip;
    }
    if (ext == "bz2") {
        return Format::BZip2;
    }
    if (ext == "xz") {
        return Format::Xz;
    }
    if (ext == "zst") {
        return Format::Zstd;
    }
    if (ext == "lz4") {
        return Format::Lz4;
    }
    if (ext == "br") {
        return Format::Brotli;
    }
    if (ext == "tar") {
        return Format::Tar;
    }
    if (ext == "wim") {
        return Format::Wim;
    }
    if (ext == "esd") {
        return Format::Esd;
    }
    if (ext == "iso") {
        return Format::Iso;
    }
    if (ext == "cab") {
        return Format::Cab;
    }
    if (ext == "chm") {
        return Format::Chm;
    }
    if (ext == "vhd") {
        return Format::Vhd;
    }
    if (ext == "rar") {
        return Format::Rar4;  // refine to Rar5 by signature once the reader lands
    }
    if (ext == "rpm") {
        return Format::Rpm;
    }
    if (ext == "deb") {
        return Format::Deb;  // ar magic alone is ambiguous with .a libraries, so the name decides
    }
    if (ext == "cpio") {
        return Format::Cpio;
    }
    if (ext == "msi") {
        return Format::Msi;  // the CFB signature is ambiguous with office documents, so the name decides
    }
    if (ext == "ar" || ext == "a") {
        return Format::Ar;
    }
    return Format::Unknown;
}

auto caps_of(Format format) noexcept -> const Caps & {
    for (const Row &row : kTable) {
        if (row.format == format) {
            return row.caps;
        }
    }
    return kUnknownCaps;
}

auto slug(Format format) noexcept -> const char * {
    for (const Row &row : kTable) {
        if (row.format == format) {
            return row.slug;
        }
    }
    return "unknown";
}

auto from_slug(const std::string &name, Format &out) noexcept -> bool {
    const std::string needle = lower(name);
    if (needle.empty()) {
        return false;
    }
    for (const Row &row : kTable) {
        if (needle == row.slug) {
            out = row.format;
            return true;
        }
    }
    // Accept a few spellings users type, mapping them onto existing rows.
    if (needle == "rar5") {
        out = Format::Rar5;
        return true;
    }
    if (needle == "zstd") {
        out = Format::Zstd;
        return true;
    }
    return false;
}

auto can_create(Format format) noexcept -> bool { return caps_of(format).can_create; }

auto ensure_creatable(const std::string &format_name) -> Result<void> {
    if (format_name.empty()) {
        return Result<void>::success();  // inferred from the archive extension later
    }
    Format format = Format::Unknown;
    if (!from_slug(format_name, format)) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "unknown format \"" + format_name + "\"",
                       "supported: 7z, zip, tar, gz, bz2, xz, zst"));
    }
    if (!can_create(format)) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "format \"" + std::string{slug(format)} +
                                                           "\" can be extracted but not created",
                       "choose 7z or zip; RAR creation is out of scope (licence)"));
    }
    return Result<void>::success();
}

auto ensure_extractable(const std::string &format_name) -> Result<void> {
    if (format_name.empty()) {
        return Result<void>::success();  // probe/extension fallback decides for this run
    }
    Format format = Format::Unknown;
    if (!from_slug(format_name, format)) {
        return Result<void>::failure(
            make_error(AzErrorCode::FormatUnsupported, "unknown format \"" + format_name + "\"",
                       "supported: 7z, zip, tar, gz, bz2, xz, zst, cab, iso, cpio, ar, rpm, deb, rar"));
    }
    if (!caps_of(format).can_extract) {
        return Result<void>::failure(make_error(AzErrorCode::FormatUnsupported,
                                                "format \"" + std::string{slug(format)} +
                                                    "\" cannot be extracted by this product",
                                                "this container is create-only"));
    }
    return Result<void>::success();
}

}  // namespace az::format
