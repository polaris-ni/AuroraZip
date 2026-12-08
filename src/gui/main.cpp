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

#ifdef _WIN32
#include <windows.h>
// shellapi.h 与 aurora 的消费端预编译头宏组合会冲突；这里只补声明所需的单个入口。
extern "C" __declspec(dllimport) wchar_t **__stdcall CommandLineToArgvW(const wchar_t *lp_cmd_line,
                                                                        int *num_args);
#endif

#include "aurora/aurora.h"

#include "az/az_api.h"
#include "az/jobspec.h"
#include "az/version.h"

namespace azgui {

/// @brief 本应用的单实例键（与 shell 关联、协议处理器共用）。
constexpr const char *kInstanceKey = "aurorazip.gui";

/// @brief 启动即钉死的设计语言（03-gui.md §1：不等待首帧风格探测）。
///
/// 风格轴在整个进程内不变；明暗轴仍由 OS 档驱动，见 `resolve_color_scheme`。
[[nodiscard]] constexpr auto pinned_theme_style() -> au::ThemeStyle {
#ifdef _WIN32
    return au::ThemeStyle::Windows;
#elif defined(__APPLE__)
    return au::ThemeStyle::MacOs;
#else
    return au::ThemeStyle::Gnome;
#endif
}

/// @brief Application root state (codespec/specification/03 §3).
struct AppState {
    au::State<std::string> status{std::string{"No archive selected."}};
    au::State<std::string> archive{std::string{"sample.7z"}};
    au::State<int> submissions{0};
    /// @brief 是否有后台任务在跑；关窗闸门据此决定是否询问（T5.5 接任务中心）。
    bool task_running = false;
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
    state.task_running = true;
    az_task task = az_job_execute(job.to_json().c_str(), nullptr, nullptr, &submission);
    az_status status = submission;
    if (task != nullptr) {
        // The GUI task centre (TASK.md T5.5) will move this wait off the UI thread;
        // until then the skeleton blocks once per explicit submit.
        status = az_task_wait(task, 0, &detail);
        az_task_free(task);
    }
    state.task_running = false;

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

/// @brief 取进程启动时的 UTF-8 命令行（Windows 走宽字符 API，避免 ANSI 代码页截断）。
///
/// @param argc CRT 参数个数（非 Windows 直接使用）。
/// @param argv CRT 参数向量（非 Windows 直接使用）。
/// @return argv[0] 为可执行路径，其余为参数，均为 UTF-8。
[[nodiscard]] auto utf8_arguments(int argc, char **argv) -> std::vector<std::string> {
#ifdef _WIN32
    (void)argc;
    int wide_count = 0;
    wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &wide_count);
    if (wide == nullptr) {
        return {argv[0] != nullptr ? argv[0] : ""};
    }
    std::vector<std::string> result;
    result.reserve(static_cast<std::size_t>(wide_count));
    for (int i = 0; i < wide_count; ++i) {
        const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) {
            continue;
        }
        std::string value(static_cast<std::size_t>(bytes - 1), '\0');
        (void)WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, value.data(), bytes, nullptr, nullptr);
        result.push_back(std::move(value));
    }
    LocalFree(wide);
    if (result.empty()) {
        result.emplace_back();
    }
    return result;
#else
    std::vector<std::string> result;
    result.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        result.emplace_back(argv[i] != nullptr ? argv[i] : "");
    }
    return result;
#endif
}

/// @brief 创建主窗口，按编译进来的后端选择工厂。
///
/// 这里不用 `au::App` 门面：T5.1 需要 `Application::set_on_close_requested` 与
/// `Application::set_on_os_color_scheme`，门面没有暴露这两个接线点。
/// @param opts 窗口选项（标题/逻辑尺寸）。
/// @return 窗口或结构化错误。
[[nodiscard]] auto create_main_window(const au::WindowOptions &opts) -> au::Result<std::unique_ptr<au::Window>> {
#if defined(AURORA_BACKEND_WIN32)
    return au::create_window(au::Win32Options{opts});
#elif defined(AURORA_BACKEND_GLFW)
    return au::create_window(au::GlfwOptions{opts});
#elif defined(AURORA_BACKEND_MACOS)
    return au::create_window(au::MacOSOptions{opts});
#elif defined(AURORA_BACKEND_X11)
    return au::create_window(au::X11Options{opts});
#elif defined(AURORA_BACKEND_WAYLAND)
    return au::create_window(au::WaylandOptions{opts});
#else
    return au::create_window(au::HeadlessOptions{opts});
#endif
}

}  // namespace azgui

/// @brief Process entry: single instance guard, theme wiring, close gate, frame loop.
/// @param argc Argument count (reserved for the shell `--job` handoff, TASK.md T6.2).
/// @param argv Argument vector.
/// @return Process exit code.
auto main(int argc, char **argv) -> int {
    const std::vector<std::string> arguments = azgui::utf8_arguments(argc, argv);
    const std::string executable_path = arguments.front();

    // 单实例：二次启动把 URI 转交给首实例后立即退出；转交失败才降级为新实例。
    au::AppIdentity identity;
    identity.executable_path = executable_path;
    identity.arguments.assign(arguments.begin() + 1, arguments.end());
    identity.instance_key = azgui::kInstanceKey;
    const auto outcome = au::SingleInstance::instance().acquire(identity);
    if (outcome && outcome.value() == au::SingleInstanceOutcome::Forwarded) {
        return 0;
    }

    azgui::AppState state;

    // 主题：显式钉风格档，明暗档跟随 OS。`scheme` 初值现读一次，运行期由
    // Application 的 OS 偏好回调推进；ThemeProvider 与窗口根主题两条路同时生效，
    // 保证窗口背景/标题栏与子树观感一致。
    au::State<au::ColorScheme> scheme{au::os_color_scheme()};
    auto theme = au::computed(
        [scheme] { return au::Theme::from_style(azgui::pinned_theme_style(), scheme.get()); });
    au::Node root{au::ThemeProvider{theme, azgui::build_root(state)}};

    au::WindowOptions options;
    options.title = az::kProduct;
    options.size = au::Size{.width = 1180.0F, .height = 760.0F};
    auto window = azgui::create_main_window(options);
    if (!window) {
        return 1;
    }
    auto main_window = std::move(window.value());
    main_window->set_theme_style(azgui::pinned_theme_style());

    au::Application app{au::Scene{std::move(root)}, std::move(main_window)};

    // 转交来的 URI/JobSpec 目前只落到状态行；真正的导入/解包路由在 T6.2。
    au::SingleInstance::instance().set_on_uri_received(
        [&state](std::string_view uri) { state.status.set(std::string{"Forwarded request: "} + std::string{uri}); });

    // 关窗闸门：无运行中任务直接放行；有任务时撤销关闭并提示（三选一对话框随 T5.5 任务中心落地）。
    app.set_on_close_requested([&state](au::WindowId, au::CloseRequestSource) -> bool {
        if (!state.task_running) {
            return true;
        }
        state.status.set(std::string{"A task is running. Cancel it before closing the window."});
        return false;
    });

    // OS 明暗切换：应用级状态是唯一去重源，主题 State 由它推进。
    app.set_on_os_color_scheme([scheme](au::ColorScheme next) { scheme.set(next); });
    app.refresh_os_color_scheme();
    scheme.set(app.os_color_scheme_state().get());

    app.run();
    au::SingleInstance::instance().release();
    return 0;
}
