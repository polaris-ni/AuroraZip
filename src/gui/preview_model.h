/// @file src/gui/preview_model.h
/// @brief 详情面板预览的类型判定与文本裁剪（03-gui.md §8，FR-GUI-06）。
///
/// 只做纯函数，便于脱离 GUI/引擎单测：扩展名决定「走图片解码 / 走文本窗口 /
/// 不可预览」，字节到文本时统一去 NUL、换行归一、UTF-8 校验与上限截断。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace azgui {

/// @brief 预览通道。
enum class PreviewKind : std::uint8_t {
    None,   ///< 不预览（目录/未知/二进制）
    Image,  ///< 图片：解压到临时目录后交给 `au::Image::load`
    Text,   ///< 文本：解压后按 UTF-8 窗口显示
};

/// @brief 按条目名后缀判定预览通道（大小写不敏感，只看最后一段扩展名）。
/// @param name 档案内条目名（UTF-8，可含 `/`）。
/// @return 预览通道。
[[nodiscard]] auto preview_kind_for(std::string_view name) -> PreviewKind;

/// @brief 把原始字节裁成可安全交给 `Text` 的 UTF-8 片段。
///
/// 规则：去 NUL；`\r\n`/`\r` 归一为 `\n`；丢弃除 `\n`/`\t` 外的 C0 控制符；
/// 非法 UTF-8 字节替换为 `?`；按 `max_bytes` 与 `max_lines` 双上限截断（不切断
/// 合法多字节序列）。
/// @param bytes 原始字节。
/// @param max_bytes 输出 UTF-8 字节上限。
/// @param max_lines 输出行数上限。
/// @return 可显示的文本；空输入返回空串。
[[nodiscard]] auto preview_text_from_bytes(const std::vector<std::uint8_t> &bytes,
                                           std::size_t max_bytes = 8192,
                                           std::size_t max_lines = 80)
    -> std::string;

}  // namespace azgui
