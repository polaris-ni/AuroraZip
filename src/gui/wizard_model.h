/// @file src/gui/wizard_model.h
/// @brief 压缩向导的纯数据模型：字段校验、JobSpec 编译与等价 CLI 反显
///        （03-gui.md §4 FR-GUI-04，02-cli.md §8）。
///
/// 本文件不依赖 aurora，GUI 与测试共用同一份规则；密码不进本模型，
/// 由宿主在提交前装入 `SecureBuffer`（05 §4，不变量 I-4）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "az/jobspec.h"

namespace azgui {

/// @brief 向导支持的容器格式（只列可创建项，RAR/ZipCrypto 结构性不存在，
///        AGENTS.md 硬规则 7）。
enum class WizardFormat : int {
  Zip = 0,  ///< .zip
  SevenZip, ///< .7z
  Tar,      ///< .tar
  Zstd      ///< .zst
};

/// @brief 一次向导填写的全部字段。
struct WizardValues {
  std::string archive; ///< 输出档案路径（UTF-8）。
  WizardFormat format = WizardFormat::Zip;
  int level = 5;                    ///< 0..9
  int threads = 0;                  ///< 0 = 自动（物理核心数）
  std::string dict;                 ///< 字典大小，如 "16m"；空 = 容器默认
  bool solid = false;               ///< 固实块
  bool encrypt = false;             ///< 是否设置密码
  std::string password;             ///< 仅用于即时校验；调用方读完必须清零
  std::string confirm;              ///< 确认密码
  bool encrypt_names = false;       ///< 加密文件名（仅 7z）
  std::string volume;               ///< 分卷大小，如 "700m"；空 = 不分卷
  std::string post_action = "none"; ///< none | shutdown | sleep | exit
  std::string comment;              ///< 档案注释
  std::vector<std::string> inputs;  ///< 输入路径集合
  std::vector<std::string> include_patterns;
  std::vector<std::string> exclude_patterns;
};

/// @brief 单条校验失败的原因（区域无关的枚举；界面再映射成词条）。
enum class WizardErrorCode : std::uint8_t {
  None = 0,
  ArchiveRequired,      ///< 输出路径为空
  ArchiveExtension,     ///< 扩展名与容器不符（`extension` 给出期望后缀）
  InputsRequired,       ///< 输入集合为空
  InputsEmpty,          ///< 输入集合里有空路径
  PasswordRequired,     ///< 开了加密但密码为空
  PasswordMismatch,     ///< 两次密码不一致
  HeaderNeeds7z,        ///< 只有 7z 支持加密文件名
  EncryptionNotEnabled, ///< 未开加密就要加密文件名
  VolumeFormat,         ///< 分卷大小无法解析
  ThreadsRange,         ///< 线程数越界
  DictRange,            ///< 字典大小越界
  LevelRange,           ///< 压缩级别越界
};

/// @brief 逐字段的校验结果；`None` 表示该字段通过。
///
/// 只给原因码，不含任何上屏文案：界面按 `az::msg::ui::wizard::error_*` 渲染，
/// 因此本模型仍不依赖 aurora（03-gui.md §7）。
struct WizardErrors {
  WizardErrorCode archive = WizardErrorCode::None;  ///< 输出路径 / 扩展名
  WizardErrorCode inputs = WizardErrorCode::None;   ///< 输入集合
  WizardErrorCode password = WizardErrorCode::None; ///< 密码为空或两次不一致
  WizardErrorCode volume = WizardErrorCode::None;   ///< 分卷大小
  WizardErrorCode threads = WizardErrorCode::None;  ///< 线程数
  WizardErrorCode dict = WizardErrorCode::None;     ///< 字典大小
  WizardErrorCode level = WizardErrorCode::None;    ///< 压缩级别
  std::string extension; ///< `ArchiveExtension` 时的期望后缀（含点）

  /// @brief 是否全部通过。
  [[nodiscard]] auto ok() const -> bool {
    return archive == WizardErrorCode::None && inputs == WizardErrorCode::None &&
           password == WizardErrorCode::None && volume == WizardErrorCode::None &&
           threads == WizardErrorCode::None && dict == WizardErrorCode::None &&
           level == WizardErrorCode::None;
  }

  /// @brief 第一条错误原因（按字段顺序）。
  [[nodiscard]] auto first() const -> WizardErrorCode;
};

/// @brief 容器格式的稳定 slug（与 `az::format::from_slug` 同拼写）。
[[nodiscard]] auto format_slug(WizardFormat format) -> const char *;

/// @brief 容器格式对应的文件扩展名（含点）。
[[nodiscard]] auto format_extension(WizardFormat format) -> const char *;

/// @brief 按 `WizardValues` 校验全部字段。
[[nodiscard]] auto validate_wizard(const WizardValues &values) -> WizardErrors;

/// @brief 编译成 JobSpec；密码字段留空，由宿主经 `az_job_set_password` 附加。
///
/// 只映射向导可见字段，其余字段保持 `JobSpec` 默认值（02-cli.md §8
/// 同一编译路径）。
[[nodiscard]] auto build_wizard_job(const WizardValues &values) -> az::JobSpec;

/// @brief 把 JobSpec 反向渲染成可直接粘贴执行的 CLI 命令。
///
/// 加密任务只输出裸 `-p`（运行时提示输入），绝不把密码写进命令串。
/// @param job 已编译任务。
/// @param prompt_password true 时附加裸 `-p`。
[[nodiscard]] auto render_cli_command(const az::JobSpec &job,
                                      bool prompt_password) -> std::string;

/// @brief 向导当前填写内容的等价 CLI 命令（页脚实时镜像）。
[[nodiscard]] auto wizard_cli_mirror(const WizardValues &values) -> std::string;

/// @brief 把多行 / 逗号 / 分号分隔的通配规则拆成列表，逐项去空白。
[[nodiscard]] auto parse_pattern_lines(const std::string &text)
    -> std::vector<std::string>;

} // namespace azgui
