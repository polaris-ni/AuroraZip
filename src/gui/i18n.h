#pragma once

/// @brief GUI 词表接线：把构建期 `gen_i18n` 产出的 AUM1 词表载入 aurora 消息目录，
/// 并给出本进程应使用的区域设置（03-gui.md §7 本地化）。
/// @file gui/i18n.h

#include "aurora/i18n/locale.h"

namespace azgui {

/// @brief 载入词表并钉住缺省区域（英文档）。
///
/// 调用时机：建窗之前、`default_catalog()` 尚为空时一次完成。词表二进制由
/// `aurora_i18n_generate` 落至可执行文件同目录（`messages_en.bin`）；读不到时不报错，
/// 全部文案回落各调用点的英文兜底。
/// @return 词表载入成功为 true；找不到或格式错误为 false（界面走兜底）。
/// @note Thread: main-thread only
auto initialize_i18n() -> bool;

/// @brief 本进程的区域设置：`AURORAZIP_GUI_LOCALE` 覆盖 > 系统 UI 语言 > 英文。
///
/// 词表只带 `en` 与 `zh-Hans-CN` 两档；系统为繁中/其他语言时按语义就近挑选（繁中 → 简中档
/// 不在词表内，故落英文），避免出现「半档」标签。
/// @return 已规范到词表支持范围（`en` 或 `zh-Hans-CN`）的区域设置。
/// @note Thread: main-thread only
[[nodiscard]] auto app_locale() -> aurora::Locale;

} // namespace azgui
