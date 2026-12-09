#pragma once

namespace azgui {

/// @brief 注册本应用使用的全部图标语义名（ASCII snake_case → SVG 资产）。
///
/// aurora 的 `IconRegistry` 不内置任何资产，`Icon` / `IconButton` / `Chip` 都按语义名查询；
/// 未注册时控件跳过绘制（不崩溃、不画占位）。进程启动、建窗前调用一次即可。
/// @note Thread: main-thread only（注册表本身是进程级无锁表）。
void register_app_icons();

}  // namespace azgui
