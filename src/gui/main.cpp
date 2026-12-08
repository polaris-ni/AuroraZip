/// @file src/gui/main.cpp
/// @brief aurorazip-gui entry point (skeleton,
/// codespec/specification/03-gui.md).
///
/// The shell proves the aurora integration path: declarative widget tree,
/// reactive state, and the single-threaded UI discipline (invariant I-3). No
/// compression logic lives here; user intent is compiled into a JobSpec and
/// submitted through the azapi C ABI exactly like the CLI does (invariant I-2).

#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
// shellapi.h 与 aurora
// 的消费端预编译头宏组合会冲突；这里只补声明所需的单个入口。
extern "C" __declspec(dllimport) wchar_t **__stdcall
CommandLineToArgvW(const wchar_t *lp_cmd_line, int *num_args);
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

/// @brief 把 UI_DESIGN.html 的令牌映射到 aurora 主题角色（明暗两列同源）。
/// @param scheme 目标明暗档。
/// @return 套用设计稿色板的主题。
[[nodiscard]] auto design_theme(au::ColorScheme scheme) -> au::Theme {
  auto theme = au::Theme::from_style(pinned_theme_style(), scheme);
  const bool dark = scheme == au::ColorScheme::Dark;
  auto &r = theme.roles;
  r.primary = dark ? au::Color{96, 165, 250} : au::Color{59, 130, 246};
  r.on_primary = dark ? au::Color{23, 37, 84} : au::Color{255, 255, 255};
  r.primary_container = dark ? au::Color{30, 58, 95} : au::Color{219, 234, 254};
  r.on_primary_container =
      dark ? au::Color{191, 219, 254} : au::Color{30, 58, 138};
  r.secondary = dark ? au::Color{148, 163, 184} : au::Color{100, 116, 139};
  r.secondary_container =
      dark ? au::Color{46, 59, 78} : au::Color{226, 232, 240};
  r.on_secondary_container =
      dark ? au::Color{226, 232, 240} : au::Color{51, 65, 85};
  r.tertiary = dark ? au::Color{56, 189, 248} : au::Color{8, 145, 178};
  r.tertiary_container =
      dark ? au::Color{18, 59, 74} : au::Color{207, 250, 254};
  r.on_tertiary_container =
      dark ? au::Color{207, 250, 254} : au::Color{22, 78, 99};
  r.error = dark ? au::Color{248, 113, 113} : au::Color{220, 38, 38};
  r.error_container = dark ? au::Color{67, 34, 42} : au::Color{254, 226, 226};
  r.on_error_container =
      dark ? au::Color{254, 202, 202} : au::Color{127, 29, 29};
  r.surface = dark ? au::Color{23, 24, 28} : au::Color{255, 255, 255};
  r.surface_dim = dark ? au::Color{19, 20, 23} : au::Color{244, 245, 248};
  r.surface_container_lowest =
      dark ? au::Color{30, 32, 39} : au::Color{255, 255, 255};
  r.surface_container_low =
      dark ? au::Color{26, 27, 33} : au::Color{247, 248, 251};
  r.surface_container = dark ? au::Color{31, 33, 40} : au::Color{242, 243, 247};
  r.surface_container_high =
      dark ? au::Color{37, 40, 48} : au::Color{235, 237, 243};
  r.surface_container_highest =
      dark ? au::Color{44, 48, 64} : au::Color{228, 231, 239};
  r.on_surface = dark ? au::Color{236, 237, 239} : au::Color{23, 24, 28};
  r.on_surface_variant =
      dark ? au::Color{166, 170, 184} : au::Color{100, 104, 117};
  r.surface_variant = dark ? au::Color{38, 41, 51} : au::Color{237, 238, 244};
  r.outline = dark ? au::Color{138, 143, 157} : au::Color{122, 127, 140};
  r.inverse_surface = dark ? au::Color{236, 237, 239} : au::Color{43, 45, 54};
  r.inverse_on_surface =
      dark ? au::Color{27, 28, 34} : au::Color{242, 243, 247};
  r.focus_ring = dark ? au::Color{147, 197, 253} : au::Color{37, 99, 235};
  r.hover = dark ? au::Color{255, 255, 255, 15} : au::Color{23, 24, 28, 13};
  r.pressed = dark ? au::Color{255, 255, 255, 26} : au::Color{23, 24, 28, 23};
  return theme;
}

/// @brief Application root state (codespec/specification/03 §3).
struct AppState {
  au::State<std::string> status{std::string{"No archive selected."}};
  au::State<std::string> archive{std::string{"sample.7z"}};
  au::State<int> submissions{0};
  /// @brief 侧栏当前节点（详情面板标题与后续路径过滤源）。
  au::State<std::string> selected_nav{std::string{"Favorites"}};
  /// @brief 是否有后台任务在跑；关窗闸门据此决定是否询问（T5.5 接任务中心）。
  bool task_running = false;
};

/// @brief Submit a JobSpec through the C ABI and render the outcome into the
/// status line.
///
/// During the skeleton stage the engine answers synchronously ("not
/// implemented"), so the call runs inline on the UI thread. Once the task
/// scheduler lands this becomes au::async with the reply posted back through
/// MainQueue (invariant I-3); the UI never blocks on a task handle.
/// @param job Compiled task.
/// @param state Root state to update.
void submit(const az::JobSpec &job, AppState &state) {
  az_error_info detail = {};
  detail.struct_size = sizeof(az_error_info);
  az_status submission = AZ_OK;
  state.task_running = true;
  az_task task =
      az_job_execute(job.to_json().c_str(), nullptr, nullptr, &submission);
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
  text += (status == AZ_OK)
              ? "ok"
              : (detail.message != nullptr ? detail.message : "failed");
  state.status.set(std::move(text));
  state.submissions.set(state.submissions.get() + 1);
}

/// @brief Derive a display-ready status line from the reactive state.
[[nodiscard]] auto status_label(AppState &state) -> au::Node {
  au::Text view;
  view.set_content(au::computed(
      [status = state.status] { return au::LocalizedString{status.get()}; }));
  return au::Node{std::move(view)};
}

/// @brief 构建工具栏：动作入口 + 搜索框（03-gui.md §2 ToolBar）。
/// @param state Root state（按钮回调写状态）。
/// @return 工具栏节点。
[[nodiscard]] auto build_tool_bar(AppState &state) -> au::Node {
  auto open_button = au::Button(std::string{"Open"});
  open_button.set_on_click([&state] {
    // Real picking uses au::app::open_file once the wizard is wired (TASK.md
    // T5.4).
    state.archive.set(std::string{"sample.7z"});
    state.status.set(std::string{"archive selected -- ready to compress"});
  });

  auto add_button = au::Button(std::string{"Add"});
  add_button.set_on_click([&state] {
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

  auto test_button = au::Button(std::string{"Test"});
  test_button.set_on_click([&state] {
    state.status.set(std::string{"test archive -- task wiring lands in T5.5"});
  });

  auto view_button = au::Button(std::string{"View"});
  view_button.set_on_click([&state] {
    state.status.set(au::computed([archive = state.archive] {
                       return "view: " + archive.get();
                     }).get());
  });

  auto delete_button = au::Button(std::string{"Delete"});
  delete_button.set_on_click([&state] {
    state.status.set(
        std::string{"delete selected -- enabled after the entry list lands"});
  });

  auto search = au::TextInput(
      au::TextInputProps()
          .set_placeholder(std::string{"Search archive..."})
          .set_corner_radius(99.0F)
          .set_padding(au::EdgeInsets{
              .left = 14.0F, .top = 0.0F, .right = 14.0F, .bottom = 0.0F}));
  search.set_modifier(au::Modifier{}.width(236.0F).height(32.0F));

  auto bar = au::ToolBar(
      {au::Node{std::move(open_button)}, au::Node{std::move(add_button)},
       au::Node{std::move(extract_button)}, au::Node{std::move(test_button)},
       au::Node{std::move(view_button)}, au::Node{std::move(delete_button)},
       au::Node{std::move(search)}});
  bar.set_bar_height(48.0F);
  bar.set_gap(8.0F);
  // aurora-issue: AI-006 —— ToolBar 内部恒画 surface_container_low + 1dp
  // 底边线， 且横向 padding 固定 6dp；设计稿要求 surface 底、零描边、12dp
  // 内边距。
  return au::Node{std::move(bar)};
}

/// @brief 单子面板：按当前主题角色铺底，承载零分隔三栏中的留白层级。
///
/// 角色在绘制期从 `inherit_theme(ctx)` 解析，切换明暗档时无需重建控件树。
class ThemedPanel : public au::Container {
public:
  /// @brief 面板底色角色。
  enum class Role {
    Surface,            ///< 主内容表面。
    SurfaceContainerLow ///< 侧栏 / 详情 / 任务条的低层容器。
  };

  /// @brief 构造面板。
  /// @param child 唯一子节点。
  /// @param role 底色角色。
  /// @param radius 圆角半径（dp）。
  ThemedPanel(au::Node child, Role role, float radius = 0.0F)
      : role_(role), radius_(radius) {
    children_.push_back(std::move(child));
  }

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "ThemedPanel";
  }

protected:
  auto on_layout(const au::Constraints &c, const au::BuildContext &ctx)
      -> au::Size override {
    if (children_.empty()) {
      return c.constrain(au::Size{});
    }
    const au::Size size = children_[0].widget().layout(c, ctx);
    children_[0].set_bounds(au::Rect{.origin = au::Point{}, .size = size});
    return c.constrain(size);
  }

  auto on_paint(au::Painter &p, const au::Rect &bounds,
                const au::BuildContext &ctx) -> void override {
    const auto &roles = au::inherit_theme(ctx).roles;
    const au::Color color =
        role_ == Role::Surface ? roles.surface : roles.surface_container_low;
    if (radius_ > 0.0F) {
      p.fill_rounded_rect(bounds, radius_, color);
    } else {
      p.fill_rect(bounds, color);
    }
    au::Container::on_paint(p, bounds, ctx);
  }

private:
  Role role_;
  float radius_;
};

/// @brief 构建左侧导航：收藏 / 最近 / 文件系统树（03-gui.md §2 SideNav）。
/// @param state Root state（选中节点回写）。
/// @return 侧栏节点。
[[nodiscard]] auto build_side_nav(AppState &state) -> au::Node {
  auto tree = std::make_shared<au::TreeView>(std::vector<au::TreeItem>{
      au::TreeItem{.label = "Favorites",
                   .children = {au::TreeItem{.label = "Documents"},
                                au::TreeItem{.label = "Projects"}},
                   .expanded = true},
      au::TreeItem{.label = "Recent",
                   .children = {au::TreeItem{.label = "budget-2026.xlsx"},
                                au::TreeItem{.label = "aurora-build.zip"}},
                   .expanded = true},
      au::TreeItem{.label = "This PC",
                   .children = {au::TreeItem{.label = "Local Disk (C:)"},
                                au::TreeItem{.label = "Data (D:)"}},
                   .expanded = true},
  });
  tree->set_on_select([&state, raw = tree.get()](int row) {
    state.selected_nav.set(raw->visible_label(row));
  });
  tree->set_modifier(au::Modifier{}.expand());

  auto header = au::Text(au::TextProps()
                             .set_content(std::string{"Navigation"})
                             .set_font_size(13.0F));
  auto column =
      au::Column({au::Node{std::move(header)}, au::Node{std::move(tree)}});
  column.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 10.0F, .top = 14.0F, .right = 10.0F, .bottom = 14.0F}));

  ThemedPanel panel(au::Node{std::move(column)},
                    ThemedPanel::Role::SurfaceContainerLow);
  panel.set_modifier(au::Modifier{}.width(224.0F));
  return au::Node{std::move(panel)};
}

/// @brief 条目行（名称弹性 / 大小 92 / 压缩后 92 / 修改时间 104 / 标志 28）。
[[nodiscard]] auto entry_row(const std::vector<std::string> &cells)
    -> au::Node {
  const std::array<float, 5> widths{0.0F, 92.0F, 92.0F, 104.0F, 28.0F};
  std::vector<au::Node> children;
  children.reserve(cells.size());
  for (std::size_t i = 0; i < cells.size() && i < widths.size(); ++i) {
    au::Text cell(au::TextProps().set_content(cells[i]).set_font_size(13.0F));
    cell.set_modifier(i == 0 ? au::Modifier{}.expand()
                             : au::Modifier{}.width(widths[i]));
    children.emplace_back(std::move(cell));
  }
  au::Row row(std::move(children));
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.height(32.0F));
  return au::Node{std::move(row)};
}

/// @brief 构建条目区：表头 + 虚拟列表占位（T5.3 接真实枚举数据）。
/// @param state Root state（表头显示当前档案）。
/// @return 条目区节点。
[[nodiscard]] auto build_entry_view(AppState &state) -> au::Node {
  auto header = entry_row({"Name", "Size", "Packed", "Modified", ""});
  const std::vector<std::vector<std::string>> rows{
      {"docs/", "--", "--", "12-08 09:10", "D"},
      {"docs/readme.md", "4.1 KB", "1.8 KB", "12-08 09:10", "A"},
      {"docs/report.pdf", "1.2 MB", "480 KB", "12-08 10:22", "A"},
      {"assets/", "--", "--", "12-07 18:04", "D"},
      {"assets/logo.png", "32.4 KB", "31.9 KB", "12-07 18:04", "A"},
  };
  auto list = au::LazyList(
      static_cast<int>(rows.size()),
      [rows](int index) -> au::Node {
        return entry_row(rows[static_cast<std::size_t>(index)]);
      },
      32.0F);
  list.set_modifier(au::Modifier{}.expand());

  auto column = au::Column({header, au::Node{std::move(list)}});
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.expand().padding(12.0F));
  return au::Node{std::move(column)};
}

/// @brief 构建详情面板：选中节点 / 条目属性占位（03-gui.md §2 DetailsPane）。
/// @param state Root state（标题跟随侧栏选中）。
/// @return 详情面板节点。
[[nodiscard]] auto build_details_pane(AppState &state) -> au::Node {
  auto heading =
      au::Text(au::TextProps()
                   .set_content(au::computed([nav = state.selected_nav] {
                     return au::LocalizedString{"Details · " + nav.get()};
                   }))
                   .set_font_size(15.0F));
  auto hint =
      au::Text(au::TextProps()
                   .set_content(std::string{
                       "Select an archive entry to inspect its properties."})
                   .set_font_size(13.0F));

  const auto kv = [](std::string label, std::string value) -> au::Node {
    auto key = au::Text(
        au::TextProps().set_content(std::move(label)).set_font_size(12.0F));
    key.set_modifier(au::Modifier{}.width(96.0F));
    auto val = au::Text(
        au::TextProps().set_content(std::move(value)).set_font_size(13.0F));
    val.set_modifier(au::Modifier{}.expand());
    auto row = au::Row({au::Node{std::move(key)}, au::Node{std::move(val)}});
    row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    row.set_modifier(au::Modifier{}.height(24.0F));
    return au::Node{std::move(row)};
  };

  auto column =
      au::Column({au::Node{std::move(heading)}, au::Node{std::move(hint)},
                  au::Node{au::Text(au::TextProps()
                                        .set_content(std::string{"Preview"})
                                        .set_font_size(12.0F))},
                  kv("Name", "readme.md"), kv("Path", "docs/readme.md"),
                  kv("Size", "4.1 KB"), kv("Packed", "1.8 KB"),
                  kv("Method", "Deflate64"), kv("Modified", "12-08 09:10")});
  column.set_modifier(au::Modifier{}.padding(18.0F));
  ThemedPanel panel(au::Node{std::move(column)},
                    ThemedPanel::Role::SurfaceContainerLow);
  panel.set_modifier(au::Modifier{}.width(288.0F));
  return au::Node{std::move(panel)};
}

/// @brief 构建任务中心占位条（T5.5 接 TaskDock 真数据）。
/// @return 任务条节点。
[[nodiscard]] auto build_task_dock(AppState &state) -> au::Node {
  auto task_text = au::Text(
      au::TextProps()
          .set_content(au::computed([submissions = state.submissions] {
            return au::LocalizedString{"Task dock · active: 0 · submitted: " +
                                       std::to_string(submissions.get())};
          }))
          .set_font_size(12.0F));
  auto row = au::Row({au::Node{std::move(task_text)}});
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 14.0F, .top = 0.0F, .right = 14.0F, .bottom = 0.0F}));

  ThemedPanel card(au::Node{std::move(row)},
                   ThemedPanel::Role::SurfaceContainerLow, 14.0F);
  card.set_modifier(au::Modifier{}.expand().height(48.0F));
  auto outer = au::Row({au::Node{std::move(card)}});
  outer.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  outer.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 12.0F, .top = 0.0F, .right = 12.0F, .bottom = 10.0F}));
  return au::Node{std::move(outer)};
}

/// @brief 构建状态栏：状态文本 + 版本号（03-gui.md §2 StatusBar）。
/// @param state Root state。
/// @return 状态栏节点。
[[nodiscard]] auto build_status_bar(AppState &state) -> au::Node {
  auto version = au::Text(au::TextProps()
                              .set_content(std::string{az::build_banner()})
                              .set_font_size(11.0F));
  auto bar = au::StatusBar({status_label(state), au::Node{std::move(version)}});
  bar.set_bar_height(34.0F);
  // aurora-issue: AI-006 —— StatusBar 内部恒画 surface_container_low + 1dp
  // 顶边线， 且内边距固定 6dp；设计稿要求 surface 底、零描边、水平 16dp。
  return au::Node{std::move(bar)};
}

/// @brief Build the widget tree.
/// @param state Root state captured by the callbacks.
/// @return Root node.
[[nodiscard]] auto build_root(AppState &state) -> au::Node {
  auto side_nav = build_side_nav(state);
  auto entry_view = build_entry_view(state);
  auto details_pane = build_details_pane(state);

  // 详情面板固定 288dp，侧栏固定 224dp，条目区吃掉剩余宽度（UI_DESIGN
  // 基准窗口）。
  auto body = au::Row(
      {std::move(side_nav), std::move(entry_view), std::move(details_pane)});
  body.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  body.set_modifier(au::Modifier{}.expand());

  auto root = au::Column({build_tool_bar(state), std::move(body),
                          build_task_dock(state), build_status_bar(state)});
  root.set_main_axis_size(au::MainAxisSize::Max);
  root.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  root.set_modifier(au::Modifier{}.expand());
  return au::Node{std::move(root)};
}

/// @brief 取进程启动时的 UTF-8 命令行（Windows 走宽字符 API，避免 ANSI
/// 代码页截断）。
///
/// @param argc CRT 参数个数（非 Windows 直接使用）。
/// @param argv CRT 参数向量（非 Windows 直接使用）。
/// @return argv[0] 为可执行路径，其余为参数，均为 UTF-8。
[[nodiscard]] auto utf8_arguments(int argc, char **argv)
    -> std::vector<std::string> {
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
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0,
                                          nullptr, nullptr);
    if (bytes <= 0) {
      continue;
    }
    std::string value(static_cast<std::size_t>(bytes - 1), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, value.data(), bytes,
                              nullptr, nullptr);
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
[[nodiscard]] auto create_main_window(const au::WindowOptions &opts)
    -> au::Result<std::unique_ptr<au::Window>> {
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

} // namespace azgui

/// @brief Process entry: single instance guard, theme wiring, close gate, frame
/// loop.
/// @param argc Argument count (reserved for the shell `--job` handoff, TASK.md
/// T6.2).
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
  auto theme =
      au::computed([scheme] { return azgui::design_theme(scheme.get()); });

  au::WindowOptions options;
  options.title = az::kProduct;
  // 逻辑 dp：后端按落位显示器的 DPI 换算物理像素，并在建窗期按工作区裁剪。
  options.size = au::Size{.width = 1180.0F, .height = 760.0F};
  auto window = azgui::create_main_window(options);
  if (!window) {
    return 1;
  }
  auto main_window = std::move(window.value());
  main_window->set_theme_style(azgui::pinned_theme_style());

  au::Node root{au::ThemeProvider{theme, azgui::build_root(state)}};

  au::Application app{au::Scene{std::move(root)}, std::move(main_window)};

  // 转交来的 URI/JobSpec 目前只落到状态行；真正的导入/解包路由在 T6.2。
  au::SingleInstance::instance().set_on_uri_received(
      [&state](std::string_view uri) {
        state.status.set(std::string{"Forwarded request: "} + std::string{uri});
      });

  // 关窗闸门：无运行中任务直接放行；有任务时撤销关闭并提示（三选一对话框随 T5.5
  // 任务中心落地）。
  app.set_on_close_requested([&state](au::WindowId,
                                      au::CloseRequestSource) -> bool {
    if (!state.task_running) {
      return true;
    }
    state.status.set(
        std::string{"A task is running. Cancel it before closing the window."});
    return false;
  });

  // OS 明暗切换：应用级状态是唯一去重源，主题 State 由它推进。
  app.set_on_os_color_scheme(
      [scheme](au::ColorScheme next) { scheme.set(next); });
  app.refresh_os_color_scheme();
  scheme.set(app.os_color_scheme_state().get());

  app.run();
  au::SingleInstance::instance().release();
  return 0;
}
