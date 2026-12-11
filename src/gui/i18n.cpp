#include "gui/i18n.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "aurora/i18n/message_catalog.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace au = aurora;

namespace azgui {
namespace {

/// @brief 把词表文件整读成字节序列（只做字节搬运，不做格式校验）。
/// @param path 词表文件路径。
/// @return 文件字节；读不到返回空序列。
auto read_binary(const std::filesystem::path &path) -> std::vector<std::byte> {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    return {};
  }
  std::ifstream in{path, std::ios::binary};
  if (!in) {
    return {};
  }
  const std::vector<char> raw{(std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>()};
  std::vector<std::byte> bytes(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    bytes[i] = static_cast<std::byte>(static_cast<unsigned char>(raw[i]));
  }
  return bytes;
}

/// @brief 词表二进制的候选位置：构建期绝对路径，其次可执行文件同目录、当前目录。
/// @return 候选路径清单。
auto vocabulary_candidates() -> std::vector<std::filesystem::path> {
  std::vector<std::filesystem::path> candidates;
#ifdef AURORA_I18N_BIN_PATH
  candidates.emplace_back(AURORA_I18N_BIN_PATH);
#endif
  std::error_code ec;
  const auto exe_dir = std::filesystem::current_path(ec);
  if (!ec) {
    candidates.emplace_back(exe_dir / "messages_en.bin");
  }
  candidates.emplace_back("messages_en.bin");
  return candidates;
}

/// @brief 解析形如 `zh-CN` / `zh-Hans-CN` / `en` 的标签，并规范到词表支持的档位。
///
/// 词表只带 `en` 与 `zh-Hans-CN`，其余语言一律落 `en`，避免界面出现无译文的「半档」。
/// @param tag BCP 47 标签（大小写不敏感）。
/// @return 规范后的区域设置。
auto normalize_tag(std::string tag) -> au::Locale {
  for (char &ch : tag) {
    if (ch == '_') {
      ch = '-';
    }
  }
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (start <= tag.size()) {
    const std::size_t dash = tag.find('-', start);
    parts.push_back(tag.substr(start, dash == std::string::npos ? std::string::npos
                                                               : dash - start));
    if (dash == std::string::npos) {
      break;
    }
    start = dash + 1;
  }
  for (std::string &part : parts) {
    for (char &ch : part) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
  }
  const au::Locale english{.language = "en"};
  if (parts.empty()) {
    return english;
  }
  if (parts[0] == "ja") {
    return au::Locale{.language = "ja", .region = "JP"};
  }
  if (parts[0] == "ko") {
    return au::Locale{.language = "ko", .region = "KR"};
  }
  if (parts[0] != "zh") {
    return english;
  }
  // 繁体地区（TW / HK / MO 或 Hant 文字）走繁中词表；词表未覆盖的长尾回落英文。
  for (const std::string &part : parts) {
    if (part == "tw" || part == "hk" || part == "mo" || part == "hant") {
      return au::Locale{.language = "zh", .script = "Hant", .region = "TW"};
    }
  }
  return au::Locale{.language = "zh", .script = "Hans", .region = "CN"};
}

/// @brief 取系统 UI 语言标签（Win32：`GetUserDefaultLocaleName`；其余平台读 `LANG`）。
/// @return 语言标签；取不到返回空串。
auto system_locale_tag() -> std::string {
#ifdef _WIN32
  wchar_t buffer[LOCALE_NAME_MAX_LENGTH] = {};
  const int written = ::GetUserDefaultLocaleName(buffer, LOCALE_NAME_MAX_LENGTH);
  if (written <= 0) {
    return {};
  }
  std::string tag;
  for (int i = 0; i < written - 1; ++i) {
    tag.push_back(static_cast<char>(buffer[i]));
  }
  return tag;
#else
  const char *lang = std::getenv("LANG");
  if (lang == nullptr) {
    return {};
  }
  std::string tag{lang};
  const std::size_t dot = tag.find('.');
  if (dot != std::string::npos) {
    tag.erase(dot);
  }
  return tag;
#endif
}

} // namespace

auto initialize_i18n() -> bool {
  auto &catalog = au::default_catalog();
  catalog.set_default_locale(au::Locale{.language = "en"});
  for (const std::filesystem::path &candidate : vocabulary_candidates()) {
    const std::vector<std::byte> bytes = read_binary(candidate);
    if (bytes.empty()) {
      continue;
    }
    auto loaded = catalog.load_binary(std::span<const std::byte>{bytes});
    if (loaded) {
      return true;
    }
  }
  return false;
}

auto app_locale() -> au::Locale {
  if (const char *forced = std::getenv("AURORAZIP_GUI_LOCALE");
      forced != nullptr && *forced != '\0') {
    return normalize_tag(forced);
  }
  return normalize_tag(system_locale_tag());
}

} // namespace azgui
