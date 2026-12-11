/// @file vault.h
/// @brief 密码库（FR-SEC-06，P2）：档案名 → 密码的本地加密存储。
///
/// 存储形态：`%APPDATA%/AuroraZip/vault.json`，外层是 `{"v":1,"data":"<base64>"}`，
/// `data` 是 DPAPI（用户域）保护后的密文；内层逐行 `base64(档案名) 空格 base64(密码)`。
/// 密钥绑定当前用户配置，换用户/换机器无法解密——这既是保护也是限制（不做跨机迁移）。
/// macOS/Linux 的 Keychain/libsecret 属 M3，当前返回 `EngineNotImplemented`，调用方据此
/// 把「记住密码」开关置灰而不是静默失效。
#ifndef AZ_PA_VAULT_H
#define AZ_PA_VAULT_H

#include "az/pa/platform.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace az::pa {

/// @brief 一条档案凭据。
struct VaultEntry {
  std::string archive;  ///< 档案名（调用方决定粒度，通常是文件名）。
  std::string secret;   ///< 明文密码；只在内存中出现。
};

/// @brief DPAPI 保护的档案凭据表。
///
/// 不是线程安全的：GUI 只在主线程读写，CLI 只在单线程启动期读一次。
class Vault {
public:
  /// @brief 绑定存储文件（不访问磁盘）。
  /// @param file 存储路径。
  explicit Vault(std::filesystem::path file);

  /// @brief 读入存储文件。
  /// @return 文件不存在时成功返回 false（空库）；解密或格式错误返回失败。
  [[nodiscard]] auto load() -> Result<bool>;

  /// @brief 覆盖写回存储文件。
  ///
  /// 先写同目录临时文件再替换，避免半截文件把整库读废；目录不存在时创建。
  /// @return 成功或 IO 错误。
  [[nodiscard]] auto save() const -> Result<void>;

  /// @brief 写入或替换一条凭据（同档案名覆盖）。
  /// @param archive 档案名。
  /// @param secret 明文密码。
  auto set(std::string_view archive, std::string_view secret) -> void;

  /// @brief 查密码。
  /// @param archive 档案名。
  /// @return 命中则返回明文密码副本；未命中返回空。
  [[nodiscard]] auto find(std::string_view archive) const
      -> std::optional<std::string>;

  /// @brief 删除一条凭据。
  /// @param archive 档案名。
  /// @return 删除成功为 true，未命中为 false。
  auto erase(std::string_view archive) -> bool;

  /// @brief 清空内存中的全部凭据（逐条擦除明文）。
  auto clear() -> void;

  /// @brief 条目数。
  /// @return 当前内存中的条目数。
  [[nodiscard]] auto size() const -> std::size_t;

  /// @brief 绑定的存储路径。
  /// @return 路径引用。
  [[nodiscard]] auto path() const -> const std::filesystem::path &;

private:
  std::filesystem::path file_;
  std::vector<VaultEntry> entries_;
};

/// @brief 默认存储路径：`%APPDATA%/AuroraZip/vault.json`（POSIX 回落 `~/.config/aurorazip`）。
/// @return 路径；环境变量缺失时为空路径。
[[nodiscard]] auto default_vault_path() -> std::filesystem::path;

}  // namespace az::pa

#endif  // AZ_PA_VAULT_H
