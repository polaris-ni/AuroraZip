#pragma once

/// @file az/shell/host.h
/// @brief Pure shell-menu -> JobSpec compilation shared by the classic and Windows 11
///        context menus (codespec/specification/04 §2/§3, TASK.md T3.3).
///
/// No COM, no engine and no I/O live here, so the table is unit-testable without
/// explorer.exe and stays O(selected paths).

#include <string>
#include <vector>

#include "az/jobspec.h"

namespace az::shell {

/// @brief Menu item identifiers offered by the context menu (SPEC.md table 4-7).
enum class MenuCommand : int {
    ExtractHere = 0,
    SmartExtract,
    ExtractToNamedDir,
    ListAndPreview,
    CompressToZip,
    CompressTo7z,
    AddToArchive,
    TestIntegrity,
};

/// @brief Compile a menu selection plus the selected paths into a JobSpec.
/// @param command Menu item chosen.
/// @param paths Selected file system paths.
/// @return Ready-to-submit JobSpec.
[[nodiscard]] auto build_job(MenuCommand command, const std::vector<std::string> &paths) -> JobSpec;

/// @brief Whether a menu command should be handed off to the GUI process.
/// @param command Menu item chosen.
/// @return true when the GUI process should own the task.
[[nodiscard]] auto hands_off_to_gui(MenuCommand command) noexcept -> bool;

}  // namespace az::shell
