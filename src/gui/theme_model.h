/// @file src/gui/theme_model.h
/// @brief 设计稿色板 → aurora 主题角色的纯映射（可脱离窗口单测对比度）。
#pragma once

#include "aurora/aurora.h"

namespace azgui {

/// @brief 启动即钉死的设计语言（03-gui.md §1：不等待首帧风格探测）。
/// @return 当前平台的风格轴。
[[nodiscard]] auto pinned_theme_style() -> au::ThemeStyle;

/// @brief 把 UI_DESIGN.html 的令牌映射到 aurora 主题角色（明暗两列同源）。
/// @param scheme 目标明暗档。
/// @return 套用设计稿色板的主题。
[[nodiscard]] auto design_theme(au::ColorScheme scheme) -> au::Theme;

} // namespace azgui
