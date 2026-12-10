#include "gui/preview_model.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace azgui {
namespace {

constexpr std::array<std::string_view, 9> kImageExts{
    "png", "jpg", "jpeg", "bmp", "gif", "webp", "ico", "tif", "tiff"};
constexpr std::array<std::string_view, 31> kTextExts{
    "txt", "md",   "markdown", "json", "jsonc", "xml",  "yaml", "yml",
    "csv", "tsv",  "log",      "ini",  "cfg",   "conf", "toml", "c",
    "h",   "hpp",  "cc",       "cpp",  "cs",    "java", "py",   "js",
    "ts",  "rs",   "go",       "sh",   "bat",   "ps1",  "html"};

/// @brief 取小写扩展名（不含点）；无扩展名返回空。
auto extension_of(std::string_view name) -> std::string {
  const auto slash = name.find_last_of("/\\");
  const auto dot = name.find_last_of('.');
  if (dot == std::string_view::npos ||
      (slash != std::string_view::npos && dot < slash)) {
    return {};
  }
  std::string ext{name.substr(dot + 1)};
  std::ranges::transform(ext, ext.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext;
}

auto contains(const auto &list, const std::string &value) -> bool {
  return std::ranges::find(list, std::string_view{value}) != list.end();
}

/// @brief 校验一段 UTF-8 序列；返回序列长度，非法返回 0。
auto utf8_sequence_length(const std::vector<std::uint8_t> &bytes, std::size_t i)
    -> std::size_t {
  const std::uint8_t lead = bytes[i];
  if (lead < 0x80U) {
    return 1;
  }
  std::size_t length = 0;
  std::uint32_t codepoint = 0;
  if ((lead & 0xE0U) == 0xC0U) {
    length = 2;
    codepoint = lead & 0x1FU;
    if (codepoint < 0x02U) {
      return 0;  // overlong
    }
  } else if ((lead & 0xF0U) == 0xE0U) {
    length = 3;
    codepoint = lead & 0x0FU;
  } else if ((lead & 0xF8U) == 0xF0U) {
    length = 4;
    codepoint = lead & 0x07U;
  } else {
    return 0;
  }
  if (i + length > bytes.size()) {
    return 0;
  }
  for (std::size_t k = 1; k < length; ++k) {
    if ((bytes[i + k] & 0xC0U) != 0x80U) {
      return 0;
    }
    codepoint = (codepoint << 6U) | (bytes[i + k] & 0x3FU);
  }
  if ((length == 3 && codepoint < 0x0800U) ||
      (length == 4 && codepoint < 0x10000U) || codepoint > 0x10FFFFU ||
      (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) {
    return 0;  // overlong / surrogate / out of range
  }
  return length;
}

}  // namespace

auto preview_kind_for(std::string_view name) -> PreviewKind {
  const auto ext = extension_of(name);
  if (ext.empty()) {
    return PreviewKind::None;
  }
  if (contains(kImageExts, ext) || ext == "svg") {
    return PreviewKind::Image;
  }
  if (contains(kTextExts, ext)) {
    return PreviewKind::Text;
  }
  return PreviewKind::None;
}

auto preview_text_from_bytes(const std::vector<std::uint8_t> &bytes,
                             std::size_t max_bytes, std::size_t max_lines)
    -> std::string {
  std::string out;
  out.reserve(std::min<std::size_t>(bytes.size(), max_bytes));
  std::size_t lines = 1;
  for (std::size_t i = 0; i < bytes.size() && out.size() < max_bytes;) {
    const std::uint8_t byte = bytes[i];
    if (byte == 0x00U) {
      ++i;
      continue;
    }
    if (byte == '\r') {
      if (lines >= max_lines || out.size() + 1 > max_bytes) {
        break;
      }
      out.push_back('\n');
      ++lines;
      ++i;
      if (i < bytes.size() && bytes[i] == '\n') {
        ++i;
      }
      continue;
    }
    if (byte == '\n') {
      if (lines >= max_lines || out.size() + 1 > max_bytes) {
        break;
      }
      out.push_back('\n');
      ++lines;
      ++i;
      continue;
    }
    if (byte == '\t') {
      if (out.size() + 1 > max_bytes) {
        break;
      }
      out.push_back('\t');
      ++i;
      continue;
    }
    if (byte < 0x20U || byte == 0x7FU) {
      ++i;  // 其余 C0/DEL 控制符直接丢
      continue;
    }
    const std::size_t length = utf8_sequence_length(bytes, i);
    if (length == 0) {
      if (out.size() + 1 > max_bytes) {
        break;
      }
      out.push_back('?');
      ++i;
      continue;
    }
    if (out.size() + length > max_bytes) {
      break;
    }
    out.append(reinterpret_cast<const char *>(bytes.data() + i), length);
    i += length;
  }
  return out;
}

}  // namespace azgui
