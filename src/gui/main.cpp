/// @file src/gui/main.cpp
/// @brief aurorazip-gui entry point (skeleton,
/// codespec/specification/03-gui.md).
///
/// The shell proves the aurora integration path: declarative widget tree,
/// reactive state, and the single-threaded UI discipline (invariant I-3). No
/// compression logic lives here; user intent is compiled into a JobSpec and
/// submitted through the azapi C ABI exactly like the CLI does (invariant I-2).

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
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

#include "aurora/app/file_dialog.h"
#include "aurora/aurora.h"
#include "aurora/state/async.h"

#include "az/az_api.h"
#include "az/crypto/password.h"
#include "az/jobspec.h"
#include "az/version.h"
#include "gui/entry_index.h"
#include "gui/wizard_model.h"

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

/// @brief 压缩向导的 UI 状态（03-gui.md §4 FR-GUI-04）。
///
/// 只放可在主线程安全读取的表单值；密码在提交瞬间装入 SecureBuffer 并清空这里。
struct WizardState {
  au::State<int> step{0};
  au::State<std::string> archive{std::string{"archive.zip"}};
  au::State<int> format{0}; ///< WizardFormat 的整数序号
  au::State<int> level{5};
  au::State<bool> solid{false};
  au::State<std::string> threads{std::string{"0"}};
  au::State<std::string> dict{std::string{}};
  au::State<bool> encrypt{false};
  au::State<std::string> password{std::string{}};
  au::State<std::string> confirm{std::string{}};
  au::State<bool> encrypt_names{false};
  au::State<bool> remember{false};
  au::State<int> volume{0}; ///< 0 = none, 1 = 700m, 2 = 4g, 3 = custom
  au::State<std::string> volume_custom{std::string{}};
  au::State<int> post_action{0}; ///< none / shutdown / sleep / exit
  au::State<std::string> comment{std::string{}};
  au::State<std::string> include{std::string{}};
  au::State<std::string> exclude{std::string{}};
  au::State<std::string> error{std::string{}};
  au::State<int> input_count{0};

  std::vector<std::string> inputs;  ///< 主线程持有的输入路径集合
  au::Dialog *dialog = nullptr;     ///< 非拥有；覆盖层根
  au::Widget *scene_root = nullptr; ///< 非拥有；打开/关闭后请求整树重排
  au::Form *archive_form = nullptr;
  au::Form *password_form = nullptr;
  bool initialized = false;
};

/// @brief Application root state (codespec/specification/03 §3).
struct AppState {
  au::State<std::string> status{std::string{"No archive selected."}};
  au::State<std::string> archive{std::string{"sample.7z"}};
  au::State<int> submissions{0};
  /// @brief 侧栏当前节点（详情面板标题与后续路径过滤源）。
  au::State<std::string> selected_nav{std::string{"Favorites"}};
  /// @brief 过滤后的可见条目数（状态栏计数）。
  au::State<int> visible_entries{0};

  /// @brief 档案条目快照；加载后不变，后台搜索只读它。
  std::shared_ptr<const std::vector<EntryInfo>> entries;
  /// @brief 条目虚拟列表；搜索/排序结果回主线程后换 builder。
  std::shared_ptr<au::LazyList> entry_list;

  /// @brief 当前查询词（搜索框每次编辑写入）。
  au::State<std::string> query{std::string{}};
  /// @brief 当前排序键与方向（表头点击写入）。
  au::State<EntryColumn> sort_column{EntryColumn::Name};
  au::State<bool> sort_ascending{true};
  /// @brief 查询世代：只有最新一次的结果允许换列表（丢弃迟到结果）。
  std::uint64_t query_generation = 0;
  /// @brief 场景根控件（非拥有）；异步结果换表后请求整树重排。
  au::Widget *scene_root = nullptr;
  /// @brief 压缩向导（模态覆盖层）。
  WizardState wizard;

  /// @brief 是否有后台任务在跑；关窗闸门据此决定是否询问（T5.5 接任务中心）。
  bool task_running = false;
};

/// @brief 按当前查询词/排序参数在后台重算可见下标（回投主线程换列表）。
void refresh_entries_async(AppState &state);

/// @brief 点击表头：同列切方向，异列换键并回到升序。
void toggle_entry_sort(AppState &state, EntryColumn column);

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
  az_task task = nullptr;
  if (job.password && !job.password->empty()) {
    // 密码只能经 ready 句柄附加（FR-CLI-04，不变量 I-4），JSON 里永远没有它。
    task = az_job_from_json(job.to_json().c_str(), &detail);
    if (task != nullptr) {
      const auto bytes = job.password->bytes();
      submission = az_job_set_password(
          task, reinterpret_cast<const char *>(bytes.data()), bytes.size(),
          &detail);
      if (submission == AZ_OK) {
        submission = az_task_start(task, nullptr, nullptr, &detail);
      }
    }
  } else {
    task = az_job_execute(job.to_json().c_str(), nullptr, nullptr, &submission);
  }
  az_status status = submission;
  if (task != nullptr && submission == AZ_OK) {
    // The GUI task centre (TASK.md T5.5) will move this wait off the UI thread;
    // until then the skeleton blocks once per explicit submit.
    status = az_task_wait(task, 0, &detail);
  }
  if (task != nullptr) {
    az_task_free(task);
  }
  if (job.password) {
    job.password->clear();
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

/// @brief 向导当前格式（整数序号 → 可创建容器）。
[[nodiscard]] auto wizard_format(int index) -> WizardFormat {
  switch (index) {
  case 1:
    return WizardFormat::SevenZip;
  case 2:
    return WizardFormat::Tar;
  case 3:
    return WizardFormat::Zstd;
  default:
    return WizardFormat::Zip;
  }
}

/// @brief 把输出路径换成目标格式扩展名。
[[nodiscard]] auto with_format_extension(const std::string &path, int index)
    -> std::string {
  try {
    std::filesystem::path candidate{path};
    candidate.replace_extension(format_extension(wizard_format(index)));
    return candidate.string();
  } catch (const std::filesystem::filesystem_error &) {
    return path;
  }
}

/// @brief 分卷选择 → JobSpec 的 volume 文本。
[[nodiscard]] auto wizard_volume_text(const WizardState &wizard)
    -> std::string {
  switch (wizard.volume.get()) {
  case 1:
    return "700m";
  case 2:
    return "4g";
  case 3:
    return wizard.volume_custom.get();
  default:
    return {};
  }
}

/// @brief 完成后动作选择 → JobSpec 的 post_action 文本。
[[nodiscard]] auto wizard_post_action_text(const WizardState &wizard)
    -> std::string {
  switch (wizard.post_action.get()) {
  case 1:
    return "sleep";
  case 2:
    return "shutdown";
  case 3:
    return "exit";
  default:
    return "none";
  }
}

/// @brief 把向导状态收成模型值（密码只在本轮表单里短暂存在）。
[[nodiscard]] auto current_wizard_values(const WizardState &wizard)
    -> WizardValues {
  WizardValues values;
  values.archive = wizard.archive.get();
  values.format = wizard_format(wizard.format.get());
  values.level = wizard.level.get();
  values.threads = std::atoi(wizard.threads.get().c_str());
  values.dict = wizard.dict.get();
  values.solid = wizard.solid.get();
  values.encrypt = !wizard.password.get().empty();
  values.password = wizard.password.get();
  values.confirm = wizard.confirm.get();
  values.encrypt_names = false;
  values.volume = wizard_volume_text(wizard);
  values.post_action = wizard_post_action_text(wizard);
  values.comment = wizard.comment.get();
  values.inputs = wizard.inputs;
  values.include_patterns = parse_pattern_lines(wizard.include.get());
  values.exclude_patterns = parse_pattern_lines(wizard.exclude.get());
  return values;
}

/// @brief 页脚实时命令行镜像（从同一份 JobSpec 反向渲染）。
[[nodiscard]] auto wizard_mirror(const WizardState &wizard) -> std::string {
  return wizard_cli_mirror(current_wizard_values(wizard));
}

/// @brief 清空表单里的密码文本（提交/取消后立即调用）。
void clear_wizard_secret(WizardState &wizard) {
  wizard.password.set(std::string{});
  wizard.confirm.set(std::string{});
}

/// @brief 文字标签（固定宽度，供两列表单对齐）。
[[nodiscard]] auto wizard_label(const char *text) -> au::Node {
  auto label = au::Text(
      au::TextProps().set_content(std::string{text}).set_font_size(12.0F));
  label.set_modifier(au::Modifier{}.width(104.0F));
  return au::Node{std::move(label)};
}

/// @brief 两列表单行：左标签 + 右控件。
[[nodiscard]] auto wizard_row(const char *label, au::Node control) -> au::Node {
  auto row = au::Row({wizard_label(label), std::move(control)});
  row.set_gap(14.0F);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  return au::Node{std::move(row)};
}

/// @brief 表单说明文字（12pt，变体色）。
[[nodiscard]] auto wizard_hint(au::State<std::string> text) -> au::Node {
  au::Text hint;
  hint.set_content(
      au::computed([text] { return au::LocalizedString{text.get()}; }));
  hint.set_font_size(11.0F);
  return au::Node{std::move(hint)};
}

/// @brief 四步轨：圆点 + 进度轨，当前步主色、已完成步容器色（设计稿 .steps）。
class WizardStepRail : public au::Widget {
public:
  /// @brief 绑定当前步骤状态。
  explicit WizardStepRail(au::State<int> step) : step_(std::move(step)) {}

  /// @brief 类型名。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "WizardStepRail";
  }

  /// @brief 订阅步骤状态，切步即重绘。
  auto collect_signals(au::StateSink &out) -> void override { out.push(step_); }

protected:
  auto on_layout(const au::Constraints &c, const au::BuildContext &)
      -> au::Size override {
    return c.constrain(au::Size{.width = 720.0F, .height = 56.0F});
  }

  auto on_paint(au::Painter &p, const au::Rect &bounds,
                const au::BuildContext &ctx) -> void override {
    const auto &roles = au::inherit_theme(ctx).roles;
    constexpr std::array<const char *, 4> kLabels{
        "Target & format", "Compression", "Encryption", "Volume & finish"};
    const float segment = bounds.size.width / 4.0F;
    const float radius = 12.0F;
    const float center_y = bounds.origin.y + 20.0F;
    const au::Font number_font{.size_pt = 11.0F};
    const au::Font label_font{.size_pt = 12.0F};

    for (int i = 0; i < 4; ++i) {
      const float center_x = bounds.origin.x + segment * i + 18.0F;
      const bool done = i < step_.get();
      const bool current = i == step_.get();
      const au::Color fill = current ? roles.primary
                             : done  ? roles.primary_container
                                     : roles.surface_container_high;
      const au::Color text = current ? roles.on_primary
                             : done  ? roles.on_primary_container
                                     : roles.on_surface_variant;
      p.fill_rounded_rect(au::Rect{.origin = au::Point{.x = center_x - radius,
                                                       .y = center_y - radius},
                                   .size = au::Size{.width = radius * 2.0F,
                                                    .height = radius * 2.0F}},
                          radius, fill);
      const std::string mark = done ? "v" : std::to_string(i + 1);
      p.draw_text(au::Rect{.origin = au::Point{.x = center_x - 4.0F,
                                               .y = center_y - 7.0F},
                           .size = au::Size{.width = 12.0F, .height = 18.0F}},
                  mark, number_font, text);
      p.draw_text(
          au::Rect{.origin = au::Point{.x = center_x - radius,
                                       .y = center_y + radius + 4.0F},
                   .size = au::Size{.width = segment - 10.0F, .height = 16.0F}},
          kLabels[static_cast<std::size_t>(i)], label_font,
          current ? roles.on_surface : roles.on_surface_variant);
      if (i < 3) {
        const float line_x = center_x + radius + 4.0F;
        const float line_w = segment - radius * 2.0F - 12.0F;
        p.fill_rect(
            au::Rect{.origin = au::Point{.x = line_x, .y = center_y - 1.0F},
                     .size = au::Size{.width = line_w, .height = 2.0F}},
            done ? roles.primary_container : roles.surface_container_high);
      }
    }
  }

private:
  au::State<int> step_;
};

/// @brief 构建向导第 1 步：输出路径与容器格式。
[[nodiscard]] auto build_wizard_page_target(WizardState &wizard,
                                            AppState &state) -> au::Node {
  auto output =
      au::TextInput(au::TextInputProps()
                        .set_value(wizard.archive)
                        .set_font_size(13.0F)
                        .set_placeholder(std::string{"D:/out/photos.zip"})
                        .set_corner_radius(8.0F));
  output.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto choose_output = au::Button(std::string{"Browse"});
  choose_output.set_on_click([&wizard] {
    au::file_dialog::Options options;
    options.title = "Choose output archive";
    options.suggested_name =
        std::filesystem::path{wizard.archive.get()}.filename().string();
    options.default_extension =
        format_extension(wizard_format(wizard.format.get())) + 1;
    auto picked = au::file_dialog::save_file(options);
    if (picked && !picked.value().empty()) {
      wizard.archive.set(picked.value());
    }
  });

  auto output_row = au::Row(
      {au::Node{std::move(output)}, au::Node{std::move(choose_output)}});
  output_row.set_gap(8.0F);
  output_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  output_row.set_modifier(au::Modifier{}.expand());

  auto archive_field = au::FormField(
      wizard_row("Output file", au::Node{std::move(output_row)}),
      [&wizard] { return wizard.archive.get(); },
      [&wizard](const std::string &value) -> std::string {
        if (value.empty()) {
          return "output file is required";
        }
        const std::string expected =
            format_extension(wizard_format(wizard.format.get()));
        if (value.size() < expected.size() ||
            value.compare(value.size() - expected.size(), expected.size(),
                          expected) != 0) {
          return std::string{"output must end with "} + expected;
        }
        return {};
      });

  auto format =
      au::SegmentedControl({"zip", "7z", "tar", "zstd"}, wizard.format.get());
  format.set_font_size(12.0F);
  format.set_corner_radius(8.0F);
  format.set_on_change([&wizard](int index) {
    wizard.format.set(index);
    wizard.archive.set(with_format_extension(wizard.archive.get(), index));
  });
  format.set_modifier(au::Modifier{}.expand().height(30.0F));
  auto format_field = au::FormField(
      wizard_row("Format", au::Node{std::move(format)}),
      [] { return std::string{}; },
      [](const std::string &) { return std::string{}; });

  auto form = std::make_shared<au::Form>(std::vector<au::Node>{
      au::Node{std::move(archive_field)}, au::Node{std::move(format_field)}});
  form->set_gap(12.0F);
  wizard.archive_form = form.get();

  auto count = au::Text(au::TextProps().set_font_size(12.0F).set_content(
      au::computed([count = wizard.input_count] {
        return au::LocalizedString{std::to_string(count.get()) + " input(s)"};
      })));
  auto choose_inputs = au::Button(std::string{"Choose files"});
  choose_inputs.set_on_click([&wizard, &state] {
    au::file_dialog::Options options;
    options.title = "Choose files to compress";
    auto picked = au::file_dialog::open_file(options);
    if (picked && !picked.value().empty()) {
      wizard.inputs = picked.value();
      wizard.input_count.set(static_cast<int>(wizard.inputs.size()));
      state.status.set(std::to_string(wizard.inputs.size()) +
                       " input(s) selected");
    }
  });
  auto input_row =
      au::Row({wizard_label("Input set"), au::Node{std::move(count)},
               au::Node{std::move(choose_inputs)}});
  input_row.set_gap(12.0F);
  input_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  auto inputs_hint = wizard_hint(wizard.error);

  auto column =
      au::Column({au::Node{std::move(form)}, au::Node{std::move(input_row)},
                  au::Node{std::move(inputs_hint)}});
  column.set_gap(14.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_modifier(au::Modifier{}.width(720.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 12.0F, .right = 22.0F, .bottom = 12.0F}));
  return au::Node{std::move(column)};
}

/// @brief 构建向导第 2 步：级别、固实与高级折叠。
[[nodiscard]] auto build_wizard_page_level(WizardState &wizard, AppState &state)
    -> au::Node {
  constexpr std::array<const char *, 5> kLevels{"1 fast", "3", "5 balanced",
                                                "7", "9 max"};
  int selected = 0;
  for (int i = 0; i < 5; ++i) {
    const int value[] = {1, 3, 5, 7, 9};
    if (value[i] == wizard.level.get()) {
      selected = i;
    }
  }
  auto level = au::SegmentedControl(
      {kLevels[0], kLevels[1], kLevels[2], kLevels[3], kLevels[4]}, selected);
  level.set_font_size(12.0F);
  level.set_corner_radius(8.0F);
  level.set_on_change([&wizard](int index) {
    const int value[] = {1, 3, 5, 7, 9};
    wizard.level.set(value[index]);
  });
  level.set_modifier(au::Modifier{}.expand().height(30.0F));

  auto solid = au::Switch(wizard.solid);
  solid.set_on_changed([&wizard](bool value) { wizard.solid.set(value); });
  solid.set_modifier(au::Modifier{}.width(44.0F).height(24.0F));

  auto threads = au::TextInput(au::TextInputProps()
                                   .set_value(wizard.threads)
                                   .set_font_size(13.0F)
                                   .set_corner_radius(8.0F));
  threads.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto dict = au::TextInput(au::TextInputProps()
                                .set_value(wizard.dict)
                                .set_font_size(13.0F)
                                .set_placeholder(std::string{"e.g. 16m"})
                                .set_corner_radius(8.0F));
  dict.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto include = au::TextInput(au::TextInputProps()
                                   .set_value(wizard.include)
                                   .set_font_size(13.0F)
                                   .set_placeholder(std::string{"*.jpg, *.png"})
                                   .set_corner_radius(8.0F));
  include.set_modifier(au::Modifier{}.expand().height(32.0F));
  auto exclude = au::TextInput(au::TextInputProps()
                                   .set_value(wizard.exclude)
                                   .set_font_size(13.0F)
                                   .set_placeholder(std::string{"*.tmp"})
                                   .set_corner_radius(8.0F));
  exclude.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto advanced =
      au::Column({wizard_row("Threads", au::Node{std::move(threads)}),
                  wizard_row("Dictionary", au::Node{std::move(dict)}),
                  wizard_row("Include", au::Node{std::move(include)}),
                  wizard_row("Exclude", au::Node{std::move(exclude)})});
  advanced.set_gap(10.0F);
  advanced.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);

  auto advanced_panel = au::ExpansionPanel(
      "Advanced", au::Node{std::move(advanced)},
      std::getenv("AURORAZIP_GUI_WIZARD_ADVANCED") != nullptr);

  auto column = au::Column(
      {wizard_row("Level", au::Node{std::move(level)}),
       wizard_row("Solid block", au::Node{std::move(solid)}),
       au::Node{std::move(advanced_panel)}, wizard_hint(wizard.error)});
  column.set_gap(12.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_modifier(au::Modifier{}.width(720.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 12.0F, .right = 22.0F, .bottom = 12.0F}));
  return au::Node{std::move(column)};
}

/// @brief 构建向导第 3 步：加密格式与密码。
[[nodiscard]] auto build_wizard_page_encrypt(WizardState &wizard,
                                             AppState &state) -> au::Node {
  auto format = au::SegmentedControl({"AES-256 (AE)", "ZipCrypto"}, 0);
  format.set_enabled(false);
  format.set_font_size(12.0F);
  format.set_corner_radius(8.0F);
  format.set_modifier(au::Modifier{}.expand().height(30.0F));

  auto password = au::TextInput(au::TextInputProps()
                                    .set_value(wizard.password)
                                    .set_obscure_text(true)
                                    .set_font_size(13.0F)
                                    .set_corner_radius(8.0F));
  password.set_modifier(au::Modifier{}.expand().height(32.0F));
  auto confirm = au::TextInput(au::TextInputProps()
                                   .set_value(wizard.confirm)
                                   .set_obscure_text(true)
                                   .set_font_size(13.0F)
                                   .set_corner_radius(8.0F));
  confirm.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto password_field = au::FormField(
      au::Node{std::move(password)},
      [&wizard] { return wizard.password.get(); },
      [&wizard](const std::string &value) -> std::string {
        if (wizard.password.get().empty() && wizard.confirm.get().empty()) {
          return {};
        }
        return value.empty() ? "password is required" : std::string{};
      });
  auto confirm_field = au::FormField(
      au::Node{std::move(confirm)}, [&wizard] { return wizard.confirm.get(); },
      [&wizard](const std::string &value) -> std::string {
        if (wizard.password.get().empty() && wizard.confirm.get().empty()) {
          return {};
        }
        if (value.empty()) {
          return "confirm the password";
        }
        return value == wizard.password.get() ? std::string{}
                                              : "passwords do not match";
      });
  auto form = std::make_shared<au::Form>(std::vector<au::Node>{
      wizard_row("Password", au::Node{std::move(password_field)}),
      wizard_row("Confirm", au::Node{std::move(confirm_field)})});
  form->set_gap(12.0F);
  wizard.password_form = form.get();

  auto note = wizard_hint(wizard.error);
  auto zip_note = au::Text(au::TextProps().set_font_size(11.0F).set_content(
      std::string{"ZipCrypto has no writer path by design; "
                  "AES-256 is the only create option. "
                  "Leave the password blank to skip encryption."}));

  auto column =
      au::Column({wizard_row("Format", au::Node{std::move(format)}),
                  au::Node{std::move(form)}, au::Node{std::move(zip_note)},
                  au::Node{std::move(note)}});
  column.set_gap(10.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_modifier(au::Modifier{}.width(720.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 12.0F, .right = 22.0F, .bottom = 12.0F}));
  return au::Node{std::move(column)};
}

/// @brief 构建向导第 4 步：分卷、完成后动作与注释。
[[nodiscard]] auto build_wizard_page_finish(WizardState &wizard,
                                            AppState &state) -> au::Node {
  auto volume = au::SegmentedControl({"None", "700MB", "4.4GB", "Custom"},
                                     wizard.volume.get());
  volume.set_font_size(12.0F);
  volume.set_corner_radius(8.0F);
  volume.set_on_change([&wizard](int index) { wizard.volume.set(index); });
  volume.set_modifier(au::Modifier{}.expand().height(30.0F));

  auto custom = au::TextInput(au::TextInputProps()
                                  .set_value(wizard.volume_custom)
                                  .set_font_size(13.0F)
                                  .set_placeholder(std::string{"e.g. 250m"})
                                  .set_corner_radius(8.0F));
  custom.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto action = au::SegmentedControl({"None", "Sleep", "Shutdown", "Exit"},
                                     wizard.post_action.get());
  action.set_font_size(12.0F);
  action.set_corner_radius(8.0F);
  action.set_on_change([&wizard](int index) { wizard.post_action.set(index); });
  action.set_modifier(au::Modifier{}.expand().height(30.0F));

  auto comment =
      au::TextInput(au::TextInputProps()
                        .set_value(wizard.comment)
                        .set_font_size(13.0F)
                        .set_placeholder(std::string{"Optional note"})
                        .set_corner_radius(8.0F));
  comment.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto summary = au::Text(au::TextProps().set_font_size(11.0F).set_content(
      au::computed([count = wizard.input_count] {
        return au::LocalizedString{std::to_string(count.get()) +
                                   " input(s); size estimate is P1"};
      })));

  auto column =
      au::Column({wizard_row("Volume", au::Node{std::move(volume)}),
                  wizard_row("Custom size", au::Node{std::move(custom)}),
                  wizard_row("When done", au::Node{std::move(action)}),
                  wizard_row("Comment", au::Node{std::move(comment)}),
                  au::Node{std::move(summary)}, wizard_hint(wizard.error)});
  column.set_gap(12.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_modifier(au::Modifier{}.width(720.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 12.0F, .right = 22.0F, .bottom = 12.0F}));
  return au::Node{std::move(column)};
}

/// @brief 向导内错误按钮的关闭动作。
void close_wizard(WizardState &wizard) {
  clear_wizard_secret(wizard);
  wizard.error.set(std::string{});
  wizard.step.set(0);
  auto *dialog = wizard.dialog;
  auto *root = wizard.scene_root;
  // aurora-issue: AI-008 —— Dialog
  // 开合会改焦点作用域，不能在按钮回调栈里同步做。
  au::detail::post_to_main([dialog, root] {
    if (dialog != nullptr) {
      dialog->close();
    }
    if (root != nullptr) {
      root->invalidate_subtree_caches();
      root->mark_needs_layout();
    }
  });
}

/// @brief 前进/完成；末步验证后编译 JobSpec 并提交。
void wizard_next(AppState &state);

/// @brief 构建整个压缩向导覆盖层。
[[nodiscard]] auto build_wizard(AppState &state) -> au::Node {
  auto &wizard = state.wizard;
  if (!wizard.initialized) {
    try {
      const std::filesystem::path root = std::filesystem::current_path();
      const std::filesystem::path docs = root / "docs";
      wizard.archive.set((root / "wizard-demo.zip").string());
      if (std::filesystem::exists(docs)) {
        wizard.inputs.push_back(docs.string());
        wizard.input_count.set(1);
      }
    } catch (const std::filesystem::filesystem_error &) {
    }
    wizard.initialized = true;
  }

  auto title = au::Text(au::TextProps()
                            .set_content(std::string{"Add to archive"})
                            .set_font_size(16.0F));
  auto close_button = au::Button(std::string{"X"});
  close_button.set_on_click([&wizard] { close_wizard(wizard); });
  close_button.set_modifier(au::Modifier{}.width(28.0F));
  auto title_row = au::Row({au::Node{std::move(title)}, au::Node{au::Spacer()},
                            au::Node{std::move(close_button)}});
  title_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  title_row.set_modifier(au::Modifier{}.height(48.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 14.0F, .bottom = 0.0F}));

  auto rail = std::make_shared<WizardStepRail>(wizard.step);
  rail->set_modifier(au::Modifier{}.expand());

  auto page0 = build_wizard_page_target(wizard, state);
  auto page1 = build_wizard_page_level(wizard, state);
  auto page2 = build_wizard_page_encrypt(wizard, state);
  auto page3 = build_wizard_page_finish(wizard, state);
  page0.widget().set_show_source(
      au::computed([step = wizard.step] { return step.get() == 0; }));
  page1.widget().set_show_source(
      au::computed([step = wizard.step] { return step.get() == 1; }));
  page2.widget().set_show_source(
      au::computed([step = wizard.step] { return step.get() == 2; }));
  page3.widget().set_show_source(
      au::computed([step = wizard.step] { return step.get() == 3; }));

  auto pages =
      au::Stack({au::Node{std::move(page0)}, au::Node{std::move(page1)},
                 au::Node{std::move(page2)}, au::Node{std::move(page3)}});
  pages.set_modifier(au::Modifier{}.width(720.0F).height(330.0F));

  auto mirror_text = au::Text(
      au::TextProps().set_font_size(11.0F).set_content(au::computed([&wizard] {
        return au::LocalizedString{"$ " + wizard_mirror(wizard)};
      })));
  auto mirror = au::Row({au::Node{std::move(mirror_text)}});
  mirror.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 22.0F, .bottom = 8.0F}));

  auto back = au::Button(std::string{"Back"});
  back.set_on_click([&wizard] {
    if (wizard.step.get() > 0) {
      wizard.error.set(std::string{});
      wizard.step.set(wizard.step.get() - 1);
    }
  });
  auto cancel = au::Button(std::string{"Cancel"});
  cancel.set_on_click([&wizard] { close_wizard(wizard); });
  auto next = au::Button(au::ButtonProps().set_label(
      au::computed([step = wizard.step]() -> au::LocalizedString {
        return step.get() == 3 ? "Start" : "Next";
      })));
  next.set_on_click([&state] { wizard_next(state); });

  auto footer =
      au::Row({au::Node{std::move(back)}, au::Node{au::Spacer()},
               au::Node{std::move(cancel)}, au::Node{std::move(next)}});
  footer.set_gap(8.0F);
  footer.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  footer.set_modifier(au::Modifier{}.height(52.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 22.0F, .bottom = 14.0F}));

  auto error =
      au::Text(au::TextProps().set_font_size(11.0F).set_content(au::computed(
          [&wizard] { return au::LocalizedString{wizard.error.get()}; })));
  auto error_row = au::Row({au::Node{std::move(error)}});
  error_row.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 22.0F, .bottom = 4.0F}));

  auto card = ThemedPanel(
      au::Node{au::Column(
          {au::Node{std::move(title_row)}, au::Node{std::move(rail)},
           au::Node{std::move(pages)}, au::Node{std::move(error_row)},
           au::Node{std::move(mirror)}, au::Node{std::move(footer)}})},
      ThemedPanel::Role::Surface, 14.0F);
  card.set_modifier(au::Modifier{}.width(720.0F));
  return au::Node{std::move(card)};
}

/// @brief 校验当前步；全部通过后到达末步或提交。
void wizard_next(AppState &state) {
  auto &wizard = state.wizard;
  wizard.error.set(std::string{});
  auto values = current_wizard_values(wizard);

  if (wizard.step.get() == 0) {
    const bool form_ok =
        wizard.archive_form == nullptr || wizard.archive_form->validate_all();
    if (!form_ok) {
      wizard.error.set(std::string{"check the output file"});
      return;
    }
    if (values.inputs.empty()) {
      wizard.error.set(std::string{"select at least one input"});
      return;
    }
    wizard.step.set(1);
    return;
  }
  if (wizard.step.get() == 1) {
    auto errors = validate_wizard(values);
    if (!errors.dict.empty() || !errors.threads.empty() ||
        !errors.level.empty()) {
      wizard.error.set(errors.first());
      return;
    }
    wizard.step.set(2);
    return;
  }
  if (wizard.step.get() == 2) {
    const bool form_ok =
        wizard.password_form == nullptr || wizard.password_form->validate_all();
    auto errors = validate_wizard(values);
    if (!form_ok || !errors.password.empty()) {
      wizard.error.set(errors.password.empty() ? "check the password fields"
                                               : errors.password);
      return;
    }
    wizard.step.set(3);
    return;
  }

  auto errors = validate_wizard(values);
  if (!errors.ok()) {
    wizard.error.set(errors.first());
    return;
  }
  auto job = build_wizard_job(values);
  if (values.encrypt && !values.password.empty()) {
    job.password = std::make_shared<az::SecureBuffer>(values.password);
  }
  submit(job, state);
  clear_wizard_secret(wizard);
  close_wizard(wizard);
}

/// @brief 打开压缩向导（工具栏 Add / 拖入入口共用）。
void open_compress_wizard(AppState &state) {
  if (state.wizard.dialog == nullptr) {
    return;
  }
  state.wizard.step.set(0);
  state.wizard.error.set(std::string{});
  auto *dialog = state.wizard.dialog;
  auto *root = state.wizard.scene_root;
  // aurora-issue: AI-008 —— show()
  // 会推焦点作用域，必须等当前点击派发结束再执行。
  au::detail::post_to_main([dialog, root] {
    dialog->show();
    if (root != nullptr) {
      root->invalidate_subtree_caches();
      root->mark_needs_layout();
    }
  });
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
  add_button.set_on_click([&state] { open_compress_wizard(state); });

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
  // 增量搜索：每次编辑只把词写入状态，真正的过滤在后台线程算，回主线程换表。
  search.set_on_changed([&state](const std::string &text) {
    state.query.set(text);
    refresh_entries_async(state);
  });

  auto bar = au::ToolBar(
      {au::Node{std::move(open_button)}, au::Node{std::move(add_button)},
       au::Node{std::move(extract_button)}, au::Node{std::move(test_button)},
       au::Node{std::move(view_button)}, au::Node{std::move(delete_button)},
       au::Node{std::move(search)}});
  bar.set_bar_height(48.0F);
  bar.set_gap(8.0F);
  bar.set_padding(au::EdgeInsets{
      .left = 12.0F, .top = 0.0F, .right = 12.0F, .bottom = 0.0F});
  return au::Node{std::move(bar)};
}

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

/// @brief 字节数的人类可读形式。
[[nodiscard]] auto format_bytes(std::uint64_t size) -> std::string {
  constexpr double kKb = 1024.0;
  constexpr double kMb = kKb * 1024.0;
  const double bytes = static_cast<double>(size);
  char text[32];
  if (bytes >= kMb) {
    std::snprintf(text, sizeof(text), "%.1f MB", bytes / kMb);
  } else if (bytes >= kKb) {
    std::snprintf(text, sizeof(text), "%.1f KB", bytes / kKb);
  } else {
    std::snprintf(text, sizeof(text), "%.0f B", bytes);
  }
  return text;
}

/// @brief 原始大小（目录显示 "--"）。
[[nodiscard]] auto format_size(const EntryInfo &entry) -> std::string {
  return entry.directory ? "--" : format_bytes(entry.size);
}

/// @brief 压缩后大小（目录显示 "--"）。
[[nodiscard]] auto format_packed(const EntryInfo &entry) -> std::string {
  return entry.directory ? "--" : format_bytes(entry.packed);
}

/// @brief 修改时间显示为 `MM-DD HH:MM`（本地时区）。
[[nodiscard]] auto format_modified(std::int64_t epoch_seconds) -> std::string {
  std::tm local = {};
#ifdef _WIN32
  if (localtime_s(&local, &epoch_seconds) != 0) {
    return "--";
  }
#else
  std::tm *converted = std::localtime(&epoch_seconds);
  if (converted == nullptr) {
    return "--";
  }
  local = *converted;
#endif
  char text[32];
  if (std::strftime(text, sizeof(text), "%m-%d %H:%M", &local) == 0) {
    return "--";
  }
  return text;
}

/// @brief 条目行的五列文本。
[[nodiscard]] auto entry_cells(const EntryInfo &entry)
    -> std::vector<std::string> {
  const std::string display_name =
      entry.directory ? entry.name + "/" : entry.name;
  return {display_name, format_size(entry), format_packed(entry),
          format_modified(entry.modified), entry.directory ? "D" : "A"};
}

/// @brief 把一份下标排列装进虚拟列表（只换 builder，不复制条目）。
void apply_entry_order(AppState &state, std::vector<std::uint32_t> order) {
  auto source = state.entries;
  const int count = static_cast<int>(order.size());
  state.visible_entries.set(count);
  if (!state.entry_list) {
    return;
  }
  state.entry_list->set_count(0); // 先清空存活行，避免新排列复用旧文本
  state.entry_list->set_count(count);
  state.entry_list->set_item_builder(
      [source, order = std::move(order)](int index) -> au::Node {
        if (!source || index < 0 ||
            static_cast<std::size_t>(index) >= order.size() ||
            order[static_cast<std::size_t>(index)] >= source->size()) {
          return entry_row({"", "", "", "", ""});
        }
        return entry_row(entry_cells((*source)[static_cast<std::size_t>(
            order[static_cast<std::size_t>(index)])]));
      });
  state.entry_list->invalidate_items();
  // aurora-issue: AI-007 —— LazyList 自身是重排边界，外部数据回调只标脏它时
  // 祖先布局缓存不失效；这里清整树缓存并从根标脏，保证下一帧真正重排列表。
  if (state.scene_root != nullptr) {
    state.scene_root->invalidate_subtree_caches();
    state.scene_root->mark_needs_layout();
  }
}

/// @brief 当前查询参数（主线程读状态后交给后台）。
[[nodiscard]] auto current_query(AppState &state) -> EntryQuery {
  EntryQuery query;
  query.needle = state.query.get();
  query.column = state.sort_column.get();
  query.ascending = state.sort_ascending.get();
  return query;
}

void refresh_entries_async(AppState &state) {
  if (!state.entries) {
    return;
  }
  const std::uint64_t generation = ++state.query_generation;
  auto source = state.entries;
  auto task = au::async([source, query = current_query(state)]() {
    return build_entry_order(*source, query);
  });
  task.then([&state,
             generation](const au::Result<std::vector<std::uint32_t>> &result) {
    if (generation != state.query_generation) {
      return; // 迟到的旧查询结果直接丢弃
    }
    if (!result) {
      state.status.set(std::string{"entry search failed"});
      return;
    }
    apply_entry_order(state, result.value());
  });
}

void toggle_entry_sort(AppState &state, EntryColumn column) {
  if (state.sort_column.get() == column) {
    state.sort_ascending.set(!state.sort_ascending.get());
  } else {
    state.sort_column.set(column);
    state.sort_ascending.set(true);
  }
  refresh_entries_async(state);
}

/// @brief 表头单元：可点击切排序，当前列显示方向。
[[nodiscard]] auto header_cell(AppState &state, const char *label,
                               EntryColumn column, float width, bool expand)
    -> au::Node {
  au::Text cell;
  const std::string base{label};
  cell.set_content(au::computed([base, column, sort_column = state.sort_column,
                                 ascending = state.sort_ascending] {
    std::string text = base;
    if (sort_column.get() == column) {
      text += ascending.get() ? " ^" : " v";
    }
    return au::LocalizedString{std::move(text)};
  }));
  cell.set_font_size(12.0F);
  auto modifier =
      expand ? au::Modifier{}.expand() : au::Modifier{}.width(width);
  modifier = modifier.clickable(
      [&state, column] { toggle_entry_sort(state, column); });
  cell.set_modifier(std::move(modifier));
  return au::Node{std::move(cell)};
}

/// @brief 骨架阶段的示例条目（真实枚举经 azapi 在 T5.4 接入）。
///
/// 设 `AURORAZIP_GUI_STRESS=100000` 时生成同规模的合成条目，仅用于 10 万条目
/// 滚动/搜索的手工验收（上限 20 万，避免误用拖垮机器）。
[[nodiscard]] auto make_sample_entries() -> std::vector<EntryInfo> {
  const std::int64_t base_time = 1765000000; // 本地时间约 12-06 前后
  std::size_t stress_count = 0;
  if (const char *raw = std::getenv("AURORAZIP_GUI_STRESS"); raw != nullptr) {
    const unsigned long long parsed = std::strtoull(raw, nullptr, 10);
    stress_count = static_cast<std::size_t>(
        std::min<unsigned long long>(parsed, 200000ULL));
  }
  if (stress_count > 0) {
    std::vector<EntryInfo> entries;
    entries.reserve(stress_count);
    char name[64];
    for (std::size_t i = 0; i < stress_count; ++i) {
      std::snprintf(name, sizeof(name), "arch/%03zu/file%06zu.bin",
                    (i / 1000) % 100, i);
      entries.push_back(
          EntryInfo{.name = name,
                    .size = (i * 7919) % 1000003,
                    .packed = (i * 104729) % 999983,
                    .modified = base_time + static_cast<std::int64_t>(i * 37),
                    .directory = false});
    }
    return entries;
  }
  return {
      EntryInfo{.name = "docs",
                .size = 0,
                .packed = 0,
                .modified = base_time + 3000,
                .directory = true},
      EntryInfo{.name = "docs/readme.md",
                .size = 4200,
                .packed = 1840,
                .modified = base_time + 3000,
                .directory = false},
      EntryInfo{.name = "docs/report.pdf",
                .size = 1258291,
                .packed = 491520,
                .modified = base_time + 7320,
                .directory = false},
      EntryInfo{.name = "assets",
                .size = 0,
                .packed = 0,
                .modified = base_time - 3600,
                .directory = true},
      EntryInfo{.name = "assets/logo.png",
                .size = 33178,
                .packed = 32666,
                .modified = base_time - 3600,
                .directory = false},
  };
}

/// @brief 构建条目区：可排序表头 + LazyList 虚拟列表（03-gui.md §3）。
/// @param state Root state（搜索/排序结果写回列表与计数）。
/// @return 条目区节点。
[[nodiscard]] auto build_entry_view(AppState &state) -> au::Node {
  if (!state.entries) {
    auto holder =
        std::make_shared<std::vector<EntryInfo>>(make_sample_entries());
    state.entries = holder;
  }

  auto list = std::make_shared<au::LazyList>(
      0, [](int) -> au::Node { return entry_row({"", "", "", "", ""}); },
      32.0F);
  // 不把 LazyList 自己设为 expand：让它保持非重排边界，脏标记才能上溯到外层
  // 承载盒；外层 expand 盒负责吃满剩余高度并重排列表（aurora-issue: AI-007）。
  state.entry_list = list;
  // 首屏同步算一次：此时主循环尚未在岗，不能用 au::async。
  apply_entry_order(state,
                    build_entry_order(*state.entries, current_query(state)));

  auto blank = au::Text(au::TextProps().set_content(std::string{}));
  blank.set_modifier(au::Modifier{}.width(28.0F));
  auto header = au::Row({
      header_cell(state, "Name", EntryColumn::Name, 0.0F, true),
      header_cell(state, "Size", EntryColumn::Size, 92.0F, false),
      header_cell(state, "Packed", EntryColumn::Packed, 92.0F, false),
      header_cell(state, "Modified", EntryColumn::Modified, 104.0F, false),
      au::Node{std::move(blank)},
  });
  header.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  header.set_modifier(au::Modifier{}.height(32.0F));

  ThemedPanel list_holder(au::Node{state.entry_list},
                          ThemedPanel::Role::Surface);
  list_holder.set_modifier(au::Modifier{}.expand());

  auto column = au::Column(
      {au::Node{std::move(header)}, au::Node{std::move(list_holder)}});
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
  auto count =
      au::Text(au::TextProps()
                   .set_content(au::computed([visible = state.visible_entries] {
                     return au::LocalizedString{std::to_string(visible.get()) +
                                                " items"};
                   }))
                   .set_font_size(11.0F));
  auto version = au::Text(au::TextProps()
                              .set_content(std::string{az::build_banner()})
                              .set_font_size(11.0F));
  auto bar = au::StatusBar({status_label(state), au::Node{std::move(count)},
                            au::Node{std::move(version)}});
  bar.set_bar_height(34.0F);
  bar.set_padding(au::EdgeInsets{
      .left = 16.0F, .top = 2.0F, .right = 16.0F, .bottom = 10.0F});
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

  auto dialog = std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.wizard.dialog = dialog.get();
  dialog->set_content(build_wizard(state));

  // Dialog 必须挂在 OverlayHost 的浮层槽位，不能与基础内容并列塞进 Stack：
  // 后者的命中/焦点链不认遮罩语义（utest_dialog 的端到端形态即
  // Host(base)+overlay）。
  auto host = std::make_shared<au::OverlayHost>(au::Node{std::move(root)});
  (void)host->add_overlay(au::Node{dialog});
  host->set_modifier(au::Modifier{}.expand());
  state.wizard.scene_root = host.get();
  if (std::getenv("AURORAZIP_GUI_WIZARD_OPEN") != nullptr) {
    // 手工验收入口：AURORAZIP_GUI_WIZARD_OPEN=1 直接打开向导，
    // AURORAZIP_GUI_WIZARD_STEP=0..3 定到指定步（默认 0）。正常启动不受影响。
    if (const char *raw = std::getenv("AURORAZIP_GUI_WIZARD_STEP");
        raw != nullptr) {
      const int step = std::atoi(raw);
      state.wizard.step.set(std::clamp(step, 0, 3));
    }
    auto *dialog_ptr = state.wizard.dialog;
    auto *root_ptr = host.get();
    dialog_ptr->show();
    root_ptr->invalidate_subtree_caches();
    root_ptr->mark_needs_layout();
    (void)dialog_ptr;
    (void)root_ptr;
  }
  return au::Node{host};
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

  auto themed = au::ThemeProvider{theme, azgui::build_root(state)};
  au::Node root{std::move(themed)};
  state.scene_root = &root.widget();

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
