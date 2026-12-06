/// @file src/shell/shell_host.cpp
/// @brief Shell integration host (skeleton, codespec/specification/04).
///
/// The shipping form is azshext.dll injected into explorer.exe, so this translation
/// unit must stay free of heavy work and of any direct engine call: it assembles a
/// JobSpec and either hands it to azapi or spawns the main program (ARCHITECTURE §1).
/// COM interface plumbing (IContextMenu3 / IExplorerCommand) is TASK.md T6.1/T6.2.

#include <string>
#include <vector>

#include "az/jobspec.h"

namespace az::shell {

/// @brief Menu item identifiers offered by the context menu (SPEC.md table 4-7).
enum class MenuCommand : int {
    ExtractHere = 0,
    SmartExtract,
    ExtractToNamedDir,
    CompressToZip,
    CompressTo7z,
    AddToArchive,
    TestIntegrity,
};

/// @brief Compile a menu selection plus the selected paths into a JobSpec.
///
/// Pure function so the same table drives both the classic menu and the Windows 11
/// IExplorerCommand surface, and so multi-selection behaviour is unit-testable
/// without explorer (FR-SHL-03: 500 items must not time out -- O(items) only).
/// @param command Menu item chosen.
/// @param paths Selected file system paths.
/// @return Ready-to-submit JobSpec.
[[nodiscard]] auto build_job(MenuCommand command, const std::vector<std::string> &paths) -> JobSpec {
    JobSpec job;
    job.inputs = paths;
    job.assume_yes = true;  // context-menu actions never prompt interactively

    switch (command) {
    case MenuCommand::ExtractHere:
        job.action = AzAction::Extract;
        job.extract_mode = AzExtractMode::Here;
        break;
    case MenuCommand::SmartExtract:
        job.action = AzAction::Extract;
        job.extract_mode = AzExtractMode::Smart;
        break;
    case MenuCommand::ExtractToNamedDir:
        job.action = AzAction::Extract;
        job.extract_mode = AzExtractMode::NamedDir;
        break;
    case MenuCommand::CompressToZip:
        job.action = AzAction::Add;
        job.format = "zip";
        break;
    case MenuCommand::CompressTo7z:
        job.action = AzAction::Add;
        job.format = "7z";
        break;
    case MenuCommand::AddToArchive:
        job.action = AzAction::Add;  // wizard entry: opens the GUI (TASK.md T5.4)
        break;
    case MenuCommand::TestIntegrity:
        job.action = AzAction::Test;
        break;
    }

    // A single-path extract targets that archive; compress takes the archive name
    // from the first selected item's stem at runtime (not needed for validation).
    if (job.action == AzAction::Extract && !paths.empty()) {
        job.archive = paths.front();
        job.inputs.clear();
    }
    return job;
}

/// @brief Whether a menu command should be handed off to the GUI process.
///
/// Heavy or interactive actions leave the explorer process (AZ-SHL-01); light
/// non-interactive extracts can run in-process through azapi.
/// @param command Menu item chosen.
/// @return true when the GUI process should own the task.
[[nodiscard]] auto hands_off_to_gui(MenuCommand command) noexcept -> bool {
    return command == MenuCommand::AddToArchive;
}

}  // namespace az::shell
