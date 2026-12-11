#pragma once

/// @file az/shell/azshext.h
/// @brief Stable identity of the AuroraZip shell extension DLL (TASK.md T6.1).

#include <windows.h>

#if defined(_WIN32)
#if defined(AZSHEXT_BUILDING)
#define AZSHEXT_API __declspec(dllexport)
#else
#define AZSHEXT_API __declspec(dllimport)
#endif
#else
#define AZSHEXT_API
#endif

namespace az::shell {

/// @brief CLSID registered for the classic context-menu handler.
/// @return Static GUID.
AZSHEXT_API auto context_menu_clsid() noexcept -> const CLSID &;

/// @brief CLSID registered as the Windows 11 `IExplorerCommand` handler.
/// @return Static GUID.
AZSHEXT_API auto explorer_command_clsid() noexcept -> const CLSID &;

} // namespace az::shell
