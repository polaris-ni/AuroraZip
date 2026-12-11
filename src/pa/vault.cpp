/// @file vault.cpp
/// @brief 密码库实现：DPAPI 外壳 + base64 收行（见 az/pa/vault.h）。
#include "az/pa/vault.h"

#include <array>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>
#include <utility>

namespace az::pa {
namespace {

constexpr std::string_view kAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/// @brief 标准 base64 编码（无换行）。
auto encode64(std::string_view in) -> std::string {
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 2 < in.size()) {
    const auto a = static_cast<unsigned char>(in[i]);
    const auto b = static_cast<unsigned char>(in[i + 1]);
    const auto c = static_cast<unsigned char>(in[i + 2]);
    out.push_back(kAlphabet[a >> 2]);
    out.push_back(kAlphabet[((a & 0x3U) << 4U) | (b >> 4U)]);
    out.push_back(kAlphabet[((b & 0xFU) << 2U) | (c >> 6U)]);
    out.push_back(kAlphabet[c & 0x3FU]);
    i += 3;
  }
  const std::size_t rest = in.size() - i;
  if (rest == 1) {
    const auto a = static_cast<unsigned char>(in[i]);
    out.push_back(kAlphabet[a >> 2]);
    out.push_back(kAlphabet[(a & 0x3U) << 4U]);
    out.append("==");
  } else if (rest == 2) {
    const auto a = static_cast<unsigned char>(in[i]);
    const auto b = static_cast<unsigned char>(in[i + 1]);
    out.push_back(kAlphabet[a >> 2]);
    out.push_back(kAlphabet[((a & 0x3U) << 4U) | (b >> 4U)]);
    out.push_back(kAlphabet[(b & 0xFU) << 2U]);
    out.push_back('=');
  }
  return out;
}

/// @brief 标准 base64 解码；非法字符或缺位返回 false。
auto decode64(std::string_view in, std::vector<std::uint8_t> &out) -> bool {
  std::array<int, 256> table{};
  table.fill(-1);
  for (std::size_t i = 0; i < kAlphabet.size(); ++i) {
    table[static_cast<unsigned char>(kAlphabet[i])] = static_cast<int>(i);
  }
  out.clear();
  out.reserve((in.size() / 4) * 3);
  std::uint32_t acc = 0;
  int bits = 0;
  std::size_t pads = 0;
  for (const char ch : in) {
    if (ch == '=') {
      ++pads;
      continue;
    }
    const int v = table[static_cast<unsigned char>(ch)];
    if (v < 0) {
      return false;
    }
    acc = (acc << 6U) | static_cast<std::uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<std::uint8_t>((acc >> static_cast<unsigned>(bits)) & 0xFFU));
    }
  }
  return pads <= 2 && bits < 8;
}

/// @brief 库密钥混淆用的固定附加熵（换值等于换库，旧库将无法解密）。
auto vault_entropy() -> std::vector<std::uint8_t> {
  constexpr std::string_view kTag = "AuroraZip.vault.v1";
  return std::vector<std::uint8_t>(kTag.begin(), kTag.end());
}

/// @brief 读整个小文件。
auto read_file(const std::filesystem::path &file, std::string &out) -> bool {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    return false;
  }
  std::ostringstream buffer;
  buffer << in.rdbuf();
  out = buffer.str();
  return true;
}

}  // namespace

Vault::Vault(std::filesystem::path file) : file_(std::move(file)) {}

auto Vault::load() -> Result<bool> {
  std::error_code ec;
  if (!std::filesystem::exists(file_, ec) || ec) {
    entries_.clear();
    return Result<bool>::success(false);
  }
  std::string text;
  if (!read_file(file_, text)) {
    return Result<bool>::failure(make_error(AzErrorCode::IoDiskFull,
                                           "vault: cannot read \"" + file_.string() + "\"",
                                           "check the file permissions"));
  }
  const auto open = text.find('{');
  const auto key = text.find("\"data\"", open == std::string::npos ? 0 : open);
  const auto first = key == std::string::npos ? key : text.find('"', key + 6);
  const auto last = first == std::string::npos ? first : text.find('"', first + 1);
  if (first == std::string::npos || last == std::string::npos || last <= first + 1) {
    return Result<bool>::failure(make_error(AzErrorCode::FormatCorrupt,
                                           "vault: unexpected file layout",
                                           "delete the vault and re-enter the password"));
  }
  std::vector<std::uint8_t> cipher;
  if (!decode64(std::string_view(text).substr(first + 1, last - first - 1), cipher)) {
    return Result<bool>::failure(make_error(AzErrorCode::FormatCorrupt,
                                           "vault: bad base64 payload",
                                           "delete the vault and re-enter the password"));
  }
  auto plain = dpapi_unprotect(cipher, vault_entropy());
  if (!plain) {
    return Result<bool>::failure(plain.error());
  }
  entries_.clear();
  const std::string body(reinterpret_cast<const char *>(plain.value().data()),
                         plain.value().size());
  std::istringstream lines(body);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.empty()) {
      continue;
    }
    const auto space = line.find(' ');
    if (space == std::string::npos) {
      continue;  // 半截记录：跳过而不整库失败（前向兼容）。
    }
    std::vector<std::uint8_t> name;
    std::vector<std::uint8_t> secret;
    if (!decode64(std::string_view(line).substr(0, space), name) ||
        !decode64(std::string_view(line).substr(space + 1), secret)) {
      continue;
    }
    entries_.push_back(VaultEntry{
        .archive = std::string(reinterpret_cast<const char *>(name.data()), name.size()),
        .secret = std::string(reinterpret_cast<const char *>(secret.data()), secret.size())});
  }
  return Result<bool>::success(true);
}

auto Vault::save() const -> Result<void> {
  std::string body;
  for (const auto &entry : entries_) {
    body += encode64(entry.archive);
    body.push_back(' ');
    body += encode64(entry.secret);
    body.push_back('\n');
  }
  auto cipher = dpapi_protect(
      std::vector<std::uint8_t>(body.begin(), body.end()), vault_entropy());
  if (!cipher) {
    return Result<void>::failure(cipher.error());
  }
  std::error_code ec;
  if (const auto parent = file_.parent_path(); !parent.empty()) {
    std::filesystem::create_directories(parent, ec);
  }
  auto temp = file_;
  temp += ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) {
      return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                             "vault: cannot write \"" + temp.string() + "\"",
                                             "check the directory permissions"));
    }
    out << "{\"v\":1,\"data\":\"" << encode64(std::string(
        reinterpret_cast<const char *>(cipher.value().data()), cipher.value().size()))
        << "\"}\n";
  }
  std::filesystem::rename(temp, file_, ec);
  if (ec) {
    std::filesystem::remove(file_, ec);
    std::filesystem::rename(temp, file_, ec);
  }
  if (ec) {
    return Result<void>::failure(make_error(AzErrorCode::IoDiskFull,
                                           "vault: cannot replace \"" + file_.string() + "\"",
                                           "check free space and permissions"));
  }
  return Result<void>::success();
}

auto Vault::set(std::string_view archive, std::string_view secret) -> void {
  for (auto &entry : entries_) {
    if (entry.archive == archive) {
      entry.secret.assign(secret);
      return;
    }
  }
  entries_.push_back(
      VaultEntry{.archive = std::string(archive), .secret = std::string(secret)});
}

auto Vault::find(std::string_view archive) const -> std::optional<std::string> {
  for (const auto &entry : entries_) {
    if (entry.archive == archive) {
      return entry.secret;
    }
  }
  return std::nullopt;
}

auto Vault::erase(std::string_view archive) -> bool {
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->archive == archive) {
      entries_.erase(it);
      return true;
    }
  }
  return false;
}

auto Vault::clear() -> void { entries_.clear(); }

auto Vault::size() const -> std::size_t { return entries_.size(); }

auto Vault::path() const -> const std::filesystem::path & { return file_; }

auto default_vault_path() -> std::filesystem::path {
#ifdef _WIN32
  const char *appdata = std::getenv("APPDATA");
  if (appdata == nullptr || *appdata == '\0') {
    return {};
  }
  return std::filesystem::path(appdata) / "AuroraZip" / "vault.json";
#else
  const char *home = std::getenv("HOME");
  if (home == nullptr || *home == '\0') {
    return {};
  }
  return std::filesystem::path(home) / ".config" / "aurorazip" / "vault.json";
#endif
}

}  // namespace az::pa
