/// @file src/gui/main.cpp
/// @brief aurorazip-gui entry point (skeleton, codespec/specification/03-gui.md).
///
/// The shell proves the aurora integration path: declarative widget tree, reactive
/// state, and the single-threaded UI discipline (invariant I-3). No compression
/// logic lives here; user intent is compiled into a JobSpec and submitted through
/// the azapi C ABI exactly like the CLI does (invariant I-2).

#include <string>
#include <utility>
#include <vector>

#include "aurora/aurora.h"

#include "az/az_api.h"
#include "az/jobspec.h"
#include "az/version.h"

namespace azgui {

/// @brief Application root state (codespec/specification/03 §3).
struct AppState {
    au::State<std::string> status{std::string{"No archive selected."}};
    au::State<std::string> archive{std::string{"sample.7z"}};
    au::State<int> submissions{0};
};

/// @brief Submit a JobSpec through the C ABI and render the outcome into the status line.
///
/// During the skeleton stage the engine answers synchronously ("not implemented"),
/// so the call runs inline on the UI thread. Once the task scheduler lands this
/// becomes au::async with the reply posted back through MainQueue (invariant I-3);
/// the UI never blocks on a task handle.
/// @param job Compiled task.
/// @param state Root state to update.
void submit(const az::JobSpec &job, AppState &state) {
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    az_status submission = AZ_OK;
    az_task task = az_job_execute(job.to_json().c_str(), nullptr, nullptr, &submission);
    az_status status = submission;
    if (task != nullptr) {
        // The GUI task centre (TASK.md T5.5) will move this wait off the UI thread;
        // until then the skeleton blocks once per explicit submit.
        status = az_task_wait(task, 0, &detail);
        az_task_free(task);
    }

    std::string text{az::JobSpec::action_name(job.action)};
    text += " -> ";
    text += (status == AZ_OK) ? "ok" : (detail.message != nullptr ? detail.message : "failed");
    state.status.set(std::move(text));
    state.submissions.set(state.submissions.get() + 1);
}

/// @brief Derive a display-ready status line from the reactive state.
[[nodiscard]] auto status_label(AppState &state) -> au::Node {
    au::Text view;
    view.set_content(au::computed([status = state.status] {
        return au::LocalizedString{status.get()};
    }));
    return au::Node{std::move(view)};
}

/// @brief Build the widget tree.
/// @param state Root state captured by the callbacks.
/// @return Root node.
[[nodiscard]] auto build_root(AppState &state) -> au::Node {
    auto banner = au::Text(std::string{az::build_banner()});

    auto open_button = au::Button(std::string{"Select archive..."});
    open_button.set_on_click([&state] {
        // Real picking uses au::app::open_file once the wizard is wired (TASK.md T5.4).
        state.archive.set(std::string{"sample.7z"});
        state.status.set(std::string{"archive selected -- ready to compress"});
    });

    auto compress_button = au::Button(std::string{"Compress"});
    compress_button.set_on_click([&state] {
        az::JobSpec job;
        job.action = az::AzAction::Add;
        job.archive = state.archive.get();
        job.inputs = {std::string{"docs"}};
        submit(job, state);
    });

    auto extract_button = au::Button(std::string{"Extract"});
    extract_button.set_on_click([&state] {
        az::JobSpec job;
        job.action = az::AzAction::Extract;
        job.archive = state.archive.get();
        submit(job, state);
    });

    // Placeholder for the virtual entry list: the real one is LazyList-backed so a
    // 100k-entry archive stays smooth (codespec/specification/03 §3 AZ-GUI-02).
    auto list_hint = au::Text(std::string{"Archive contents (virtual list placeholder)"});
    auto counter = au::Text(std::string{"Submissions: 0"});

    return au::Node{au::Column({
        au::Node{std::move(banner)},
        au::Node{au::Row({au::Node{std::move(open_button)}, au::Node{std::move(compress_button)},
                          au::Node{std::move(extract_button)}})},
        au::Node{std::move(list_hint)},
        status_label(state),
        au::Node{std::move(counter)},
    })};
}

}  // namespace azgui

/// @brief Process entry: builds the scene and enters the frame loop.
/// @param argc Argument count (reserved for the shell `--job` handoff, TASK.md T6.2).
/// @param argv Argument vector.
/// @return Process exit code.
auto main(int argc, char **argv) -> int {
    (void)argc;
    (void)argv;

    azgui::AppState state;
    au::App()
        .title(az::kProduct)
        .size(1180, 760)
        .view(azgui::build_root(state))
        .run();
    return 0;
}
