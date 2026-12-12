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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <powrprof.h>
// shellapi.h 与 aurora
// 的消费端预编译头宏组合会冲突；这里只补声明所需的单个入口。
extern "C" __declspec(dllimport) wchar_t **__stdcall
CommandLineToArgvW(const wchar_t *lp_cmd_line, int *num_args);
#endif

#include "aurora/app/file_association.h"
#include "aurora/app/file_dialog.h"
#include "aurora/app/scheduler.h"
#include "aurora/aurora.h"
#include "aurora/preferences/preferences.h"
#include "aurora/state/async.h"

#include "az/az_api.h"
#include "az/crypto/password.h"
#include "az/diagnostics/diagnostics.h"
#include "az/error.h"
#include "az/format/format.h"
#include "az/io/path.h"
#include "az/jobspec.h"
#include "az/pa/platform.h"
#include "az/pa/vault.h"
#include "az/security/risky.h"
#include "az/security/strength.h"
#include "az/tools/scan.h"
#include "az/version.h"
#include "gui/archive_io.h"
#include "gui/entry_index.h"
#include "gui/i18n.h"
#include "gui/icons.h"
#include "gui/journal.h"
#include "gui/preview_model.h"
#include "gui/settings_model.h"
#include "gui/task_model.h"
#include "gui/theme_model.h"
#include "gui/wizard_model.h"
#include "messages_en.hpp" // 生成件（勿手改）：`az::msg::ui::*` 强类型词条构造函数

namespace azgui {

namespace fs = std::filesystem;

/// @brief 本应用的单实例键（与 shell 关联、协议处理器共用）。
constexpr const char *kInstanceKey = "aurorazip.gui";

/// @brief 进程级界面区域：启动读设置、运行期切档时更新。
au::Locale g_ui_locale{};

/// @brief 区域世代：`computed` 里的 `tr_text` 缓存靠它失效。
au::State<int> g_locale_revision{0};

/// @brief 当前界面区域。
/// @return 启动期钉下的区域设置。
[[nodiscard]] auto ui_locale() -> const au::Locale & { return g_ui_locale; }

/// @brief 把词条就地解析成上屏字符串（供只收 `std::string` 的属性使用）。
/// @param ls 词条。
/// @return 当前区域下的文本；无译文时回落调用点英文。
[[nodiscard]] auto tr_text(const au::LocalizedString &ls) -> std::string {
  return ls.resolve(&au::default_catalog(), ui_locale());
}

/// @brief 在 `au::computed` 里把带实参的词条先解析成文本再返回。
///
/// aurora-issue: AI-020 —— `LocalizedString::operator==` 只比 `text` 与 `id`、忽略
/// `args`，于是 `computed` 的缓存判定认为「没变」，页脚/状态栏这类计数文案会停在
/// 首帧的值。绕行：在 computed 内解析成纯文本，让相等性重新成立。
/// @param ls 词条。
/// @return 已解析的纯文本词条。
[[nodiscard]] auto tr_now(const au::LocalizedString &ls) -> au::LocalizedString {
  return au::LocalizedString{tr_text(ls)};
}

/// @brief 语义扩展色：`success` / `warning` 不在 `ColorRoles` 里（06-visual 记为外部令牌）。
/// @param ctx 构建上下文（读明暗归属）。
/// @param warning 取 warning 档；false 取 success 档。
/// @return 当前明暗档下的扩展色。
[[nodiscard]] auto semantic_color(const au::BuildContext &ctx, bool warning)
    -> au::Color {
  const bool dark = au::inherit_theme(ctx).scheme == au::ColorScheme::Dark;
  if (warning) {
    return dark ? au::Color{251, 191, 36} : au::Color{217, 119, 6};
  }
  return dark ? au::Color{74, 222, 128} : au::Color{22, 163, 74};
}

/// @brief 图标结点（语义名已注册；未设色时跟随主题 `on_surface_variant`）。
///
/// aurora-issue: AI-015 —— 链式 setter 返回左值引用，`au::Node{au::Icon(...).set_size(n)}`
/// 会命中已删除的拷贝构造（C2280），故一律「具名局部变量 → 设属性 → std::move 入 Node」。
/// @param name 语义名。
/// @param size 盒边长（dp）。
/// @return 图标节点。
[[nodiscard]] auto icon_node(std::string name, float size) -> au::Node {
  au::Icon glyph(std::move(name));
  glyph.set_size(size);
  // Icon 只表态固有尺寸；父级给紧约束（如 Column 拉伸）时会被撑开，故补固定盒。
  glyph.set_modifier(au::Modifier{}.width(size).height(size));
  return au::Node{std::move(glyph)};
}

/// @brief 图标结点（显式着色）。
/// @param name 语义名。
/// @param size 盒边长（dp）。
/// @param color 着色。
/// @return 图标节点。
[[nodiscard]] auto icon_node(std::string name, float size, au::Color color)
    -> au::Node {
  au::Icon glyph(std::move(name));
  glyph.set_size(size);
  glyph.set_color(std::optional<au::Color>{color});
  glyph.set_modifier(au::Modifier{}.width(size).height(size));
  return au::Node{std::move(glyph)};
}

/// @brief 弹性留白（Row 里把后续子项推到右端）。
/// @return 吃满剩余宽度的空节点。
[[nodiscard]] auto flexible_gap() -> au::Node {
  au::Row gap({});
  gap.set_modifier(au::Modifier{}.expand());
  return au::Node{std::move(gap)};
}

/// @brief 两端布局的栏（工具栏 / 状态栏同款）：等距横排 + 表面底 + 固定栏高。
///
/// aurora-issue: AI-014 —— aurora 的 `ToolBar` / `StatusBar` 子项一律无界宽测量、不支持
/// 弹性空白，右端分组会被推出可视区；这两栏因此改用 `Row`（flex 生效）自绘，观感按 03-gui.md §2。
/// @param kids 子节点（可含 `flexible_gap()`）。
/// @param height 栏高（dp）。
/// @param horizontal 左右内边距（dp）。
/// @param gap 项间距（dp）。
/// @return 栏节点。
[[nodiscard]] auto bar_node(std::vector<au::Node> kids, float height,
                            float horizontal, float gap) -> au::Node {
  au::Row row(std::move(kids));
  row.set_gap(gap);
  row.set_main_axis_size(au::MainAxisSize::Max);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.height(height).padding(au::EdgeInsets{
      .left = horizontal, .top = 0.0F, .right = horizontal, .bottom = 0.0F}));
  return au::Node{std::move(row)};
}

/// @brief 单行文本结点。
/// @param text 文案（词条，按当前区域解析）。
/// @param size 字号（pt）。
/// @return 文本节点。
[[nodiscard]] auto label_node(au::LocalizedString text, float size) -> au::Node {
  return au::Node{
      au::Text(au::TextProps().set_content(std::move(text)).set_font_size(size))};
}

/// @brief 可点击表面：无底、悬停/按下叠色，内容由调用方给定（表头单元格、侧栏项）。
///
/// 动作按钮一律走框架 `au::Button`（原生 `variant` 档位 + 前导/尾随图标槽，见 `action_button` /
/// `icon_button`）；这里只承载「不是按钮内容模型」的两处：表头要按列对齐、侧栏项要 ListItem
/// 角色与选中底，都不是单一 label 能表达的。
/// 悬停与按下的叠色都走主题 `roles.hover` / `roles.pressed`，明暗切换随 ctx 解析，不需要重建树。
/// @note Thread: main-thread only
class ClickSurface : public au::Container {
 public:
  /// @brief 构造。
  /// @param child 唯一子节点（通常是带内边距的 Row）。
  /// @param height 控件高（dp）。
  /// @param radius 圆角（dp）。
  ClickSurface(au::Node child, float height = 32.0F, float radius = 8.0F)
      : radius_(radius), height_(height) {
    children_.push_back(std::move(child));
    set_modifier(au::Modifier{}.height(height));
  }

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "ClickSurface";
  }

  /// @brief 读屏角色：整枚按钮按 Button 暴露（默认推断会落到 Generic）。
  /// @return `AccessibilityRole::Button`。
  [[nodiscard]] auto accessibility_role() const -> au::AccessibilityRole override {
    return au::AccessibilityRole::Button;
  }

  /// @brief 读屏名：随界面区域即时解析，切换语言后语义树下一次投影即换名。
  /// @return 当前区域的按钮文案；未声明时回落基类显式名。
  [[nodiscard]] auto accessibility_label() const -> std::string override {
    if (a11y_label_.has_value()) {
      return tr_text(*a11y_label_);
    }
    return au::Container::accessibility_label();
  }

  /// @brief 声明按钮的读屏名（词条形态，避免切档后停在旧语言）。
  /// @param label 文案词条。
  auto set_a11y_label(au::LocalizedString label) -> void {
    a11y_label_ = std::move(label);
  }

  /// @brief Enter/Space 交给本控件：按钮的键盘激活语义由此实现。
  /// @return 恒为 true。
  [[nodiscard]] auto wants_activation_keys() const -> bool override { return true; }

  /// @brief 键盘激活：Enter/Space 触发与指针点击同一个回调。
  /// @param e 键盘事件。
  auto on_key_event(au::KeyEvent &e) -> void override {
    if (e.action == au::KeyAction::Down &&
        (e.key == static_cast<int>(au::KeyCode::Enter) ||
         e.key == static_cast<int>(au::KeyCode::Space))) {
      invoke_click();
      e.is_handled = true;
      return;
    }
    au::Container::on_key_event(e);
  }

  /// @brief 点击回调：装 Clickable 修饰，命中链按「自身可点击」收口到本控件。
  /// @param fn 回调（空即撤销）。
  auto set_on_click(std::function<void()> fn) -> void {
    click_ = std::make_shared<std::function<void()>>(std::move(fn));
    // 指针回调按值持有 shared_ptr：控件 move 进 Node 后 `this` 会变，裸捕获必悬垂。
    auto click = click_;
    // 基于现有 modifier 追加：调用方先设的宽/expand/focusable 不能被覆盖。
    auto next = this->modifier().height(height_of_modifier());
    next = next.clickable([click] {
      if (click && *click) {
        (*click)();
      }
    });
    set_modifier(std::move(next));
  }

  /// @brief 触发点击回调（指针命中与 Enter/Space 共用一条路径）。
  auto invoke_click() -> void {
    if (click_ && *click_) {
      (*click_)();
    }
  }

  /// @brief 悬停/按下要重绘（基类只记录状态位）。
  auto on_hover_change(bool entered) -> void override {
    au::Container::on_hover_change(entered);
    mark_needs_paint();
  }

  /// @brief 指针：交基类处理 Clickable，同时维护按下态用于绘制。
  auto on_pointer_event(au::MouseEvent &e) -> void override {
    au::Container::on_pointer_event(e);
    if (e.action == au::MouseAction::Press) {
      held_ = true;
      mark_needs_paint();
    } else if (e.action == au::MouseAction::Release && held_) {
      held_ = false;
      mark_needs_paint();
    }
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
    if (held_) {
      p.fill_rounded_rect(bounds, radius_, roles.pressed);
    } else if (hovered()) {
      p.fill_rounded_rect(bounds, radius_, roles.hover);
    }
    au::Container::on_paint(p, bounds, ctx);
  }

 private:
  [[nodiscard]] auto height_of_modifier() const -> float {
    return height_ > 0.0F ? height_ : 32.0F;
  }

  float radius_;
  float height_ = 32.0F;
  bool held_ = false;
  std::shared_ptr<std::function<void()>> click_;
  std::optional<au::LocalizedString> a11y_label_;
};

/// @brief 侧栏导航项：无底可点表面，选中时铺 `primary_container`，悬停铺 `roles.hover`。
class NavItem : public ClickSurface {
 public:
  /// @brief 构造（30dp 高、圆角 8）。
  /// @param child 唯一子节点。
  explicit NavItem(au::Node child) : ClickSurface(std::move(child), 30.0F, 8.0F) {}

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "NavItem";
  }

  /// @brief 选中态：铺主色容器底并重绘（文字色在构建期已定，切换由点击路径负责）。
  /// @param selected 选中为 true。
  auto set_selected(bool selected) -> void {
    selected_ = selected;
    mark_needs_paint();
  }

  /// @brief 当前是否选中。
  /// @return 选中位。
  [[nodiscard]] auto selected() const -> bool { return selected_; }

  /// @brief 读屏角色：导航项按列表项暴露。
  /// @return `AccessibilityRole::ListItem`。
  [[nodiscard]] auto accessibility_role() const -> au::AccessibilityRole override {
    return au::AccessibilityRole::ListItem;
  }

  /// @brief 读屏状态：把选中位映射为 `selected`。
  /// @return 含选中位的状态集。
  [[nodiscard]] auto accessibility_state() const -> au::AccessibilityState override {
    auto state = au::Container::accessibility_state();
    state.selected = selected_;
    return state;
  }

 protected:
  auto on_paint(au::Painter &p, const au::Rect &bounds,
                const au::BuildContext &ctx) -> void override {
    if (selected_) {
      const auto &roles = au::inherit_theme(ctx).roles;
      p.fill_rounded_rect(bounds, 8.0F, roles.primary_container);
      au::Container::on_paint(p, bounds, ctx);
      return;
    }
    ClickSurface::on_paint(p, bounds, ctx);
  }

 private:
  bool selected_ = false;
};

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
  au::State<au::LocalizedString> error{au::LocalizedString{}}; ///< 校验失败的词条
  au::State<int> input_count{0};
  au::State<int> input_revision{0}; ///< 选中集合变化的响应式世代

  std::vector<std::string> inputs;  ///< 主线程持有的输入路径集合
  au::Dialog *dialog = nullptr;     ///< 非拥有；覆盖层根
  au::Form *archive_form = nullptr;
  au::Form *password_form = nullptr;
  bool initialized = false;
};

/// @brief One reverse prompt copied off the engine thread (T5.6).
struct PromptNotice {
  std::uint64_t task_id = 0;
  std::uint64_t prompt = 0;
  az_event_kind kind = AZ_EVENT_NEEDS_PASSWORD;
  int32_t code = 0;
  std::string item;
  std::string message;
  std::string target;
  std::uint64_t entry_mtime = 0;
  std::uint64_t existing_mtime = 0;
};

/// @brief Event-side accumulation for one task (worker threads only).
///
/// The C callback runs on an engine thread, so it never touches aurora State or
/// widgets. It records the newest progress and the last message; the main-thread
/// poller turns those into a snapshot (invariant I-3).
struct TaskEventSink {
  std::atomic<double> done{0.0};
  std::atomic<double> total{-1.0};
  std::atomic<bool> saw_progress{false};
  std::atomic<std::uint64_t> completed{0};
  std::mutex message_mutex;
  std::string message;
  std::vector<PromptNotice> prompts;  ///< guarded by message_mutex
  azgui::FailureAggregator failures;  ///< guarded by message_mutex

  void observe(const az_event_info &event) {
    if (event.struct_size != sizeof(az_event_info)) {
      return;
    }
    if (event.kind == AZ_EVENT_PROGRESS || event.kind == AZ_EVENT_ITEM_DONE) {
      done.store(event.done, std::memory_order_relaxed);
      total.store(event.total, std::memory_order_relaxed);
      saw_progress.store(true, std::memory_order_relaxed);
    }
    if (event.kind == AZ_EVENT_ITEM_DONE) {
      completed.fetch_add(1, std::memory_order_relaxed);
    }
    if (event.kind == AZ_EVENT_ERROR || event.kind == AZ_EVENT_WARNING) {
      std::lock_guard<std::mutex> lock(message_mutex);
      if (event.message != nullptr) {
        message = event.message;
      }
      const std::string entry = event.item != nullptr ? event.item : "";
      const std::string text = event.message != nullptr ? event.message : "";
      if (event.kind == AZ_EVENT_WARNING) {
        failures.add_warning(entry, event.code, text);
      } else {
        failures.add_error(entry, event.code, text);
      }
    }
    if (event.kind == AZ_EVENT_NEEDS_PASSWORD ||
        event.kind == AZ_EVENT_NEEDS_OVERWRITE ||
        event.kind == AZ_EVENT_NEEDS_CODEPAGE) {
      PromptNotice notice;
      notice.task_id = event.task_id;
      notice.prompt = event.prompt;
      notice.kind = static_cast<az_event_kind>(event.kind);
      notice.code = event.code;
      notice.item = event.item != nullptr ? event.item : "";
      notice.message = event.message != nullptr ? event.message : "";
      notice.target = event.target != nullptr ? event.target : "";
      notice.entry_mtime = event.entry_mtime;
      notice.existing_mtime = event.existing_mtime;
      std::lock_guard<std::mutex> lock(message_mutex);
      prompts.push_back(std::move(notice));
    }
  }

  [[nodiscard]] auto last_message() -> std::string {
    std::lock_guard<std::mutex> lock(message_mutex);
    return message;
  }

  /// @brief Move every queued prompt to the main thread (called by the poller).
  void take_prompts(std::vector<PromptNotice> &out) {
    std::lock_guard<std::mutex> lock(message_mutex);
    out.insert(out.end(), std::make_move_iterator(prompts.begin()),
               std::make_move_iterator(prompts.end()));
    prompts.clear();
  }

  /// @brief Snapshot the failure log once the task reached a terminal state.
  /// @param out Destination aggregator (replaced).
  void take_failures(azgui::FailureAggregator &out) {
    std::lock_guard<std::mutex> lock(message_mutex);
    out = failures;
    out.set_succeeded(completed.load(std::memory_order_relaxed));
  }
};

/// @brief One submitted task, including the native handle while it is live.
struct TaskEntry {
  std::uint64_t id = 0;
  az_task handle = nullptr;
  std::string title;
  std::string action;
  azgui::TaskPhase phase = azgui::TaskPhase::Queued;
  std::shared_ptr<TaskEventSink> sink;
  azgui::ProgressTracker progress;
  double done = 0.0;
  double total = -1.0;
  std::string message;
  azgui::FailureAggregator failures;
  bool report_shown = false;
  bool notified = false;
  std::chrono::steady_clock::time_point started{};
  std::string journal_key;  ///< crash-recovery file stem; empty when not journalled
  std::string post_action;  ///< JobSpec post_action: none/shutdown/sleep/exit
  bool post_prompted = false; ///< confirmation shown once per finished task
};

/// @brief Reactive slots for one fixed TaskDock row.
struct TaskRowView {
  au::State<std::string> title{std::string{"No tasks"}};
  au::State<std::string> meta{std::string{"Tasks you start appear here."}};
  au::State<double> fraction{0.0};
  au::State<bool> paused{false};
  au::State<bool> visible{true};
  au::State<bool> report_visible{false};
  au::State<std::string> report_text{std::string{}};
  std::uint64_t entry_id = 0;
  au::Widget *container = nullptr;
  au::Button *pause_button = nullptr;
  au::Button *cancel_button = nullptr;
};

/// @brief Task-centre state: queue, counters and the fixed dock rows.
struct TaskCenterState {
  static constexpr std::size_t kMaxActive = 10;
  static constexpr std::size_t kMaxRows = 2;
  static constexpr std::size_t kFullRows = 10;

  std::vector<std::shared_ptr<TaskEntry>> entries;
  au::State<int> active{0};
  au::State<int> queued{0};
  au::State<int> submitted{0};
  au::State<bool> expanded{false};
  /// @brief 是否有任务可展示（无任务时整条 dock 收起，按 UI_DESIGN 常态）。
  au::State<bool> dock_visible{false};
  std::array<TaskRowView, kMaxRows> rows;
  std::array<TaskRowView, kFullRows> full_rows;
  au::Widget *dock_card = nullptr;
  /// @brief Expanded task-centre window (UI_DESIGN #s-tasks).
  au::Dialog *dialog = nullptr;
  /// @brief 任务采样定时器（主线程 scheduler，200 ms）。
  au::TimerHandle refresh_timer;
};

/// @brief Reverse-prompt dialog state (T5.6, UI_DESIGN #s-dialogs).
struct PromptState {
  std::vector<PromptNotice> backlog;  ///< prompts waiting for the one dialog
  bool active = false;
  bool closing = false;
  PromptNotice current;
  au::State<std::string> password{std::string{}};
  au::State<bool> remember{true};
  au::State<bool> store{false}; ///< 记住到 DPAPI 密码库（仅当设置开启时可见）
  bool used_vault = false;      ///< 本次弹层是否用已保存密码预填
  au::State<int> overwrite_choice{0}; ///< 0 keep newer, 1 replace, 2 skip, 3 rename
  au::State<bool> apply_to_all{true};
  au::State<std::string> error{std::string{}};
  au::Dialog *dialog = nullptr;
  au::Widget *focus_target = nullptr; ///< first control to focus when the dialog opens
  /// @brief Secret kept for this task only (session memory, wiped on close).
  std::shared_ptr<az::SecureBuffer> remembered;
  std::uint64_t remembered_task = 0;
};

/// @brief 侧栏项（先声明：`AppState` 持有它们的非拥有指针用于高亮切换）。
class NavItem;

/// @brief Error-summary panel state (T5.8, UI_DESIGN #s-errors).
struct ErrorReportState {
  au::Dialog *dialog = nullptr;
  /// @brief Snapshot shown by the panel; kept alive while the dialog is open.
  std::shared_ptr<azgui::FailureAggregator> log;
  /// @brief Title line and export header ("Extract · archive.zip").
  std::string title;
};

/// @brief Settings-center UI state (T5.9, UI_DESIGN #s-settings).
struct SettingsState {
  au::Dialog *dialog = nullptr;
  au::State<int> tab{0};
  std::vector<NavItem *> tabs; ///< non-owning, rebuilt with the dialog content

  au::State<bool> reopen_last{true};
  au::State<bool> confirm_close{true};
  au::State<int> theme{0};
  au::State<int> locale{0};
  au::State<std::string> accent{std::string{"#3B82F6"}};
  au::State<bool> reduce_motion{false};
  au::State<bool> dense_rows{false};
  au::State<int> level{5};
  au::State<int> format{0};
  au::State<bool> solid{false};
  au::State<int> threads_index{0};
  au::State<bool> utf8_names{true};
  au::State<int> extract_mode{0};
  au::State<int> conflict{0};
  au::State<bool> preserve_timestamps{true};
  au::State<bool> open_folder{false};
  au::State<int> assoc_mask{0x3F};
  au::State<int> context_mask{0x0F};
  au::State<std::string> temp_dir{std::string{}};
  au::State<int> complete{0};
  au::State<bool> telemetry{false};
  au::State<bool> risk_warn{true};
  au::State<bool> scan_before_extract{false};
  au::State<bool> remember_passwords{false};
  au::State<std::string> risk_extra{std::string{}};
  au::State<std::string> risk_allowed{std::string{}};
  bool loaded = false;
};

/// @brief Risky-entry gate shown before an extraction starts (T2.5, FR-SEC-08).
struct RiskyGateState {
  au::Dialog *dialog = nullptr;
  bool open = false;
  /// @brief Flagged entry names, already de-duplicated by the scan.
  std::vector<std::string> flagged;
  /// @brief Job waiting for the answer; `exclude_patterns` is filled in on "exclude".
  az::JobSpec pending;
  std::string archive;
};

/// @brief 详情面板预览：控件句柄留在树上，异步回填只改内容与可见标志。
struct PreviewState {
  std::shared_ptr<au::ImageView> image;
  std::shared_ptr<au::Text> text;
  au::State<bool> show_image{false};
  au::State<bool> show_text{false};
  au::State<bool> show_placeholder{true};
  std::uint64_t generation = 0;  ///< 选择代际，旧任务回填时据此丢弃
  std::string last_key;          ///< 档案 + 条目下标，避免同一条目重复解压
  std::string temp_root;         ///< 会话级预览临时目录（退出时整树删除）
};

/// @brief Application root state (codespec/specification/03 §3).
/// @brief Convert/merge tool dialog (T9.2, JobSpec v2).
struct ToolsState {
  au::Dialog *dialog = nullptr;
  au::State<int> mode{0};  ///< 0 = convert, 1 = merge
  au::State<std::string> source{std::string{}};
  au::State<std::string> output{std::string{}};
  au::State<int> format{0};  ///< WizardFormat index for convert
  au::State<std::string> volume{std::string{}};
  au::State<std::string> password{std::string{}};
  au::State<std::string> error{std::string{}};
};

struct AppState {
  /// @brief 匿名使用统计 JSONL 落盘路径（T7.4；`advanced.telemetry` 开启时才写入）。
  std::filesystem::path diag_usage_log;
  /// @brief DPAPI 密码库（FR-SEC-06；`security.remember_passwords` 打开时读写）。
  az::pa::Vault vault{az::pa::default_vault_path()};
  au::State<std::string> status{tr_text(az::msg::ui::status::no_archive())};
  au::State<std::string> archive{std::string{}};
  /// @brief 最近一次打开失败的引擎错误码与原始说明（空说明 = 无错误）。
  au::State<int> load_error_code{0};
  au::State<std::string> load_error{std::string{}};
  /// @brief 档案级事实（详情面板 FR-GUI-13）；`meta_version` 驱动属性行重算。
  azgui::ArchiveMetaSnapshot archive_meta;
  au::State<std::uint32_t> meta_version{0};
  au::State<int> submissions{0};
  /// @brief 侧栏当前节点（详情面板标题与后续路径过滤源）。
  au::State<std::string> selected_nav{std::string{"Favorites"}};
  /// @brief 搜索框（语言切档时就地更新占位文案；共享所有权保证指针不随节点移动失效）。
  std::shared_ptr<au::TextInput> search_input;
  /// @brief 详情面板预览（T5.12）。
  PreviewState preview;
  /// @brief 最近打开的档案（侧栏 Recent 段数据源；最多 6 条）。
  std::vector<std::string> recent;
  /// @brief 收藏的档案（侧栏 Favorites 段，持久化在同一 Preferences 篮子）。
  std::vector<std::string> favorites;
  /// @brief 最近/收藏列表版本：增删后自增，驱动侧栏固定槽位重算。
  au::State<std::uint32_t> recent_version{0};
  au::State<std::uint32_t> favorites_version{0};
  /// @brief 当前高亮的侧栏项下标（0 = 第一项）；点击换高亮，不重建树。
  au::State<int> nav_index{0};
  /// @brief 本次构建出的侧栏项（非拥有；每次 `build_side_nav` 重置）。
  std::vector<NavItem *> nav_items;
  /// @brief 选中集合版本号：选择/换档案时自增，驱动详情面板重算。
  au::State<int> selection_version{0};
  /// @brief 明暗档（跟随 OS；主题与显式取色的唯一来源）。
  au::State<au::ColorScheme> scheme{au::os_color_scheme()};
  /// @brief 窄视口折叠：<760dp 收侧栏，<1100dp 收详情（200% 缩放可用的底线）。
  au::State<bool> show_sidebar{true};
  au::State<bool> show_details{true};
  /// @brief 窄视口工具栏：<760dp 隐藏 Test/Delete，搜索框收窄到 160dp。
  au::State<bool> show_tool_test{true};
  /// @brief 过滤后的可见条目数（状态栏计数）。
  au::State<int> visible_entries{0};
  /// @brief 过滤后可见条目的原始字节总量（列表页脚）。
  au::State<std::uint64_t> visible_bytes{0};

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
  /// @brief 压缩向导（模态覆盖层）。
  WizardState wizard;
  /// @brief 任务中心（T5.5）。
  TaskCenterState tasks;
  /// @brief 密码 / 覆盖反向交互对话框（T5.6）。
  PromptState prompts;
  /// @brief 错误汇总面板（T5.8）。
  ErrorReportState report;
  /// @brief 设置中心（T5.9）。
  SettingsState settings_ui;
  /// @brief 转换 / 合并工具（T9.2）。
  ToolsState tools;
  /// @brief 解压前的风险条目确认层（T2.5，FR-SEC-08）。
  RiskyGateState risky;
  /// @brief 已加载的用户设置；UI 控件的持久化副本。
  AppSettings settings;
  /// @brief 设置存储（Preferences）；启动时构造一次，每次改动立即 flush。
  au::preferences::Preferences *prefs = nullptr;
  /// @brief 关窗三选一确认浮层（非拥有）。
  au::Dialog *close_dialog = nullptr;
  /// @brief 完成后动作二次确认浮层（FR-CMP-14，非拥有）。
  au::Dialog *post_dialog = nullptr;
  std::string post_action_pending;  ///< none/shutdown/sleep/exit，确认前暂存
  bool close_when_idle = false;
  std::uint32_t close_window_id = 0;
  /// @brief Application 指针；关窗三选一确认后用于 `close_window`。
  au::Application *app = nullptr;

  /// @brief 是否有后台任务在跑；关窗闸门据此决定是否询问（T5.5）。
  bool task_running = false;

  /// @brief 选中条目（`entries` 里的源下标）。拖出与状态栏计数共用这一份集合。
  std::vector<std::uint32_t> selection;
  /// @brief 最近一次交给列表的下标排列；选中变化时按它重建行，避免重新排序。
  std::vector<std::uint32_t> last_order;
  /// @brief Shift 连选的锚点（源下标）；`anchor_valid == false` 时退化为单选。
  std::uint32_t anchor = 0;
  /// @brief 锚点是否有效（打开新档案 / 清空选择时复位）。
  bool anchor_valid = false;
  /// @brief 已加载档案的口令（仅内存；拖出物化时用，关闭档案即清空）。
  std::shared_ptr<az::SecureBuffer> archive_secret;
  /// @brief 当前列表是否代表已加载的真实档案（否则为空表 / 压测合成表）。
  bool archive_loaded = false;
};

/// @brief 主题角色取色（响应明暗切换）。
/// @param state Root state（明暗档来源）。
/// @param member `ColorRoles` 的数据成员指针。
/// @return 随明暗档变化的只读颜色。
[[nodiscard]] auto role_color(AppState &state, au::Color au::ColorRoles::*member)
    -> au::ReadOnlyState<au::Color> {
  return au::computed([scheme = state.scheme, member] {
    auto roles = design_theme(scheme.get()).roles;
    return (roles.*member);
  });
}

/// @brief 次色（`on_surface_variant`）的响应式取色，供表格次列使用。
/// @param state Root state。
/// @return 随明暗档变化的只读颜色。
[[nodiscard]] auto variant_color(AppState &state) -> au::ReadOnlyState<au::Color> {
  return role_color(state, &au::ColorRoles::on_surface_variant);
}

/// @brief 警示色（锁标记等）的响应式取色；`warning` 不在 `ColorRoles` 里。
/// @param state Root state。
/// @return 随明暗档变化的只读颜色。
[[nodiscard]] auto warning_color(AppState &state) -> au::ReadOnlyState<au::Color> {
  return au::computed([scheme = state.scheme] {
    const bool dark = scheme.get() == au::ColorScheme::Dark;
    return dark ? au::Color{251, 191, 36} : au::Color{217, 119, 6};
  });
}

/// @brief 设计稿 v2 的动作按钮：框架 `au::Button` + 前导图标（可带尾部 chevron）。
///
/// 三档语义直接落到框架的 `ButtonVariant`：主操作 `Filled`、次操作 `Tonal`。底色 / 文字色 /
/// 图标色都由档位的回落点给出（图标与文字同源着色），切明暗档只重绘不重建树，调用点不再需要
/// 传白 / 灰两种字面色值。盒高不表态：跟随主题 `controls.control_height`（Windows 档 32dp）。
/// @param icon 语义图标名（前导槽）。
/// @param text 文案。
/// @param variant 视觉档位。
/// @param on_click 点击回调。
/// @param chevron 是否在文字后画一个下拉箭头（「解压 ▾」）。
/// @return 按钮节点。
[[nodiscard]] auto action_button(std::string icon, au::LocalizedString text,
                                 au::ButtonVariant variant,
                                 std::function<void()> on_click,
                                 bool chevron = false) -> au::Node {
  au::Button button(au::ButtonProps()
                        .set_label(std::move(text))
                        .set_variant(variant)
                        .set_font_size(13.0F)
                        .set_corner_radius(8.0F)
                        .set_padding(au::EdgeInsets{.left = 14.0F, .right = 14.0F})
                        .set_leading_icon(au::IconSlot{
                            .name = std::move(icon), .size = 16.0F, .gap = 6.0F}));
  if (chevron) {
    button.set_trailing_icon(
        au::IconSlot{.name = "chevron_down", .size = 12.0F, .gap = 4.0F});
  }
  button.set_on_click(std::move(on_click));
  return au::Node{std::move(button)};
}

/// @brief 用词条直接构造按钮。
/// @param label 按钮文案。
/// @return 已绑定文案的按钮（可继续 `set_on_click`）。
[[nodiscard]] auto text_button(au::LocalizedString label) -> au::Button {
  return au::Button(au::ButtonProps().set_label(std::move(label)));
}

/// @brief 仅图标按钮：框架 `au::Button` + 读屏名。
///
/// `Button::accessibility_label()` 只从 `label` 取读屏名，空标签（图标独占整组）会丢名字；
/// 这里用一支极薄的子类补语义名——角色 / 动作 / 键盘激活 / 绘制全部继承框架，不复制任何逻辑。
/// @note Thread: main-thread only
class IconOnlyButton : public au::Button {
 public:
  /// @brief 构造。
  /// @param name 读屏名（词条，取用时按当前区域解析）。
  explicit IconOnlyButton(au::LocalizedString name) : name_(std::move(name)) {}

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "IconOnlyButton";
  }

  /// @brief 读屏角色：按按钮暴露（本类型名不在框架的角色推断表里，显式声明）。
  /// @return `AccessibilityRole::Button`。
  [[nodiscard]] auto accessibility_role() const -> au::AccessibilityRole override {
    return au::AccessibilityRole::Button;
  }

  /// @brief 读屏名：词条按当前区域即时解析，切语言后下一次投影即换名。
  /// @return 当前区域的按钮名。
  [[nodiscard]] auto accessibility_label() const -> std::string override {
    return tr_text(name_);
  }

 private:
  au::LocalizedString name_;
};

/// @brief 仅图标的工具按钮（32×32，圆角 6，Text 档）。
///
/// aurora-issue: AI-023 —— `au::IconButton` 在 UIA 树里落成 pane（只有 set_focus，没有 invoke），
/// 读屏器无法激活；这里走 `au::Button`，角色/动作/键盘激活全部由框架给出。空标签会丢读屏名
/// （`Button::accessibility_label()` 只认 `label`），故用 `IconOnlyButton` 补一支。
/// @param icon 语义图标名（前导槽；空标签时图标独占整组，不留文字间距）。
/// @param tooltip 读屏名（词条，随区域即时解析）。
/// @param on_click 点击回调。
/// @return 按钮节点。
[[nodiscard]] auto icon_button(std::string icon, au::LocalizedString tooltip,
                               std::function<void()> on_click) -> au::Node {
  IconOnlyButton button(std::move(tooltip));
  button.set_variant(au::ButtonVariant::Text);
  button.set_leading_icon(au::IconSlot{.name = std::move(icon), .size = 16.0F});
  button.set_padding(au::EdgeInsets{.left = 8.0F, .right = 8.0F});
  button.set_min_width(32.0F);
  button.set_min_height(32.0F);
  button.set_corner_radius(6.0F);
  button.set_on_click(std::move(on_click));
  return au::Node{std::move(button)};
}

/// @brief 侧栏分节标题（11pt、中等字重、12/8/5 内边距）。
/// @param text 标题文案。
/// @return 标题节点。
[[nodiscard]] auto nav_heading(au::LocalizedString text) -> au::Node {
  au::Text heading(
      au::TextProps().set_content(text).set_font_size(11.0F));
  heading.set_font_weight(au::FontWeight::Medium);
  heading.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 9.0F, .top = 12.0F, .right = 9.0F, .bottom = 5.0F}));
  return au::Node{std::move(heading)};
}

/// @brief 侧栏空态占位（30dp 行、弱化文字，不可点）。
/// @param text 空态文案。
/// @return 占位节点。
[[nodiscard]] auto nav_empty(au::LocalizedString text) -> au::Node {
  au::Text hint(au::TextProps().set_content(text).set_font_size(12.0F));
  hint.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 9.0F, .top = 0.0F, .right = 9.0F, .bottom = 0.0F})
                            .height(30.0F));
  return au::Node{std::move(hint)};
}

/// @brief 侧栏项：图标 + 文案 + 可选右侧计数；点击切换高亮并写 `selected_nav`。
/// @param state Root state（高亮集合）。
/// @param index 该项在高亮集合里的下标。
/// @param icon 语义图标名。
/// @param text 文案（通常是档案名或盘符）。
/// @param trailing 右侧小字（可为空）。
/// @param on_click 点击回调（打开档案 / 切目录）。
/// @return 侧栏项节点。
[[nodiscard]] auto nav_item(AppState &state, int index, std::string icon,
                            std::string text, std::string trailing,
                            std::function<void()> on_click) -> au::Node {
  const std::string a11y_name = text;
  std::vector<au::Node> kids;
  kids.push_back(icon_node(std::move(icon), 16.0F));
  au::Text label(au::TextProps().set_content(std::move(text)).set_font_size(13.0F).set_max_lines(1));
  label.set_overflow(au::TextOverflow::Ellipsis);
  label.set_modifier(au::Modifier{}.expand());
  kids.push_back(au::Node{std::move(label)});
  if (!trailing.empty()) {
    au::Text tail(au::TextProps().set_content(std::move(trailing)).set_font_size(11.0F));
    tail.set_modifier(au::Modifier{}.padding(au::EdgeInsets{.left = 4.0F}));
    kids.push_back(au::Node{std::move(tail)});
  }
  au::Row row(std::move(kids));
  row.set_gap(8.0F);
  row.set_main_axis_size(au::MainAxisSize::Max);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 9.0F, .top = 0.0F, .right = 9.0F, .bottom = 0.0F}));
  auto item = std::make_shared<NavItem>(au::Node{std::move(row)});
  auto *raw = item.get();
  raw->set_accessibility_label(a11y_name);
  item->set_on_click([&state, raw, index, on_click = std::move(on_click)] {
    state.nav_index.set(index);
    for (NavItem *other : state.nav_items) {
      if (other != nullptr) {
        other->set_selected(other == raw);
      }
    }
    on_click();
  });
  state.nav_items.push_back(raw);
  au::Node node{item};
  if (state.nav_index.get() == index) {
    raw->set_selected(true);
  }
  return node;
}

/// @brief 侧栏项（响应式文案版）：文案随状态变化重算，用于「最近打开的档案」。
/// @param state Root state（高亮集合）。
/// @param index 该项在下标集合里的位置。
/// @param icon 语义图标名。
/// @param text 响应式文案。
/// @param on_click 点击回调。
/// @return 侧栏项节点。
[[nodiscard]] auto nav_item_live(AppState &state, int index, std::string icon,
                                 au::ReadOnlyState<au::LocalizedString> text,
                                 std::function<void()> on_click) -> au::Node {
  const std::string a11y_name = tr_text(text.get());
  std::vector<au::Node> kids;
  kids.push_back(icon_node(std::move(icon), 16.0F));
  au::Text label(au::TextProps().set_content(text).set_font_size(13.0F).set_max_lines(1));
  label.set_overflow(au::TextOverflow::Ellipsis);
  label.set_modifier(au::Modifier{}.expand());
  kids.push_back(au::Node{std::move(label)});
  au::Row row(std::move(kids));
  row.set_gap(8.0F);
  row.set_main_axis_size(au::MainAxisSize::Max);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 9.0F, .top = 0.0F, .right = 9.0F, .bottom = 0.0F}));
  auto item = std::make_shared<NavItem>(au::Node{std::move(row)});
  auto *raw = item.get();
  raw->set_accessibility_label(a11y_name);
  item->set_on_click([&state, raw, index, on_click = std::move(on_click)] {
    state.nav_index.set(index);
    for (NavItem *other : state.nav_items) {
      if (other != nullptr) {
        other->set_selected(other == raw);
      }
    }
    on_click();
  });
  state.nav_items.push_back(raw);
  au::Node node{item};
  if (state.nav_index.get() == index) {
    raw->set_selected(true);
  }
  return node;
}


/// @brief 打开一份档案：后台读条目，回主线程换列表（03-gui.md §3）。
void open_archive(AppState &state, const std::string &path);

/// @brief 打开压缩向导；`inputs` 非空时预填输入集合（拖入即压缩）。
void open_compress_wizard(AppState &state, std::vector<std::string> inputs = {});

/// @brief 选中集合变化后按同一排列重建行（不重排）。
void refresh_selection(AppState &state);

/// @brief 记录/收藏/清理侧栏列表（定义在设置持久化段，供更早的打开路径调用）。
void record_recent(AppState &state, const std::string &path);
void toggle_favorite(AppState &state);
void clear_recent(AppState &state);

/// @brief 把一份下标排列装进虚拟列表（只换 builder，不复制条目）。
void apply_entry_order(AppState &state, std::vector<std::uint32_t> order);

/// @brief 拖入落点：档案 → 打开；其余 → 压缩向导预填（03-gui.md §4）。
/// @param state Root state。
/// @param paths 拖入的本地路径（`text/uri-list` 解码结果）。
void handle_dropped_paths(AppState &state, std::vector<std::string> paths);

/// @brief 把一次系统拖入事件交给状态机：只认 `Drop` 态，异步读 URI 清单。
/// @param e 拖放事件（就地写 `is_handled`）。
/// @param state Root state。
void forward_drop(au::SystemDropEvent &e, AppState &state);

/// @brief 按当前查询词/排序参数在后台重算可见下标（回投主线程换列表）。
void refresh_entries_async(AppState &state);

/// @brief Cancel every live task and drop queued handles (close gate / task window).
void cancel_all_tasks(AppState &state);

/// @brief Drop terminal rows from the dock and expanded window.
void clear_finished_tasks(AppState &state);

/// @brief Show the post-task action confirmation once per successful task (FR-CMP-14).
/// @param state Root state.
/// @param entry Task that just reached a terminal state.
void maybe_prompt_post_action(AppState &state, TaskEntry &entry);

/// @brief Remove one task's journal file once it can no longer be recovered.
void drop_journal(TaskEntry &entry);

/// @brief Drain Needs* events into the reverse-prompt dialog (T5.6).
void refresh_prompts(AppState &state);

/// @brief Fill and show the error-summary panel (T5.8).
/// @param state Root state.
/// @param title Panel title / export header.
/// @param log Failure snapshot (moved into the panel).
void open_error_report(AppState &state, std::string title,
                       azgui::FailureAggregator log);

/// @brief Load settings from Preferences into `state.settings` and the UI states.
/// @param state Root state (`prefs` must already point at the store).
void load_settings(AppState &state);

/// @brief Copy every UI state back into `state.settings`, clamp, and flush.
/// @param state Root state.
void persist_settings(AppState &state);

/// @brief 密码强度指示（4 段条 + 提示；定义在反向交互对话框之前）。
/// @param state Root state（明暗档取色）。
/// @param value 当前密码文本（响应式）。
/// @return 强度条 + 提示行的列节点。
[[nodiscard]] auto strength_meter(AppState &state,
                                  au::ReadOnlyState<std::string> value)
    -> au::Node;

/// @brief 提交解压前先做风险条目扫描（FR-SEC-08；定义在密码强度条之后）。
/// @param state Root state。
/// @param job 已编译的解压任务。
void request_extract(AppState &state, az::JobSpec job);
void begin_extract(AppState &state, az::JobSpec job);

/// @brief Show the settings dialog with freshly loaded control states.
/// @param state Root state.
void open_settings(AppState &state);

/// @brief Open the convert/merge dialog in the requested mode (0 = convert, 1 = merge).
void open_tools(AppState &state, int mode);

/// @brief Build the convert/merge dialog content from `state.tools`.
[[nodiscard]] auto build_tools_dialog(AppState &state) -> au::Node;

/// @brief Rebuild open dialogs next tick after a language change.
/// @param state Root state.
void refresh_localized_dialogs_soon(AppState &state);

/// @brief 点击表头：同列切方向，异列换键并回到升序。
void toggle_entry_sort(AppState &state, EntryColumn column);

/// @brief Short display name of a UTF-8 path (no directory).
[[nodiscard]] auto path_name(const std::string &utf8) -> std::string {
  if (utf8.empty()) {
    return "(none)";
  }
  return std::filesystem::path{utf8}.filename().string();
}

/// @brief One-line task title for the dock.
/// @param job Compiled task.
/// @return ASCII-safe description (user paths keep their own bytes).
[[nodiscard]] auto task_title(const az::JobSpec &job) -> std::string {
  const std::string action{az::JobSpec::action_name(job.action)};
  std::string title = action;
  if (job.action == az::AzAction::Add) {
    title += " " + (job.inputs.size() == 1
                        ? path_name(job.inputs.front())
                        : std::to_string(job.inputs.size()) + " inputs");
    title += " -> " + path_name(job.archive);
    return title;
  }
  if (job.action == az::AzAction::Extract) {
    title += " " + path_name(job.archive) + " -> ";
    title += job.out_dir.empty() ? "same folder" : path_name(job.out_dir);
    return title;
  }
  title += " " + path_name(job.archive);
  return title;
}

/// @brief C event callback: worker thread, records into the sink only.
void on_task_event(const az_event_info *event, void *user) {
  if (event == nullptr || user == nullptr) {
    return;
  }
  static_cast<TaskEventSink *>(user)->observe(*event);
}

/// @brief Count entries in one of the live phases.
[[nodiscard]] auto count_live(const TaskCenterState &center) -> std::size_t {
  std::size_t live = 0;
  for (const auto &entry : center.entries) {
    if (entry->phase == azgui::TaskPhase::Running ||
        entry->phase == azgui::TaskPhase::Paused ||
        entry->phase == azgui::TaskPhase::Cancelling) {
      ++live;
    }
  }
  return live;
}

/// @brief Start queued handles until the concurrency cap is reached.
void pump_tasks(TaskCenterState &center) {
  std::size_t live = count_live(center);
  for (auto &entry : center.entries) {
    if (live >= TaskCenterState::kMaxActive) {
      break;
    }
    if (entry->phase != azgui::TaskPhase::Queued || entry->handle == nullptr) {
      continue;
    }
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    const az_status started = az_task_start(entry->handle, &on_task_event,
                                            entry->sink.get(), &detail);
    if (started == AZ_OK) {
      entry->phase = azgui::TaskPhase::Running;
      entry->started = std::chrono::steady_clock::now();
      ++live;
    } else {
      entry->phase = azgui::TaskPhase::Failed;
      entry->message =
          detail.message != nullptr ? detail.message : "cannot start task";
      az_task_free(entry->handle);
      entry->handle = nullptr;
      drop_journal(*entry);
    }
  }
}

/// @brief Format one dock row from its entry.
[[nodiscard]] auto task_meta(const TaskEntry &entry, std::size_t queue_pos,
                             const azgui::ProgressInfo &progress)
    -> std::string {
  switch (entry.phase) {
  case azgui::TaskPhase::Queued:
    return "Queued" + (queue_pos > 0
                           ? " | #" + std::to_string(queue_pos + 1)
                           : std::string{});
  case azgui::TaskPhase::Running: {
    // Input can be fully consumed while the container is still compressing or
    // flushing its trailer; "100% | ETA 0:00" there would claim completion early.
    if (progress.known && progress.fraction >= 0.999) {
      return "Finalizing | " + azgui::format_bytes(progress.done);
    }
    std::string text;
    if (progress.known) {
      text = std::to_string(azgui::progress_percent(progress)) + "%";
    } else {
      text = "Working";
    }
    if (progress.speed > 0.5) {
      text += " | " + azgui::format_bytes(progress.speed) + "/s";
    }
    if (progress.eta_seconds >= 0) {
      text += " | ETA " + azgui::format_eta(progress.eta_seconds);
    }
    return text;
  }
  case azgui::TaskPhase::Paused: {
    std::string text = "Paused";
    if (progress.known) {
      text += " | " + std::to_string(azgui::progress_percent(progress)) + "%";
    }
    return text;
  }
  case azgui::TaskPhase::Cancelling:
    return "Cancelling...";
  case azgui::TaskPhase::Succeeded:
    return "Done" + (entry.done > 0.0
                         ? " | " + azgui::format_bytes(entry.done)
                         : std::string{});
  case azgui::TaskPhase::Failed:
    return "Failed" + (entry.message.empty()
                           ? std::string{}
                           : " | " + entry.message);
  case azgui::TaskPhase::Cancelled:
    return "Cancelled";
  }
  return {};
}

/// @brief Whether a phase is terminal (handle already released).
[[nodiscard]] auto task_terminal(azgui::TaskPhase phase) -> bool {
  return phase == azgui::TaskPhase::Succeeded ||
         phase == azgui::TaskPhase::Failed ||
         phase == azgui::TaskPhase::Cancelled;
}

/// @brief Bind one row slot to an entry, or blank it when entry is null.
/// @param state Root state (queue position scan).
/// @param row Row slot.
/// @param entry Entry to show; null hides the row.
void bind_task_row(AppState &state, TaskRowView &row, const TaskEntry *entry) {
  const bool visible = entry != nullptr;
  row.visible.set(visible);
  if (!visible) {
    row.entry_id = 0;
    row.title.set(std::string{});
    row.meta.set(std::string{});
    row.fraction.set(0.0);
    row.paused.set(false);
    row.report_visible.set(false);
    row.report_text.set(std::string{});
    if (row.pause_button != nullptr) {
      row.pause_button->set_enabled(false);
    }
    if (row.cancel_button != nullptr) {
      row.cancel_button->set_enabled(false);
    }
    return;
  }
  row.entry_id = entry->id;
  row.title.set(entry->title);
  row.paused.set(entry->phase == azgui::TaskPhase::Paused);
  if (row.pause_button != nullptr) {
    row.pause_button->set_enabled(azgui::task_can_pause(entry->phase));
  }
  if (row.cancel_button != nullptr) {
    row.cancel_button->set_enabled(azgui::task_can_cancel(entry->phase));
  }
  row.fraction.set(entry->progress.info().known
                       ? entry->progress.info().fraction
                       : 0.0);
  std::size_t queue_pos = 0;
  if (entry->phase == azgui::TaskPhase::Queued) {
    for (const auto &other : state.tasks.entries) {
      if (other.get() == entry) {
        break;
      }
      if (other->phase == azgui::TaskPhase::Queued) {
        ++queue_pos;
      }
    }
  }
  row.meta.set(task_meta(*entry, queue_pos, entry->progress.info()));
  const bool has_rows = !entry->failures.items().empty();
  row.report_visible.set(has_rows && task_terminal(entry->phase));
  if (has_rows) {
    row.report_text.set(tr_text(az::msg::ui::report::view_issues(
        std::to_string(entry->failures.items().size()))));
  } else {
    row.report_text.set(std::string{});
  }
}

/// @brief Reflow the two-row dock and the expanded task-centre window.
void apply_task_dock_layout(AppState &state) {
  auto &center = state.tasks;
  center.dock_visible.set(!center.entries.empty());

  // Dock: live work first, then the most recent terminal rows.
  std::vector<std::shared_ptr<TaskEntry>> dock_order;
  dock_order.reserve(center.entries.size());
  for (const auto &entry : center.entries) {
    if (!task_terminal(entry->phase)) {
      dock_order.push_back(entry);
    }
  }
  for (auto it = center.entries.rbegin(); it != center.entries.rend(); ++it) {
    if (task_terminal((*it)->phase)) {
      dock_order.push_back(*it);
    }
  }
  const std::size_t shown =
      std::min(TaskCenterState::kMaxRows,
               std::max<std::size_t>(1, dock_order.size()));
  for (std::size_t i = 0; i < center.rows.size(); ++i) {
    auto &row = center.rows[i];
    if (i < shown && i < dock_order.size()) {
      bind_task_row(state, row, dock_order[i].get());
      continue;
    }
    bind_task_row(state, row, nullptr);
    if (i == 0) {
      row.title.set(std::string{"No tasks"});
      row.meta.set(std::string{"Tasks you start appear here."});
    }
  }
  if (center.dock_card != nullptr) {
    const float height = 40.0F + 44.0F * static_cast<float>(shown);
    center.dock_card->set_modifier(au::Modifier{}.expand().height(height));
  }

  // Expanded window: newest first, ten visible rows.
  for (std::size_t i = 0; i < center.full_rows.size(); ++i) {
    const TaskEntry *entry = nullptr;
    if (i < center.entries.size()) {
      entry = center.entries[center.entries.size() - 1 - i].get();
    }
    bind_task_row(state, center.full_rows[i], entry);
  }
}

/// @brief Post one OS notification when a task reaches a terminal state.
/// @param entry Finished task (its `notified` flag suppresses duplicates).
void notify_task_terminal(TaskEntry &entry) {
  if (entry.notified) {
    return;
  }
  entry.notified = true;
  const std::size_t errors = entry.failures.error_count();
  const std::size_t warnings = entry.failures.warning_count();
  const std::uint64_t done = entry.failures.succeeded();
  std::string title = tr_text(az::msg::ui::report::notify_title());
  std::string body;
  bool critical = false;
  if (entry.phase == azgui::TaskPhase::Failed) {
    critical = true;
    body = tr_text(az::msg::ui::report::notify_failed(entry.title,
                                                      std::to_string(errors)));
  } else if (entry.phase == azgui::TaskPhase::Cancelled) {
    body = tr_text(az::msg::ui::report::notify_cancelled(entry.title));
  } else if (errors > 0 || warnings > 0) {
    critical = errors > 0;
    body = tr_text(az::msg::ui::report::notify_partial(
        entry.title, std::to_string(done), std::to_string(errors),
        std::to_string(warnings)));
  } else {
    body = tr_text(az::msg::ui::report::notify_success(
        entry.title, std::to_string(done)));
  }
  au::Notification note;
  note.title = title;
  note.body = body;
  note.tag = "aztask/" + std::to_string(entry.id);
  note.urgency =
      critical ? au::NotificationUrgency::Critical : au::NotificationUrgency::Low;
  note.timeout_ms = critical ? 10000 : 4000;
  (void)au::NotificationCenter::notify(note);
}

/// @brief Main-thread snapshot: sample progress, reap finished handles, refill.
void refresh_task_center(AppState &state) {
  auto &center = state.tasks;
  pump_tasks(center);
  const auto now = std::chrono::duration<double>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  for (auto &entry : center.entries) {
    if (entry->handle == nullptr || task_terminal(entry->phase)) {
      continue;
    }
    const double done = entry->sink->done.load(std::memory_order_relaxed);
    const double total = entry->sink->total.load(std::memory_order_relaxed);
    if (entry->sink->saw_progress.load(std::memory_order_relaxed)) {
      entry->done = done;
      entry->total = total;
      entry->progress.sample(done, total, now);
    }
    const az_status status = az_task_status(entry->handle);
    if (status == AZ_PENDING) {
      continue;
    }
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    const az_status final = az_task_wait(entry->handle, 1, &detail);
    entry->message = detail.message != nullptr ? detail.message
                                               : entry->sink->last_message();
    switch (final) {
    case AZ_OK:
    case AZ_WARNING:
      entry->phase = azgui::TaskPhase::Succeeded;
      if (final == AZ_WARNING && entry->message.empty()) {
        entry->message = "completed with warnings";
      }
      break;
    case AZ_CANCELLED:
      entry->phase = azgui::TaskPhase::Cancelled;
      break;
    default:
      entry->phase = azgui::TaskPhase::Failed;
      if (entry->message.empty()) {
        entry->message = "failed";
      }
      break;
    }
    az_task_free(entry->handle);
    entry->handle = nullptr;
    drop_journal(*entry);
    entry->sink->take_failures(entry->failures);
    notify_task_terminal(*entry);
    maybe_prompt_post_action(state, *entry);
    state.status.set(entry->title + " -> " +
                     (entry->phase == azgui::TaskPhase::Succeeded ? "ok"
                                                                  : "failed"));
  }
  // A slot freed above may admit more queued work in the same tick.
  pump_tasks(center);

  const std::size_t live = count_live(center);
  std::size_t queued = 0;
  for (const auto &entry : center.entries) {
    if (entry->phase == azgui::TaskPhase::Queued) {
      ++queued;
    }
  }
  center.active.set(static_cast<int>(live));
  center.queued.set(static_cast<int>(queued));
  center.submitted.set(static_cast<int>(center.entries.size()));
  state.task_running = live > 0 || queued > 0;
  apply_task_dock_layout(state);
  if (state.close_when_idle && !state.task_running && state.app != nullptr) {
    state.close_when_idle = false;
    state.app->close_window(state.close_window_id);
  }
  refresh_prompts(state);
}

/// @brief Find one live entry by id.
[[nodiscard]] auto find_task(TaskCenterState &center, std::uint64_t id)
    -> std::shared_ptr<TaskEntry> {
  for (const auto &entry : center.entries) {
    if (entry->id == id) {
      return entry;
    }
  }
  return nullptr;
}

/// @brief Pause/resume one row.
void task_toggle_pause(AppState &state, std::uint64_t id) {
  auto entry = find_task(state.tasks, id);
  if (entry == nullptr || entry->handle == nullptr) {
    return;
  }
  if (entry->phase == azgui::TaskPhase::Running) {
    if (az_task_pause(entry->handle) == AZ_OK) {
      entry->phase = azgui::TaskPhase::Paused;
    }
  } else if (entry->phase == azgui::TaskPhase::Paused) {
    if (az_task_resume(entry->handle) == AZ_OK) {
      entry->phase = azgui::TaskPhase::Running;
    }
  }
  refresh_task_center(state);
}

/// @brief Cancel one row; queued tasks never start.
void task_cancel(AppState &state, std::uint64_t id) {
  auto entry = find_task(state.tasks, id);
  if (entry == nullptr) {
    return;
  }
  if (entry->phase == azgui::TaskPhase::Queued) {
    if (entry->handle != nullptr) {
      az_task_free(entry->handle);
      entry->handle = nullptr;
    }
    entry->phase = azgui::TaskPhase::Cancelled;
    drop_journal(*entry);
  } else if (entry->phase == azgui::TaskPhase::Running ||
             entry->phase == azgui::TaskPhase::Paused) {
    if (entry->handle != nullptr && az_task_cancel(entry->handle) == AZ_OK) {
      entry->phase = azgui::TaskPhase::Cancelling;
    }
  }
  refresh_task_center(state);
}

/// @brief Drop terminal rows from the dock.
void clear_finished_tasks(AppState &state) {
  std::erase_if(state.tasks.entries, [](const std::shared_ptr<TaskEntry> &entry) {
    return task_terminal(entry->phase) && entry->handle == nullptr;
  });
  refresh_task_center(state);
}

/// @brief Ask every live task to stop and mark queued work cancelled.
void cancel_all_tasks(AppState &state) {
  for (const auto &entry : state.tasks.entries) {
    if (entry->phase == azgui::TaskPhase::Queued) {
      if (entry->handle != nullptr) {
        az_task_free(entry->handle);
        entry->handle = nullptr;
      }
      entry->phase = azgui::TaskPhase::Cancelled;
      drop_journal(*entry);
    } else if (entry->phase == azgui::TaskPhase::Running ||
               entry->phase == azgui::TaskPhase::Paused) {
      if (entry->handle != nullptr) {
        az_task_cancel(entry->handle);
        entry->phase = azgui::TaskPhase::Cancelling;
      }
    }
  }
  refresh_task_center(state);
}

/// @brief Unique journal key: epoch milliseconds + in-session id.
[[nodiscard]] auto journal_key_for(std::uint64_t id) -> std::string {
  const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  return std::to_string(stamp) + "-" + std::to_string(id);
}

/// @brief Remove one task's journal file once it can no longer be recovered.
void drop_journal(TaskEntry &entry) {
  if (entry.journal_key.empty()) {
    return;
  }
  azgui::journal::erase(azgui::journal::default_dir() /
                        (entry.journal_key + ".azj"));
  entry.journal_key.clear();
}

/// @brief Submit a JobSpec into the task centre and return immediately.
///
/// Never waits on the handle: the engine runs on its own thread, and the
/// main-thread poller (`refresh_task_center`) samples progress and reaps
/// terminals (invariant I-3).
/// @param job Compiled task.
/// @param state Root state to update.
void submit(const az::JobSpec &job, AppState &state) {
  auto &center = state.tasks;
  az_error_info detail = {};
  detail.struct_size = sizeof(az_error_info);
  const std::string job_json = job.to_json();
  az_task handle = az_job_from_json(job_json.c_str(), &detail);
  az_status submission = handle != nullptr ? AZ_OK : AZ_COMMAND_LINE;
  if (handle != nullptr && job.password && !job.password->empty()) {
    // 密码只能经 ready 句柄附加（FR-CLI-04，不变量 I-4），JSON 里永远没有它。
    const auto bytes = job.password->bytes();
    submission = az_job_set_password(
        handle, reinterpret_cast<const char *>(bytes.data()), bytes.size(),
        &detail);
    if (submission != AZ_OK) {
      az_task_free(handle);
      handle = nullptr;
    }
  }
  if (job.password) {
    job.password->clear();
  }

  auto entry = std::make_shared<TaskEntry>();
  entry->id = static_cast<std::uint64_t>(center.entries.size() + 1);
  entry->handle = handle;
  entry->title = task_title(job);
  entry->action = az::JobSpec::action_name(job.action);
  entry->post_action = job.post_action;
  entry->sink = std::make_shared<TaskEventSink>();
  if (handle == nullptr) {
    entry->phase = azgui::TaskPhase::Failed;
    entry->message =
        detail.message != nullptr ? detail.message : "cannot build the task";
  } else {
    // 崩溃恢复：先落盘再排队，异常退出后下次启动可续接（FR-GUI-11）。
    const auto key = journal_key_for(entry->id);
    if (azgui::journal::write(azgui::journal::default_dir(), key, entry->title,
                              job_json)) {
      entry->journal_key = key;
    }
  }
  center.entries.push_back(entry);
  state.submissions.set(state.submissions.get() + 1);
  if (handle == nullptr) {
    state.status.set(entry->title + " -> " + entry->message);
  } else {
    state.status.set(tr_text(az::msg::ui::tasks::queued(entry->title)));
  }
  refresh_task_center(state);
}

/// @brief Requeue every task left in the journal by an abnormal exit (FR-GUI-11).
///
/// The serialized JobSpec carries no password, so recovered encrypted tasks
/// prompt again when they start. Unparseable records are dropped.
/// @param state Root state; called from the first frame so the dock exists.
/// @return Number of tasks put back into the queue.
auto recover_journal_tasks(AppState &state) -> int {
  const auto dir = azgui::journal::default_dir();
  const auto records = azgui::journal::scan(dir);
  int recovered = 0;
  for (const auto &record : records) {
    az_error_info detail = {};
    detail.struct_size = sizeof(az_error_info);
    az_task handle = az_job_from_json(record.json.c_str(), &detail);
    if (handle == nullptr) {
      azgui::journal::erase(record.file);
      continue;
    }
    auto entry = std::make_shared<TaskEntry>();
    entry->id = static_cast<std::uint64_t>(state.tasks.entries.size() + 1);
    entry->handle = handle;
    entry->title = record.title.empty() ? std::string{"Recovered task"}
                                        : record.title;
    entry->action = "Recovered";
    entry->phase = azgui::TaskPhase::Queued;
    entry->sink = std::make_shared<TaskEventSink>();
    // 用新键重挂一次，确保再次崩溃仍可续接；旧文件成功后删除。
    const auto key = journal_key_for(entry->id);
    if (azgui::journal::write(dir, key, entry->title, record.json)) {
      entry->journal_key = key;
      azgui::journal::erase(record.file);
    } else {
      entry->journal_key = record.file.stem().string();
    }
    state.tasks.entries.push_back(entry);
    ++recovered;
  }
  if (recovered > 0) {
    const std::string body =
        tr_text(az::msg::ui::tasks::recovered(std::to_string(recovered)));
    state.status.set(body);
    au::Notification note;
    note.title = tr_text(az::msg::ui::tasks::recovery_title());
    note.body = body;
    note.tag = "aztask/recovery";
    note.urgency = au::NotificationUrgency::Low;
    note.timeout_ms = 6000;
    (void)au::NotificationCenter::notify(note);
    refresh_task_center(state);
  }
  return recovered;
}

/// @brief Poll engine progress on the main thread at 5 Hz.
///
/// Registered as an `au::Scheduler` interval so the callback runs inside the UI
/// frame loop; a raw worker posting through `MainQueue` is dropped whenever the
/// app has no on-duty loop yet, which used to leave rows frozen at "Running 100%".
void start_task_poller(AppState &state, au::Application &app) {
  state.tasks.refresh_timer = app.scheduler().set_interval(
      std::chrono::milliseconds{200},
      [&state] { refresh_task_center(state); });
}

/// @brief Stop sampling before state teardown.
void stop_task_poller(AppState &state) {
  state.tasks.refresh_timer.cancel();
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
    Surface,             ///< 主内容表面。
    SurfaceContainerLow, ///< 侧栏 / 详情 / 任务条的低层容器。
    SurfaceContainer,    ///< 基准容器（列表页脚卡片）。
    ContainerHigh,       ///< 次级块（预览卡、次级按钮底色）。
    PrimaryContainer     ///< 选中行的强调底（条目列表选择集）。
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
    const au::Color color = role_ == Role::Surface             ? roles.surface
                            : role_ == Role::PrimaryContainer  ? roles.primary_container
                            : role_ == Role::ContainerHigh      ? roles.surface_container_high
                            : role_ == Role::SurfaceContainer  ? roles.surface_container
                                                                : roles.surface_container_low;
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
[[nodiscard]] auto wizard_label(au::LocalizedString text) -> au::Node {
  auto label =
      au::Text(au::TextProps().set_content(std::move(text)).set_font_size(12.0F));
  label.set_modifier(au::Modifier{}.width(104.0F));
  return au::Node{std::move(label)};
}

/// @brief 两列表单行：左标签 + 右控件。
[[nodiscard]] auto wizard_row(au::LocalizedString label, au::Node control)
    -> au::Node {
  auto row = au::Row({wizard_label(std::move(label)), std::move(control)});
  row.set_gap(14.0F);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  return au::Node{std::move(row)};
}

/// @brief 向导校验原因 → 词条（取第一条错，扩展名错误带后缀实参）。
/// @param errors 校验结果。
/// @return 可直接交给 `Text` 的词条。
[[nodiscard]] auto wizard_error_message(const WizardErrors &errors)
    -> au::LocalizedString {
  switch (errors.first()) {
  case WizardErrorCode::ArchiveRequired:
    return az::msg::ui::wizard::error_output_required();
  case WizardErrorCode::ArchiveExtension:
    return az::msg::ui::wizard::error_output_extension(errors.extension);
  case WizardErrorCode::InputsRequired:
    return az::msg::ui::wizard::error_inputs_required();
  case WizardErrorCode::InputsEmpty:
    return az::msg::ui::wizard::error_inputs_empty();
  case WizardErrorCode::PasswordRequired:
    return az::msg::ui::wizard::error_password_required();
  case WizardErrorCode::PasswordMismatch:
    return az::msg::ui::wizard::error_password_mismatch();
  case WizardErrorCode::HeaderNeeds7z:
    return az::msg::ui::wizard::error_header_needs_7z();
  case WizardErrorCode::EncryptionNotEnabled:
    return az::msg::ui::wizard::error_enable_encryption();
  case WizardErrorCode::VolumeFormat:
    return az::msg::ui::wizard::error_volume_format();
  case WizardErrorCode::ThreadsRange:
    return az::msg::ui::wizard::error_threads_range();
  case WizardErrorCode::DictRange:
    return az::msg::ui::wizard::error_dict_range();
  case WizardErrorCode::LevelRange:
    return az::msg::ui::wizard::error_level_range();
  case WizardErrorCode::None:
    break;
  }
  return au::LocalizedString{};
}

[[nodiscard]] auto wizard_hint(au::State<au::LocalizedString> text) -> au::Node {
  au::Text hint;
  hint.set_content(au::computed([text] { return text.get(); }));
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
    // 自绘轨道的文字要自己查表：控件层的 `Text` 会自动解析，`draw_text` 不会。
    const au::Locale &locale = *ctx.environment<au::Locale>();
    const std::array<au::LocalizedString, 4> labels{
        az::msg::ui::wizard::step_target(), az::msg::ui::wizard::step_level(),
        az::msg::ui::wizard::step_encrypt(), az::msg::ui::wizard::step_finish()};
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
          labels[static_cast<std::size_t>(i)].resolve(&au::default_catalog(),
                                                     locale),
          label_font, current ? roles.on_surface : roles.on_surface_variant);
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
                        .set_placeholder(tr_text(
                            az::msg::ui::wizard::placeholder_output()))
                        .set_corner_radius(8.0F));
  output.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto choose_output = text_button(az::msg::ui::common::browse());
  choose_output.set_on_click([&wizard] {
    au::file_dialog::Options options;
    options.title = tr_text(az::msg::ui::wizard::dialog_output_title());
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
      wizard_row(az::msg::ui::wizard::field_output(),
                 au::Node{std::move(output_row)}),
      [&wizard] { return wizard.archive.get(); },
      au::Validator{[&wizard](const std::string &value) -> std::string {
        if (value.empty()) {
          // aurora-issue: AI-017 —— `FormField` 的校验回调只回 `std::string`，
          // 这里就地解析成当前区域文案。
          return tr_text(az::msg::ui::wizard::error_output_required());
        }
        const std::string expected =
            format_extension(wizard_format(wizard.format.get()));
        if (value.size() < expected.size() ||
            value.compare(value.size() - expected.size(), expected.size(),
                          expected) != 0) {
          return tr_text(az::msg::ui::wizard::error_output_extension(expected));
        }
        return {};
      }});

  auto format =
      au::SegmentedControl(std::vector<std::string>{"zip", "7z", "tar", "zstd"},
                           wizard.format.get());
  format.set_font_size(12.0F);
  format.set_corner_radius(8.0F);
  format.set_on_change([&wizard](int index) {
    wizard.format.set(index);
    wizard.archive.set(with_format_extension(wizard.archive.get(), index));
  });
  format.set_modifier(au::Modifier{}.expand().height(30.0F));
  auto format_field = au::FormField(
      wizard_row(az::msg::ui::wizard::field_format(), au::Node{std::move(format)}),
      [] { return std::string{}; },
      au::Validator{[](const std::string &) { return std::string{}; }});

  auto form = std::make_shared<au::Form>(std::vector<au::Node>{
      au::Node{std::move(archive_field)}, au::Node{std::move(format_field)}});
  form->set_gap(12.0F);
  wizard.archive_form = form.get();

  auto count = au::Text(au::TextProps().set_font_size(12.0F).set_content(
      au::computed([count = wizard.input_count] {
        return tr_now(az::msg::ui::wizard::inputs_count(std::to_string(count.get())));
      })));
  auto choose_inputs = text_button(az::msg::ui::common::choose_files());
  choose_inputs.set_on_click([&wizard, &state] {
    au::file_dialog::Options options;
    options.title = tr_text(az::msg::ui::wizard::dialog_inputs_title());
    auto picked = au::file_dialog::open_file(options);
    if (picked && !picked.value().empty()) {
      wizard.inputs = picked.value();
      wizard.input_count.set(static_cast<int>(wizard.inputs.size()));
      wizard.input_revision.set(wizard.input_revision.get() + 1);
      state.status.set(
          tr_text(az::msg::ui::wizard::inputs_selected(
              std::to_string(wizard.inputs.size()))));
    }
  });
  auto input_row =
      au::Row({wizard_label(az::msg::ui::wizard::field_inputs()),
               au::Node{std::move(count)},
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
  (void)state;
  // 分级标签走词表；`SegmentedControl` 只收 `std::string`（AI-018），故先解析。
  const std::vector<std::string> levels{
      tr_text(az::msg::ui::wizard::level_fast()), tr_text(az::msg::ui::wizard::level_3()),
      tr_text(az::msg::ui::wizard::level_balanced()),
      tr_text(az::msg::ui::wizard::level_7()), tr_text(az::msg::ui::wizard::level_max())};
  int selected = 0;
  for (int i = 0; i < 5; ++i) {
    const int value[] = {1, 3, 5, 7, 9};
    if (value[i] == wizard.level.get()) {
      selected = i;
    }
  }
  auto level = au::SegmentedControl(levels, selected);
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
                                .set_placeholder(tr_text(
                                    az::msg::ui::wizard::placeholder_dict()))
                                .set_corner_radius(8.0F));
  dict.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto include = au::TextInput(au::TextInputProps()
                                   .set_value(wizard.include)
                                   .set_font_size(13.0F)
                                   .set_placeholder(tr_text(
                                       az::msg::ui::wizard::placeholder_include()))
                                   .set_corner_radius(8.0F));
  include.set_modifier(au::Modifier{}.expand().height(32.0F));
  auto exclude = au::TextInput(au::TextInputProps()
                                   .set_value(wizard.exclude)
                                   .set_font_size(13.0F)
                                   .set_placeholder(tr_text(
                                       az::msg::ui::wizard::placeholder_exclude()))
                                   .set_corner_radius(8.0F));
  exclude.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto advanced =
      au::Column({wizard_row(az::msg::ui::wizard::field_threads(),
                             au::Node{std::move(threads)}),
                  wizard_row(az::msg::ui::wizard::field_dictionary(),
                             au::Node{std::move(dict)}),
                  wizard_row(az::msg::ui::wizard::field_include(),
                             au::Node{std::move(include)}),
                  wizard_row(az::msg::ui::wizard::field_exclude(),
                             au::Node{std::move(exclude)})});
  advanced.set_gap(10.0F);
  advanced.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);

  auto advanced_panel = au::ExpansionPanel(
      tr_text(az::msg::ui::wizard::advanced()), au::Node{std::move(advanced)},
      std::getenv("AURORAZIP_GUI_WIZARD_ADVANCED") != nullptr);

  auto column = au::Column(
      {wizard_row(az::msg::ui::wizard::field_level(), au::Node{std::move(level)}),
       wizard_row(az::msg::ui::wizard::field_solid(), au::Node{std::move(solid)}),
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
  // ZipCrypto 只是品牌名不进词表；其余档位走词条（AI-018）。
  auto format = au::SegmentedControl(
      std::vector<std::string>{tr_text(az::msg::ui::wizard::crypto_aes()),
                               std::string{"ZipCrypto"}},
      0);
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
      au::Validator{[&wizard](const std::string &value) -> std::string {
        if (wizard.password.get().empty() && wizard.confirm.get().empty()) {
          return {};
        }
        return value.empty()
                   ? tr_text(az::msg::ui::wizard::error_password_required())
                   : std::string{};
      }});
  auto confirm_field = au::FormField(
      au::Node{std::move(confirm)}, [&wizard] { return wizard.confirm.get(); },
      au::Validator{[&wizard](const std::string &value) -> std::string {
        if (wizard.password.get().empty() && wizard.confirm.get().empty()) {
          return {};
        }
        if (value.empty()) {
          return tr_text(az::msg::ui::wizard::error_confirm_required());
        }
        return value == wizard.password.get()
                   ? std::string{}
                   : tr_text(az::msg::ui::wizard::error_password_mismatch());
      }});
  auto form = std::make_shared<au::Form>(std::vector<au::Node>{
      wizard_row(az::msg::ui::wizard::field_password(),
                 au::Node{std::move(password_field)}),
      wizard_row(az::msg::ui::wizard::field_confirm(),
                 au::Node{std::move(confirm_field)})});
  form->set_gap(12.0F);
  wizard.password_form = form.get();

  auto note = wizard_hint(wizard.error);
  auto zip_note = au::Text(au::TextProps().set_font_size(11.0F).set_content(
      az::msg::ui::wizard::zip_note()));

  auto column =
      au::Column({wizard_row(az::msg::ui::wizard::field_format(),
                             au::Node{std::move(format)}),
                  au::Node{std::move(form)},
                  // FR-SEC-04：强度指示只给建议，不阻断「下一步」。
                  strength_meter(state, wizard.password),
                  au::Node{std::move(zip_note)},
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
  (void)state;
  auto volume = au::SegmentedControl(
      std::vector<std::string>{tr_text(az::msg::ui::wizard::volume_none()),
                               tr_text(az::msg::ui::wizard::volume_700()),
                               tr_text(az::msg::ui::wizard::volume_4g()),
                               tr_text(az::msg::ui::wizard::volume_custom())},
      wizard.volume.get());
  volume.set_font_size(12.0F);
  volume.set_corner_radius(8.0F);
  volume.set_on_change([&wizard](int index) { wizard.volume.set(index); });
  volume.set_modifier(au::Modifier{}.expand().height(30.0F));

  auto custom = au::TextInput(au::TextInputProps()
                                  .set_value(wizard.volume_custom)
                                  .set_font_size(13.0F)
                                  .set_placeholder(tr_text(
                                      az::msg::ui::wizard::placeholder_volume()))
                                  .set_corner_radius(8.0F));
  custom.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto action = au::SegmentedControl(
      std::vector<std::string>{tr_text(az::msg::ui::wizard::action_none()),
                               tr_text(az::msg::ui::wizard::action_sleep()),
                               tr_text(az::msg::ui::wizard::action_shutdown()),
                               tr_text(az::msg::ui::wizard::action_exit())},
      wizard.post_action.get());
  action.set_font_size(12.0F);
  action.set_corner_radius(8.0F);
  action.set_on_change([&wizard](int index) { wizard.post_action.set(index); });
  action.set_modifier(au::Modifier{}.expand().height(30.0F));

  auto comment =
      au::TextInput(au::TextInputProps()
                        .set_value(wizard.comment)
                        .set_font_size(13.0F)
                        .set_placeholder(tr_text(
                            az::msg::ui::wizard::placeholder_comment()))
                        .set_corner_radius(8.0F));
  comment.set_modifier(au::Modifier{}.expand().height(32.0F));

  auto summary = au::Text(au::TextProps().set_font_size(11.0F).set_content(
      au::computed([count = wizard.input_count] {
        return tr_now(az::msg::ui::wizard::inputs_summary(
            std::to_string(count.get())));
      })));

  auto column = au::Column(
      {wizard_row(az::msg::ui::wizard::field_volume(), au::Node{std::move(volume)}),
       wizard_row(az::msg::ui::wizard::field_custom_size(),
                  au::Node{std::move(custom)}),
       wizard_row(az::msg::ui::wizard::field_when_done(),
                  au::Node{std::move(action)}),
       wizard_row(az::msg::ui::wizard::field_comment(),
                  au::Node{std::move(comment)}),
       au::Node{std::move(summary)}, wizard_hint(wizard.error)});
  column.set_gap(12.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_modifier(au::Modifier{}.width(720.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 12.0F, .right = 22.0F, .bottom = 12.0F}));
  return au::Node{std::move(column)};
}

/// @brief 向导的取消语义：清密钥、清错误、回第一步；不关窗（关窗由调用方决定）。
/// @param wizard 向导状态。
void reset_wizard(WizardState &wizard) {
  clear_wizard_secret(wizard);
  wizard.error.set(au::LocalizedString{});
  wizard.step.set(0);
}

/// @brief 向导内错误按钮的关闭动作。
void close_wizard(WizardState &wizard) {
  reset_wizard(wizard);
  // Dialog 在派发栈外会自行解析宿主权威 FocusManager（AI-010 已由 aurora 0444f773 修复）。
  if (auto *dialog = wizard.dialog; dialog != nullptr) {
    dialog->close();
  }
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
        wizard.input_revision.set(1);
      }
    } catch (const std::filesystem::filesystem_error &) {
    }
    wizard.initialized = true;
  }

  auto title = au::Text(au::TextProps()
                            .set_content(az::msg::ui::wizard::title())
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
        (void)wizard.input_revision.get();
        return au::LocalizedString{"$ " + wizard_mirror(wizard)};
      })));
  auto mirror = au::Row({au::Node{std::move(mirror_text)}});
  mirror.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 22.0F, .bottom = 8.0F}));

  auto back = text_button(az::msg::ui::common::back());
  back.set_on_click([&wizard] {
    if (wizard.step.get() > 0) {
      wizard.error.set(au::LocalizedString{});
      wizard.step.set(wizard.step.get() - 1);
    }
  });
  auto cancel = text_button(az::msg::ui::common::cancel());
  cancel.set_on_click([&wizard] { close_wizard(wizard); });
  auto next = au::Button(au::ButtonProps().set_label(
      au::computed([step = wizard.step]() -> au::LocalizedString {
        return step.get() == 3 ? az::msg::ui::common::start()
                               : az::msg::ui::common::next();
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
          [&wizard] { return wizard.error.get(); })));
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
  wizard.error.set(au::LocalizedString{});
  auto values = current_wizard_values(wizard);

  if (wizard.step.get() == 0) {
    const bool form_ok =
        wizard.archive_form == nullptr || wizard.archive_form->validate_all();
    if (!form_ok) {
      wizard.error.set(az::msg::ui::wizard::error_check_output());
      return;
    }
    if (values.inputs.empty()) {
      wizard.error.set(az::msg::ui::wizard::error_inputs_required());
      return;
    }
    wizard.step.set(1);
    return;
  }
  if (wizard.step.get() == 1) {
    auto errors = validate_wizard(values);
    if (errors.dict != WizardErrorCode::None ||
        errors.threads != WizardErrorCode::None ||
        errors.level != WizardErrorCode::None) {
      wizard.error.set(wizard_error_message(errors));
      return;
    }
    wizard.step.set(2);
    return;
  }
  if (wizard.step.get() == 2) {
    const bool form_ok =
        wizard.password_form == nullptr || wizard.password_form->validate_all();
    auto errors = validate_wizard(values);
    if (!form_ok || errors.password != WizardErrorCode::None) {
      wizard.error.set(errors.password != WizardErrorCode::None
                           ? wizard_error_message(errors)
                           : az::msg::ui::wizard::error_check_password());
      return;
    }
    wizard.step.set(3);
    return;
  }

  auto errors = validate_wizard(values);
  if (!errors.ok()) {
    wizard.error.set(wizard_error_message(errors));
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
/// @brief 拖入集合的默认输出路径（同目录 + 输入名/`archive` + `.zip`）。
/// @param inputs 输入路径集合（UTF-8）。
/// @return 建议的输出档案路径（UTF-8）；空集合回 `archive.zip`。
[[nodiscard]] auto suggest_archive_path(const std::vector<std::string> &inputs) -> std::string {
  if (inputs.empty()) {
    return std::string{"archive.zip"};
  }
  const fs::path first = az::io::to_path(inputs.front());
  std::string base;
  if (inputs.size() == 1) {
    const fs::path name = first.filename();
    const fs::path stem = name.stem();
    base = az::io::to_utf8(stem.empty() ? name : stem);
  } else {
    base = "archive";
  }
  std::error_code ec;
  fs::path parent = first.parent_path();
  if (parent.empty()) {
    parent = fs::current_path(ec);
  }
  return az::io::to_utf8(parent / (base + ".zip"));
}

/// @brief 打开压缩向导（工具栏 Add / 拖入入口共用）。
/// @param state Root state。
/// @param inputs 非空时预填输入集合与输出路径（拖入即压缩）。
void open_compress_wizard(AppState &state, std::vector<std::string> inputs) {
  auto &wizard = state.wizard;
  if (wizard.dialog == nullptr) {
    return;
  }
  if (!inputs.empty()) {
    wizard.inputs = std::move(inputs);
    wizard.input_count.set(static_cast<int>(wizard.inputs.size()));
    wizard.input_revision.set(wizard.input_revision.get() + 1);
    wizard.format.set(static_cast<int>(WizardFormat::Zip));
    wizard.archive.set(suggest_archive_path(wizard.inputs));
    state.status.set(tr_text(az::msg::ui::status::inputs_dropped(
        std::to_string(wizard.inputs.size()))));
  }
  wizard.step.set(0);
  wizard.error.set(au::LocalizedString{});
  // 设置中心的压缩默认值（即改即生效）：每次打开向导都重新灌一次。
  wizard.format.set(state.settings.format);
  wizard.level.set(state.settings.level);
  wizard.solid.set(state.settings.solid);
  wizard.threads.set(std::to_string(state.settings.threads));
  // Dialog 自行压宿主权威焦点作用域（AI-010 已由 aurora 0444f773 修复）。
  if (auto *dialog = wizard.dialog; dialog != nullptr) {
    dialog->show();
  }
}

/// @brief 构建工具栏：主动作 + 次级动作 + 图标动作 + 搜索（03-gui.md §2 ToolBar）。
/// @param state Root state（按钮回调写状态）。
/// @return 工具栏节点。
[[nodiscard]] auto build_tool_bar(AppState &state) -> au::Node {
  auto extract = action_button(
      "archive_extract", az::msg::ui::toolbar::extract(),
      au::ButtonVariant::Filled,
      [&state] {
        if (state.archive.get().empty()) {
          state.status.set(tr_text(az::msg::ui::status::open_first()));
          return;
        }
        az::JobSpec job;
        job.action = az::AzAction::Extract;
        job.archive = state.archive.get();
        job.overwrite = static_cast<az::AzOverwrite>(
            std::clamp(static_cast<int>(state.settings.conflict), 0, 4));
        job.extract_mode = static_cast<az::AzExtractMode>(
            std::clamp(static_cast<int>(state.settings.extract_mode), 0, 3));
        switch (state.settings.complete) {
          case azgui::CompleteAction::Exit:
            job.post_action = "exit";
            break;
          case azgui::CompleteAction::Sleep:
            job.post_action = "sleep";
            break;
          case azgui::CompleteAction::Shutdown:
            job.post_action = "shutdown";
            break;
          case azgui::CompleteAction::None:
          case azgui::CompleteAction::OpenFolder:
          default:
            job.post_action = "none";
            break;
        }
        request_extract(state, std::move(job));
      },
      true);
  auto add = action_button(
      "archive_add", az::msg::ui::toolbar::add(), au::ButtonVariant::Tonal,
      [&state] { open_compress_wizard(state); });
  auto test = action_button(
      "archive_test", az::msg::ui::toolbar::test(), au::ButtonVariant::Tonal,
      [&state] { state.status.set(tr_text(az::msg::ui::status::test_wip())); });
  auto remove = icon_button("trash", az::msg::ui::toolbar::remove(), [&state] {
    state.status.set(tr_text(az::msg::ui::status::delete_wip()));
  });

  auto search = std::make_shared<au::TextInput>(
      au::TextInputProps()
          // 占位符走词条源：主窗不随语言变更重建，词条行由框架在布局/绘制期按当前 locale 解析。
          .set_placeholder(az::msg::ui::toolbar::search())
          .set_corner_radius(99.0F)
          .set_padding(au::EdgeInsets{
              .left = 14.0F, .top = 0.0F, .right = 14.0F, .bottom = 0.0F}));
  search->set_modifier(au::Modifier{}.width(236.0F).height(32.0F));
  state.search_input = search;
  // 增量搜索：每次编辑只把词写入状态，真正的过滤在后台线程算，回主线程换表。
  search->set_on_changed([&state](const std::string &text) {
    state.query.set(text);
    refresh_entries_async(state);
  });

  auto tasks_button = icon_button("task_center", az::msg::ui::toolbar::tasks(), [&state] {
    state.status.set(tr_text(az::msg::ui::status::task_pinned()));
  });
  auto settings_button = icon_button("settings", az::msg::ui::toolbar::settings(), [&state] {
    open_settings(state);
  });
  auto tools_button = icon_button("archive", az::msg::ui::toolbar::tools(), [&state] {
    open_tools(state, 0);
  });

  auto bar = bar_node({std::move(extract), std::move(add),
                       au::Show(state.show_tool_test, std::move(test)),
                       au::Show(state.show_tool_test, std::move(remove)),
                       flexible_gap(), au::Node{search},
                       std::move(tasks_button), std::move(tools_button),
                       std::move(settings_button)},
                      48.0F, 12.0F, 8.0F);
  return bar;
}

/// @brief 构建左侧导航：最近用过的档案 + 本机盘符（03-gui.md §2 SideNav）。
///
/// 分节标题 + 30dp 导航项，选中项铺 `primary_container`；点击只换高亮，不重建树。
/// @param state Root state（选中项下标与最近档案列表）。
/// @return 侧栏节点。
[[nodiscard]] auto build_side_nav(AppState &state) -> au::Node {
  state.nav_items.clear();
  std::vector<au::Node> kids;
  kids.push_back(nav_heading(az::msg::ui::nav::recent()));
  int index = 0;
  // 最近区固定 6 个槽位：文案与可见性都随 `recent_version` 重算，增删不重建树。
  constexpr std::size_t kRecentSlots = 6;
  for (std::size_t slot = 0; slot < kRecentSlots; ++slot) {
    auto visible = au::computed([version = state.recent_version, &state, slot]() {
      (void)version.get();
      return slot < state.recent.size();
    });
    auto label = au::computed([version = state.recent_version, &state, slot] {
      (void)version.get();
      if (slot < state.recent.size()) {
        return au::LocalizedString{path_name(state.recent[slot])};
      }
      return au::LocalizedString{};
    });
    kids.push_back(au::Show(
        visible, nav_item_live(state, ++index, "recent", label, [&state, slot] {
          if (slot < state.recent.size()) {
            open_archive(state, state.recent[slot]);
          }
        })));
  }
  kids.push_back(au::Show(
      au::computed([version = state.recent_version, &state]() {
        (void)version.get();
        return state.recent.empty();
      }),
      nav_empty(az::msg::ui::nav::no_recent())));

  kids.push_back(nav_heading(az::msg::ui::nav::favorites()));
  constexpr std::size_t kFavoriteSlots = 6;
  for (std::size_t slot = 0; slot < kFavoriteSlots; ++slot) {
    auto visible = au::computed([version = state.favorites_version, &state, slot]() {
      (void)version.get();
      return slot < state.favorites.size();
    });
    auto label = au::computed([version = state.favorites_version, &state, slot] {
      (void)version.get();
      if (slot < state.favorites.size()) {
        return au::LocalizedString{path_name(state.favorites[slot])};
      }
      return au::LocalizedString{};
    });
    kids.push_back(au::Show(
        visible, nav_item_live(state, ++index, "star", label, [&state, slot] {
          if (slot < state.favorites.size()) {
            open_archive(state, state.favorites[slot]);
          }
        })));
  }
  kids.push_back(au::Show(
      au::computed([version = state.favorites_version, &state]() {
        (void)version.get();
        return state.favorites.empty();
      }),
      nav_empty(az::msg::ui::nav::no_favorites())));

  kids.push_back(nav_heading(az::msg::ui::nav::this_pc()));
  for (char drive = 'C'; drive <= 'Z'; ++drive) {
    std::string root;
    root.push_back(drive);
    root.append(":\\");
    std::error_code ec;
    if (!fs::exists(root, ec)) {
      continue;
    }
    std::string name;
    name.push_back(drive);
    name.append(":");
    kids.push_back(nav_item(state, index++, "folder", name, std::string{},
                            [root, name, &state] {
                              state.status.set(tr_text(az::msg::ui::nav::drive(root)));
                            }));
  }

  au::Column column(std::move(kids));
  column.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 8.0F, .top = 10.0F, .right = 8.0F, .bottom = 10.0F}).expand());

  ThemedPanel panel(au::Node{std::move(column)},
                    ThemedPanel::Role::SurfaceContainerLow);
  panel.set_modifier(au::Modifier{}.width(224.0F));
  return au::Node{std::move(panel)};
}

/// @brief 条目列宽（名称弹性 / 大小 92 / 压缩后 92 / 修改时间 104 / 锁 28）。
constexpr std::array<float, 5> kEntryColumnWidths{0.0F, 92.0F, 92.0F, 104.0F, 28.0F};

[[nodiscard]] auto format_size(const EntryInfo &entry) -> std::string;
[[nodiscard]] auto format_packed(const EntryInfo &entry) -> std::string;
[[nodiscard]] auto format_modified(std::int64_t epoch_seconds) -> std::string;

/// @brief 条目行的列单元：类型图标 + 名称 + 大小 + 压缩后 + 时间 + 锁标记（06 §行规格）。
/// @param entry 条目快照。
/// @param variant 次色（压缩后/时间列用，随主题明暗切换）。
/// @param warning 警示色（锁标记；`au::Icon` 只收静态色，故按当前明暗档取值）。
/// @return 单元节点，交给 `EntryDragRow` 或 `entry_row` 组装。
[[nodiscard]] auto entry_row_cells(const EntryInfo &entry,
                                   au::ReadOnlyState<au::Color> variant,
                                   au::Color warning)
    -> std::vector<au::Node> {
  std::vector<au::Node> children;
  children.reserve(kEntryColumnWidths.size() + 1);
  auto glyph = au::Row({icon_node(entry.directory ? "folder" : "file", 16.0F)});
  glyph.set_modifier(au::Modifier{}.width(24.0F));
  children.emplace_back(std::move(glyph));

  au::Text name(au::TextProps()
                    .set_content(entry.directory ? entry.name + "/" : entry.name)
                    .set_font_size(13.0F)
                    .set_max_lines(1));
  name.set_overflow(au::TextOverflow::Ellipsis);
  name.set_modifier(au::Modifier{}.expand());
  children.emplace_back(std::move(name));

  // 大小列主色 13pt、压缩后与时间列次色 12pt；两个数字列右对齐（设计稿 .c2/.c3），
  // 右侧留 8dp 免得数字贴到下一列。
  const std::array<std::string, 3> values{format_size(entry), format_packed(entry),
                                          format_modified(entry.modified)};
  const std::array<float, 3> widths{92.0F, 92.0F, 104.0F};
  for (std::size_t i = 0; i < values.size(); ++i) {
    auto props = au::TextProps().set_content(values[i]).set_max_lines(1);
    if (i == 0) {
      props.set_font_size(13.0F).set_text_align(au::TextAlign::Right);
    } else {
      props.set_font_size(12.0F).set_color(variant);
      if (i == 1) {
        props.set_text_align(au::TextAlign::Right);
      }
    }
    au::Text cell(props);
    const auto trailing = i < 2 ? 8.0F : 0.0F;
    cell.set_modifier(au::Modifier{}.width(widths[i]).padding(
        au::EdgeInsets{.left = 0.0F, .top = 0.0F, .right = trailing, .bottom = 0.0F}));
    children.emplace_back(std::move(cell));
  }
  auto lock_row = au::Row({});
  if (entry.encrypted) {
    auto lock_glyph = au::Icon(std::string{"lock"});
    lock_glyph.set_size(12.0F);
    lock_glyph.set_color(warning);
    lock_glyph.set_modifier(au::Modifier{}.width(12.0F).height(12.0F));
    lock_row = au::Row({au::Node{std::move(lock_glyph)}});
    lock_row.set_main_axis_alignment(au::MainAxisAlignment::Center);
  }
  lock_row.set_main_axis_size(au::MainAxisSize::Max);
  lock_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  lock_row.set_modifier(au::Modifier{}.width(28.0F));
  children.emplace_back(std::move(lock_row));
  return children;
}

/// @brief 条目行（无交互的占位/空行）。
/// @param variant 次色（同 `entry_row_cells`）。
/// @param warning 警示色。
/// @return 行节点。
[[nodiscard]] auto entry_row(const EntryInfo &entry,
                             au::ReadOnlyState<au::Color> variant,
                             au::Color warning) -> au::Node {
  au::Row row(entry_row_cells(entry, variant, warning));
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_main_axis_size(au::MainAxisSize::Max);
  row.set_modifier(au::Modifier{}.height(32.0F).padding(au::EdgeInsets{
      .left = 8.0F, .top = 0.0F, .right = 8.0F, .bottom = 0.0F}));
  return au::Node{std::move(row)};
}

/// @brief 字节数的人类可读形式（B / KB / MB / GB / TB，一位小数）。
[[nodiscard]] auto format_bytes(std::uint64_t size) -> std::string {
  constexpr double kKb = 1024.0;
  constexpr double kMb = kKb * 1024.0;
  constexpr double kGb = kMb * 1024.0;
  constexpr double kTb = kGb * 1024.0;
  const double bytes = static_cast<double>(size);
  char text[32];
  if (bytes >= kTb) {
    std::snprintf(text, sizeof(text), "%.1f TB", bytes / kTb);
  } else if (bytes >= kGb) {
    std::snprintf(text, sizeof(text), "%.1f GB", bytes / kGb);
  } else if (bytes >= kMb) {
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

/// @brief 拖出物化目录：进程级一个暂存目录，退出时整棵删除。
/// @return 暂存目录的 UTF-8 路径（已创建）。
[[nodiscard]] auto staging_directory() -> std::string {
  static std::string cached;
  if (cached.empty()) {
    std::error_code ec;
    fs::path root = fs::temp_directory_path(ec);
    if (ec) {
      root = fs::current_path(ec);
    }
    fs::path staging = root / "AuroraZip-drag";
    fs::create_directories(staging, ec);
    cached = az::io::to_utf8(staging);
  }
  return cached;
}

/// @brief 本地路径 → `file://` URI（供 `text/uri-list` 载荷）。
/// @param utf8_path UTF-8 绝对路径（Windows 允许反斜杠）。
/// @return 百分号编码的 URI；非 ASCII 与保留字符逐个转义。
[[nodiscard]] auto to_file_uri(const std::string &utf8_path) -> std::string {
  std::string out = "file:///";
  for (const char raw : utf8_path) {
    const unsigned char byte = static_cast<unsigned char>(raw);
    if (raw == '\\' || raw == '/') {
      out.push_back('/');
    } else if ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
               (byte >= '0' && byte <= '9') || raw == '-' || raw == '_' ||
               raw == '.' || raw == '~' || raw == ':') {
      out.push_back(raw);
    } else {
      static const char kHex[] = "0123456789ABCDEF";
      out.push_back('%');
      out.push_back(kHex[byte >> 4]);
      out.push_back(kHex[byte & 0x0FU]);
    }
  }
  return out;
}

/// @brief 预览任务产物：一次解压 + 解码/读文本的结果。
struct PreviewPayload {
  bool ok = false;
  bool is_image = false;
  au::Image image{};
  std::string text;
};

/// @brief 清空预览卡并推进代际，让在途任务回填时自动作废。
void clear_preview(AppState &state) {
  ++state.preview.generation;
  state.preview.last_key.clear();
  state.preview.show_image.set(false);
  state.preview.show_text.set(false);
  state.preview.show_placeholder.set(true);
  if (state.preview.image) {
    state.preview.image->set_bitmap(au::Image{});
  }
  if (state.preview.text) {
    state.preview.text->set_content(au::LocalizedString{});
  }
}

/// @brief 选中条目后按扩展名异步准备预览（T5.12，FR-GUI-06）。
///
/// 解压到会话级临时目录、图片解码/文本读取都在 worker；主线程只换内容与标志。
/// 同一「档案 + 条目下标」不重复触发；迟到的旧任务按代际丢弃。
void request_preview(AppState &state) {
  if (state.preview.image == nullptr || !state.entries || state.selection.empty()) {
    clear_preview(state);
    return;
  }
  const std::uint32_t index = state.selection.front();
  if (index >= state.entries->size()) {
    clear_preview(state);
    return;
  }
  const EntryInfo &entry = (*state.entries)[index];
  if (entry.directory) {
    clear_preview(state);
    return;
  }
  const auto kind = preview_kind_for(entry.name);
  if (kind == PreviewKind::None) {
    clear_preview(state);
    return;
  }
  constexpr std::uint64_t kMaxImageBytes = 32ULL * 1024ULL * 1024ULL;
  constexpr std::uint64_t kMaxTextBytes = 256ULL * 1024ULL;
  if ((kind == PreviewKind::Image && entry.size > kMaxImageBytes) ||
      (kind == PreviewKind::Text && entry.size > kMaxTextBytes)) {
    clear_preview(state);
    return;
  }

  const std::string key = state.archive.get() + "\n" + std::to_string(index);
  if (key == state.preview.last_key) {
    return;
  }
  state.preview.last_key = key;
  const std::uint64_t generation = ++state.preview.generation;
  state.preview.show_image.set(false);
  state.preview.show_text.set(false);
  state.preview.show_placeholder.set(true);

  if (state.preview.temp_root.empty()) {
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec);
    if (ec) {
      return;
    }
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    state.preview.temp_root =
        az::io::to_utf8(base / ("AuroraZip-preview-" + std::to_string(stamp)));
    fs::create_directories(az::io::to_path(state.preview.temp_root), ec);
    if (ec) {
      state.preview.temp_root.clear();
      return;
    }
  }

  const std::string out_dir =
      az::io::to_utf8(az::io::to_path(state.preview.temp_root) / ("g" + std::to_string(generation)));
  auto archive = state.archive.get();
  auto secret = state.archive_secret;
  const std::string entry_name = entry.name;
  auto task = au::async([archive, out_dir, entry_name, kind, secret]() {
    auto payload = std::make_shared<PreviewPayload>();
    const auto extracted = extract_entries(archive, out_dir, {entry_name}, secret.get());
    if (!extracted.ok) {
      return payload;
    }
    const fs::path file = az::io::to_path(out_dir) / az::io::to_path(entry_name);
    if (kind == PreviewKind::Image) {
      auto decoded = au::Image::load(az::io::to_utf8(file));
      if (!decoded) {
        return payload;
      }
      payload->image = std::move(decoded.value());
      payload->is_image = true;
      payload->ok = true;
      return payload;
    }
    std::ifstream input(file, std::ios::binary);
    if (!input) {
      return payload;
    }
    std::vector<std::uint8_t> bytes;
    bytes.resize(64 * 1024);
    input.read(reinterpret_cast<char *>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(input.gcount()));
    payload->text = preview_text_from_bytes(bytes);
    payload->ok = true;
    return payload;
  });
  task.then([&state, generation](
                const au::Result<std::shared_ptr<PreviewPayload>> &result) {
    if (generation != state.preview.generation) {
      return;  // 选择已变，旧预览作废
    }
    const auto payload = result ? result.value() : nullptr;
    if (!payload || !payload->ok) {
      state.preview.show_image.set(false);
      state.preview.show_text.set(false);
      state.preview.show_placeholder.set(true);
      return;
    }
    if (payload->is_image) {
      state.preview.image->set_bitmap(std::move(payload->image));
      state.preview.show_text.set(false);
      state.preview.show_image.set(true);
      state.preview.show_placeholder.set(false);
      return;
    }
    state.preview.text->set_content(au::LocalizedString{std::move(payload->text)});
    state.preview.show_image.set(false);
    state.preview.show_text.set(true);
    state.preview.show_placeholder.set(false);
  });
}

/// @brief 选中集合变化后按同一排列重建行（不重排）。
/// @param state Root state。
void refresh_selection(AppState &state) {
  if (state.entry_list == nullptr || state.last_order.empty()) {
    return;
  }
  state.selection_version.set(state.selection_version.get() + 1);
  apply_entry_order(state, state.last_order);
  request_preview(state);
}

/// @brief 一行条目：点击选中、越阈拖出（03-gui.md §4「拖出=选中条目」）。
///
/// 拖出把选中集合交给 `az_archive_extract` 物化到进程暂存目录，再以
/// `text/uri-list` 交给 OS 会话：源侧只声明文件路径，落放由资源管理器完成（aurora
/// 的 Win32 桥把 uri-list 折成 `CF_HDROP`）。物化在 `provide` 内同步完成——这条通道
/// 由 OS 在落放时索取，选择集越大等待越久，属已登记的拖出限制（03-gui.md §4 / AI-012）。
class EntryDragRow : public au::Row {
 public:
  /// @brief 构造。
  /// @param kids 列单元。
  /// @param state Root state（读取选中集合与当前档案）。
  /// @param source_index 本行在 `AppState::entries` 中的下标。
  EntryDragRow(std::vector<au::Node> kids, AppState &state,
               std::uint32_t source_index)
      : au::Row(std::move(kids)), state_(&state), index_(source_index) {
    set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    set_main_axis_size(au::MainAxisSize::Max);
    // 挂一个空 clickable：命中链由「自身可点击」进入本行，落点查询与指针事件才会
    // 落到行上（单元格 Text 不再成为命中目标）。选择逻辑在自己的 on_pointer_event 里。
    set_modifier(au::Modifier{}.height(32.0F).padding(au::EdgeInsets{
        .left = 8.0F, .top = 0.0F, .right = 8.0F, .bottom = 0.0F}).clickable([] {}));
  }

  /// @brief 选中态（整行铺 `primary_container`，与设计稿的行底一致）。
  /// @param selected 选中为 true。
  auto set_selected(bool selected) -> void {
    selected_ = selected;
    mark_needs_paint();
  }

  /// @brief 悬停重绘（悬停铺 `roles.hover`）。
  auto on_hover_change(bool entered) -> void override {
    au::Row::on_hover_change(entered);
    mark_needs_paint();
  }

  /// @brief 行底：选中 → primary_container，悬停 → hover 叠色，圆角 8。
  auto on_paint(au::Painter &p, const au::Rect &bounds,
                const au::BuildContext &ctx) -> void override {
    const auto &roles = au::inherit_theme(ctx).roles;
    // 设计稿 `.rows{padding:0 8px}`：行底左右内缩 8，圆角才可见（行内容仍满宽排版）。
    auto inset = bounds;
    inset.origin.x += 8.0F;
    inset.size.width -= 16.0F;
    if (inset.size.width > 0.0F) {
      if (selected_) {
        p.fill_rounded_rect(inset, 8.0F, roles.primary_container);
      } else if (hovered()) {
        p.fill_rounded_rect(inset, 8.0F, roles.hover);
      }
    }
    au::Row::on_paint(p, bounds, ctx);
  }

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "EntryDragRow";
  }

  /// @brief 读屏角色：表格行按列表项暴露。
  /// @return `AccessibilityRole::ListItem`。
  [[nodiscard]] auto accessibility_role() const -> au::AccessibilityRole override {
    return au::AccessibilityRole::ListItem;
  }

  /// @brief 读屏名：条目完整路径，随换表重建自动更新。
  /// @return 当前行条目名；下标越界时为空串。
  [[nodiscard]] auto accessibility_label() const -> std::string override {
    if (state_ == nullptr || state_->entries == nullptr ||
        index_ >= state_->entries->size()) {
      return std::string{};
    }
    return (*state_->entries)[index_].name;
  }

  /// @brief 读屏状态：选中位映射到 `selected`。
  /// @return 含选中位的状态集。
  [[nodiscard]] auto accessibility_state() const -> au::AccessibilityState override {
    auto state = au::Row::accessibility_state();
    state.selected = selected_;
    return state;
  }

  /// @brief Enter/Space 先到本行：用键盘完成与点击相同的选择。
  /// @return 恒为 true。
  [[nodiscard]] auto wants_activation_keys() const -> bool override { return true; }

  /// @brief 键盘选择：Enter/Space 按单选语义选中本行。
  /// @param e 键盘事件。
  auto on_key_event(au::KeyEvent &e) -> void override {
    if (e.action == au::KeyAction::Down &&
        (e.key == static_cast<int>(au::KeyCode::Enter) ||
         e.key == static_cast<int>(au::KeyCode::Space))) {
      select_(au::ModifierKey::None);
      e.is_handled = true;
      return;
    }
    au::Row::on_key_event(e);
  }

  /// @brief 指针：按下记录原点，越 4dp 阈值发起系统拖出，抬指无位移则选中。
  auto on_pointer_event(au::MouseEvent &e) -> void override {
    au::Row::on_pointer_event(e);
    if (e.action == au::MouseAction::Press) {
      press_origin_ = e.position;
      armed_ = true;
      dragged_ = false;
      return;
    }
    if (e.action == au::MouseAction::Move) {
      if (!armed_) {
        return;
      }
      const float dx = std::abs(e.position.x - press_origin_.x);
      const float dy = std::abs(e.position.y - press_origin_.y);
      if (dx + dy > 4.0F) {
        armed_ = false;
        dragged_ = true;
        (void)begin_system_drag();
      }
      return;
    }
    if (e.action == au::MouseAction::Release) {
      if (armed_ && !dragged_) {
        select_(e.modifiers);
      }
      armed_ = false;
    }
  }

  /// @brief 拖入接受：本行也作为落点（文件拖到条目上即压缩）。
  [[nodiscard]] auto accepts_system_drag() const -> bool override { return true; }

  /// @brief 询问态：清单里带 `text/uri-list` 就按复制接受。
  [[nodiscard]] auto query_system_drag_accept(const std::vector<std::string> &formats)
      -> au::DragAction override {
    for (const auto &format : formats) {
      if (format == au::AURORA_MIME_URI_LIST) {
        return au::DragAction::Copy;
      }
    }
    return au::DragAction::None;
  }

  /// @brief 落点：文件拖进来即压缩（与条目区背景同一处理）。
  auto on_system_drop(au::SystemDropEvent &e) -> void override {
    forward_drop(e, *state_);
  }

  /// @brief 拖出要约：格式是 URI 清单，落放时物化选中条目。
  [[nodiscard]] auto on_provide_drag() -> std::optional<au::DragOffer> override {
    auto *state = state_;
    if (!state->archive_loaded || state->entries == nullptr) {
      return std::nullopt;
    }
    std::vector<std::uint32_t> indices = state->selection;
    if (std::find(indices.begin(), indices.end(), index_) == indices.end()) {
      indices.assign(1, index_);
    }
    std::vector<std::string> names;
    for (const std::uint32_t index : indices) {
      if (index < state->entries->size()) {
        names.push_back((*state->entries)[index].name);
      }
    }
    if (names.empty()) {
      return std::nullopt;
    }
    auto archive = state->archive.get();
    auto secret = state->archive_secret;
    auto staging = staging_directory();
    // aurora-issue: AI-012 —— 桥只认 uri-list→CF_HDROP，没有虚拟文件/延迟渲染，
    // 所以落放前必须先把条目物化到暂存目录；provide 在 UI 线程同步执行。
    return au::DragOffer{
        .formats = {std::string{au::AURORA_MIME_URI_LIST}},
        .provide = [archive, secret, staging,
                    names](const std::string &mime) -> au::Result<std::vector<std::uint8_t>> {
          if (mime != au::AURORA_MIME_URI_LIST) {
            return std::vector<std::uint8_t>{};
          }
          auto staged = azgui::extract_entries(archive, staging, names, secret.get());
          if (!staged.ok) {
            return au::make_error(au::ErrorCode::SystemDragReadFailed, "drag-out: " + staged.error);
          }
          std::string text;
          for (const auto &name : names) {
            if (!text.empty()) {
              text.append("\r\n");
            }
            text.append(to_file_uri(staging + "/" + name));
          }
          return std::vector<std::uint8_t>(text.begin(), text.end());
        },
        .default_action = au::DragAction::Copy,
    };
  }

  /// @brief 拖出终态：把结局写到状态行（失败/取消可分辨）。
  auto on_system_drag_end(au::SystemDragOutcome outcome, au::DragAction action) -> void override {
    (void)action;
    auto *state = state_;
    switch (outcome) {
    case au::SystemDragOutcome::Succeeded:
      state->status.set(tr_text(az::msg::ui::status::drag_out_ok()));
      break;
    case au::SystemDragOutcome::Cancelled:
      state->status.set(tr_text(az::msg::ui::status::drag_cancelled()));
      break;
    case au::SystemDragOutcome::Rejected:
      state->status.set(tr_text(az::msg::ui::status::drag_refused()));
      break;
    case au::SystemDragOutcome::Failed:
      state->status.set(tr_text(az::msg::ui::status::drag_failed()));
      break;
    }
  }

 private:
  /// @brief 选中本行：Ctrl 切换成员，Shift 从锚点连选，其余单选（03-gui.md §4 选择集）。
  void select_(au::ModifierKey modifiers) {
    auto *state = state_;
    auto &selected = state->selection;
    const auto mask = static_cast<std::uint8_t>(modifiers);
    const bool additive = (mask & static_cast<std::uint8_t>(au::ModifierKey::Control)) != 0;
    const bool range = (mask & static_cast<std::uint8_t>(au::ModifierKey::Shift)) != 0;
    auto it = std::find(selected.begin(), selected.end(), index_);
    if (range && state->anchor_valid) {
      // 连选按「可见顺序」铺开：锚点与当前行在 last_order 里的区间整段入选。
      const auto &order = state->last_order;
      auto from = std::find(order.begin(), order.end(), state->anchor);
      auto to = std::find(order.begin(), order.end(), index_);
      if (from != order.end() && to != order.end()) {
        if (from > to) {
          std::swap(from, to);
        }
        selected.assign(from, std::next(to));
      } else {
        selected.assign(1, index_);
        state->anchor = index_;
      }
    } else if (additive) {
      if (it != selected.end()) {
        selected.erase(it);
      } else {
        selected.push_back(index_);
      }
      state->anchor = index_;
      state->anchor_valid = true;
    } else {
      selected.assign(1, index_);
      state->anchor = index_;
      state->anchor_valid = true;
    }
    refresh_selection(*state);
  }

  AppState *state_;
  std::uint32_t index_;
  au::Point press_origin_{};
  bool armed_ = false;
  bool dragged_ = false;
  bool selected_ = false;
};

/// @brief 把一份下标排列装进虚拟列表（只换 builder，不复制条目）。
void apply_entry_order(AppState &state, std::vector<std::uint32_t> order) {
  auto source = state.entries;
  const int count = static_cast<int>(order.size());
  state.visible_entries.set(count);
  std::uint64_t bytes = 0;
  for (const std::uint32_t index : order) {
    if (source && index < source->size()) {
      const EntryInfo &entry = (*source)[index];
      if (!entry.directory) {
        bytes += entry.size;
      }
    }
  }
  state.visible_bytes.set(bytes);
  if (!state.entry_list) {
    return;
  }
  state.last_order = order;
  state.entry_list->set_count(count);
  state.entry_list->set_item_builder(
      [&state, source, order = std::move(order)](int index) -> au::Node {
        if (!source || index < 0 ||
            static_cast<std::size_t>(index) >= order.size() ||
            order[static_cast<std::size_t>(index)] >= source->size()) {
          return entry_row(EntryInfo{}, variant_color(state), warning_color(state).get());
        }
        const std::uint32_t source_index = order[static_cast<std::size_t>(index)];
        auto row = std::make_shared<EntryDragRow>(
            entry_row_cells((*source)[static_cast<std::size_t>(source_index)],
                            variant_color(state), warning_color(state).get()),
            state, source_index);
        row->set_selected(
            std::find(state.selection.begin(), state.selection.end(), source_index) !=
            state.selection.end());
        return au::Node{std::move(row)};
      });
  state.entry_list->invalidate_items();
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
      state.status.set(tr_text(az::msg::ui::status::search_failed()));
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

/// @brief 扩展名是否属于本产品可读的容器（拖入分流用）。
/// @param path 本地路径（UTF-8）。
/// @return 常规文件且扩展名命中格式表时为 true。
[[nodiscard]] auto looks_like_archive(const std::string &path) -> bool {
  std::error_code ec;
  if (!fs::is_regular_file(az::io::to_path(path), ec) || ec) {
    return false;
  }
  std::string extension = az::io::to_utf8(az::io::to_path(path).extension());
  std::transform(extension.begin(), extension.end(), extension.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  static const std::array<const char *, 16> kExtensions{".zip", ".zipx", ".7z", ".tar",  ".gz",  ".tgz",
                                                        ".xz",  ".txz",  ".zst", ".bz2", ".cab", ".iso",
                                                        ".rpm", ".deb",  ".001", ".lzma"};
  return std::any_of(kExtensions.begin(), kExtensions.end(),
                     [&extension](const char *known) { return extension == known; });
}

/// @brief 打开一份档案：后台读条目，回主线程换列表（03-gui.md §3）。
/// @param state Root state。
/// @param path 档案路径（UTF-8）。
void open_archive(AppState &state, const std::string &path) {
  // 匿名使用统计（T7.4，FR-DEP-06）：仅事件标识，路径与文件内容不离开本进程。
  (void)az::diagnostics::record_usage(state.diag_usage_log, "archive.open");
  state.archive.set(path);
  state.load_error.set(std::string{});
  state.load_error_code.set(0);
  state.status.set(tr_text(az::msg::ui::status::reading(path_name(path))));
  auto secret = state.archive_secret;
  auto task = au::async([path, secret]() { return list_archive(path, secret.get()); });
  task.then([&state, path](const au::Result<ArchiveListResult> &outcome) {
    if (!outcome) {
      state.load_error.set("internal");
      state.status.set(tr_text(az::msg::ui::status::read_failed(path_name(path))));
      return;
    }
    const ArchiveListResult &listed = outcome.value();
    if (listed.error.empty()) {
      state.load_error.set(std::string{});
      state.load_error_code.set(0);
    } else {
      state.load_error.set(listed.error);
      state.load_error_code.set(listed.code);
    }
    auto holder = std::make_shared<std::vector<EntryInfo>>();
    if (listed.error.empty()) {
      *holder = listed.entries;
    }
    state.entries = holder;
    state.archive_meta = listed.has_meta ? listed.meta : azgui::ArchiveMetaSnapshot{};
    state.meta_version.set(state.meta_version.get() + 1);
    state.selection.clear();
    state.anchor_valid = false;
    state.selection_version.set(state.selection_version.get() + 1);
    request_preview(state);
    state.archive_loaded = listed.error.empty();
    if (listed.error.empty()) {
      record_recent(state, path);
      state.status.set(tr_text(az::msg::ui::status::entries(
        static_cast<std::int64_t>(holder->size()), path_name(path))));
    } else {
      // 详细原因在条目区错误块按错误码本地化；状态栏只给一句可读的失败提示。
      state.status.set(tr_text(az::msg::ui::status::read_failed(path_name(path))));
    }
    refresh_entries_async(state);
  });
}

/// @brief 拖入落点：档案 → 打开；其余 → 压缩向导预填（03-gui.md §4）。
/// @param state Root state。
/// @param paths 拖入的本地路径。
void handle_dropped_paths(AppState &state, std::vector<std::string> paths) {
  if (paths.empty()) {
    state.status.set(tr_text(az::msg::ui::status::drop_empty()));
    return;
  }
  if (paths.size() == 1 && looks_like_archive(paths.front())) {
    open_archive(state, paths.front());
    return;
  }
  open_compress_wizard(state, std::move(paths));
}

void forward_drop(au::SystemDropEvent &e, AppState &state) {
  if (e.phase != au::SystemDropPhase::Drop || !e.payload) {
    return;
  }
  e.is_handled = true;
  auto *target_state = &state;
  e.files_async([target_state](au::Result<std::vector<std::string>> files) {
    if (!files) {
      target_state->status.set(tr_text(az::msg::ui::status::drop_unreadable()));
      return;
    }
    handle_dropped_paths(*target_state, files.value());
  });
}

/// @brief 表头单元：可点击切排序，当前列显示方向。
[[nodiscard]] auto header_cell(AppState &state, au::LocalizedString label,
                               EntryColumn column, float width, bool expand,
                               au::TextAlign align = au::TextAlign::Left)
    -> au::Node {
  au::Text cell;
  cell.set_content(au::computed([label, column, sort_column = state.sort_column,
                                 ascending = state.sort_ascending,
                                 locale_revision = g_locale_revision] {
    (void)locale_revision.get();  // 语言切档：重算已解析的表头文本
    std::string text = tr_text(label);
    if (sort_column.get() == column) {
      text += ascending.get() ? " ^" : " v";
    }
    return au::LocalizedString{std::move(text)};
  }));
  cell.set_font_size(12.0F);
  cell.set_font_weight(au::FontWeight::Medium);
  cell.set_color(variant_color(state));
  cell.set_text_align(align);
  auto content = au::Row({au::Node{std::move(cell)}});
  content.set_main_axis_size(au::MainAxisSize::Max);
  content.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  if (!expand && align == au::TextAlign::Right) {
    content.set_modifier(au::Modifier{}.padding(
        au::EdgeInsets{.right = 8.0F}));
  }
  // 表头进 Tab 链：ClickSurface 提供 Button 角色 + Enter/Space 激活，
  // 外观仍是无底文字，悬停才叠色（按列对齐与方向标记需要任意内容，故不用 au::Button）。
  ClickSurface button(au::Node{std::move(content)}, 28.0F, 6.0F);
  button.set_a11y_label(label);
  button.set_modifier(expand ? au::Modifier{}.expand().height(28.0F)
                             : au::Modifier{}.width(width).height(28.0F));
  button.set_on_click([&state, column] { toggle_entry_sort(state, column); });
  return au::Node{std::move(button)};
}

/// @brief 骨架阶段的压测条目：仅 `AURORAZIP_GUI_STRESS=100000` 时合成，
/// 用于 10 万条目滚动/搜索的手工验收（上限 20 万，避免误用拖垮机器）。
///
/// 正常启动返回空表：条目来自真实档案（`open_archive` 经 `az_archive_list` 读入），
/// 没有打开档案时列表为空。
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
  return {};
}

/// @brief 条目区虚拟列表：列表背景本身也是拖入落点（03-gui.md §4 空态 on_drop）。
///
/// 拖放派发只交给命中目标、不上冒泡，所以接受面必须落在真正被命中的控件上：行由
/// `EntryDragRow` 接受，行下的空白由本类接受，两者都转 `forward_drop`。
class EntryList : public au::LazyList {
 public:
  /// @brief 构造：32dp 行高，空 builder 先占位。
  /// @param state Root state（落点处理读取它）。
  explicit EntryList(AppState &state)
      : au::LazyList(0,
                     [&state](int) -> au::Node {
                       return entry_row(EntryInfo{}, variant_color(state),
                                        warning_color(state).get());
                     },
                     32.0F),
        state_(&state) {}

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override { return "EntryList"; }

  /// @brief 读屏角色：虚拟列表按 List 暴露，行是 ListItem。
  /// @return `AccessibilityRole::List`。
  [[nodiscard]] auto accessibility_role() const -> au::AccessibilityRole override {
    return au::AccessibilityRole::List;
  }

  /// @brief 拖入接受。
  [[nodiscard]] auto accepts_system_drag() const -> bool override { return true; }

  /// @brief 询问态：清单里带 `text/uri-list` 就按复制接受。
  [[nodiscard]] auto query_system_drag_accept(const std::vector<std::string> &formats)
      -> au::DragAction override {
    for (const auto &format : formats) {
      if (format == au::AURORA_MIME_URI_LIST) {
        return au::DragAction::Copy;
      }
    }
    return au::DragAction::None;
  }

  /// @brief 落点：交给拖入状态机（档案 → 打开，其余 → 压缩向导）。
  auto on_system_drop(au::SystemDropEvent &e) -> void override { forward_drop(e, *state_); }

 private:
  AppState *state_;
};

/// @brief 容器格式的展示名（空串表示未知）。
[[nodiscard]] auto format_label(int code) -> std::string {
  switch (static_cast<az::format::Format>(code)) {
    case az::format::Format::Zip:
      return "ZIP";
    case az::format::Format::SevenZip:
      return "7z";
    case az::format::Format::Tar:
      return "TAR";
    case az::format::Format::Gzip:
      return "gzip";
    case az::format::Format::BZip2:
      return "bzip2";
    case az::format::Format::Xz:
      return "xz";
    case az::format::Format::Zstd:
      return "zstd";
    case az::format::Format::Lz4:
      return "lz4";
    case az::format::Format::Brotli:
      return "brotli";
    case az::format::Format::Cab:
      return "CAB";
    case az::format::Format::Iso:
      return "ISO";
    case az::format::Format::Wim:
      return "WIM";
    case az::format::Format::Esd:
      return "ESD";
    case az::format::Format::Chm:
      return "CHM";
    case az::format::Format::Vhd:
      return "VHD";
    case az::format::Format::Rar4:
      return "RAR4";
    case az::format::Format::Rar5:
      return "RAR5";
    case az::format::Format::Rpm:
      return "RPM";
    case az::format::Format::Deb:
      return "DEB";
    case az::format::Format::Cpio:
      return "CPIO";
    case az::format::Format::Ar:
      return "AR";
    case az::format::Format::Unknown:
    default:
      return {};
  }
}

/// @brief 打开失败的错误标题（按引擎错误码分类，未知码落通用文案）。
[[nodiscard]] auto load_error_title(int code) -> au::LocalizedString {
  switch (static_cast<az::AzErrorCode>(code)) {
    case az::AzErrorCode::CryptoHeadEncrypted:
    case az::AzErrorCode::CryptoWrongPassword:
      return az::msg::ui::list::error_title_password();
    case az::AzErrorCode::FormatCorrupt:
    case az::AzErrorCode::FormatCorruptPartial:
      return az::msg::ui::list::error_title_corrupt();
    case az::AzErrorCode::FormatUnsupported:
      return az::msg::ui::list::error_title_unsupported();
    case az::AzErrorCode::IoVolumeMissing:
      return az::msg::ui::list::error_title_volume();
    default:
      return az::msg::ui::list::error_title_generic();
  }
}

/// @brief 打开失败的修复建议（与标题同源的分类）。
[[nodiscard]] auto load_error_body(int code) -> au::LocalizedString {
  switch (static_cast<az::AzErrorCode>(code)) {
    case az::AzErrorCode::CryptoHeadEncrypted:
    case az::AzErrorCode::CryptoWrongPassword:
      return az::msg::ui::list::error_body_password();
    case az::AzErrorCode::FormatCorrupt:
    case az::AzErrorCode::FormatCorruptPartial:
      return az::msg::ui::list::error_body_corrupt();
    case az::AzErrorCode::FormatUnsupported:
      return az::msg::ui::list::error_body_unsupported();
    case az::AzErrorCode::IoVolumeMissing:
      return az::msg::ui::list::error_body_volume();
    default:
      return az::msg::ui::list::error_body_generic();
  }
}

/// @brief 构建条目区：可排序表头 + LazyList 虚拟列表（03-gui.md §3）。
/// @param state Root state（搜索/排序结果写回列表与计数）。
/// @return 条目区节点。
[[nodiscard]] auto build_entry_view(AppState &state) -> au::Node {
  if (!state.entries) {
    auto holder = std::make_shared<std::vector<EntryInfo>>(make_sample_entries());
    state.entries = holder;
  }

  auto list = std::make_shared<EntryList>(state);
  // LazyList 不设 expand：外层承载盒吃满剩余高度并给它约束；列表自身是
  // relayout boundary（构造里 set_relayout_boundary(true)），换内容只需
  // invalidate_items()，窗口按 dirty boundary 局部重排。
  state.entry_list = list;
  // 首屏同步算一次：此时主循环尚未在岗，不能用 au::async。
  apply_entry_order(state,
                    build_entry_order(*state.entries, current_query(state)));

  // 表头：与条目行同一内边距节奏（外侧 8 + 行内 8 = 16），数字列右对齐。
  auto blank = au::Row({});
  blank.set_modifier(au::Modifier{}.width(24.0F));
  auto header = au::Row({
      header_cell(state, az::msg::ui::list::name(), EntryColumn::Name, 0.0F, true),
      header_cell(state, az::msg::ui::list::size(), EntryColumn::Size, 92.0F, false,
                  au::TextAlign::Right),
      header_cell(state, az::msg::ui::list::packed(), EntryColumn::Packed, 92.0F, false,
                  au::TextAlign::Right),
      header_cell(state, az::msg::ui::list::modified(), EntryColumn::Modified, 104.0F, false),
      au::Node{std::move(blank)},
  });
  header.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  header.set_modifier(au::Modifier{}.height(32.0F).padding(au::EdgeInsets{
      .left = 16.0F, .top = 0.0F, .right = 16.0F, .bottom = 0.0F}));

  ThemedPanel list_holder(au::Node{state.entry_list},
                          ThemedPanel::Role::Surface);
  list_holder.set_modifier(au::Modifier{}.expand());

  // 列表页脚：卡片式（圆角 10、container 底），左侧条目计数与总量、右侧拖出提示。
  auto footer_count =
      au::Text(au::TextProps()
                   .set_content(au::computed([count = state.visible_entries,
                                              bytes = state.visible_bytes] {
                     (void)azgui::g_locale_revision.get();
                     return tr_now(az::msg::ui::list::footer(
                         static_cast<std::int64_t>(count.get()),
                         format_bytes(bytes.get())));
                   }))
                   .set_font_size(12.0F)
                   .set_color(variant_color(state)));
  auto footer_hint =
      au::Text(au::TextProps()
                   .set_content(az::msg::ui::list::drag_hint())
                   .set_font_size(12.0F)
                   .set_color(variant_color(state)));
  auto footer_row = au::Row({au::Node{std::move(footer_count)},
                             au::Node{au::Spacer()},
                             au::Node{std::move(footer_hint)}});
  footer_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  footer_row.set_main_axis_size(au::MainAxisSize::Max);
  footer_row.set_modifier(au::Modifier{}.height(30.0F).padding(au::EdgeInsets{
      .left = 16.0F, .top = 0.0F, .right = 16.0F, .bottom = 0.0F}));

  // 空态提示：没开档案时告诉用户「拖文件进来压缩 / 拖档案进来浏览」，这也正是
  // 条目区落点接受面（EntryList）的位置。打开失败时改由上方错误块说明，不再重复。
  auto empty_hint = au::Text(au::TextProps()
                                 .set_content(au::computed([count = state.visible_entries,
                                                            archive = state.archive,
                                                            error = state.load_error] {
                                   if (count.get() > 0 || !error.get().empty()) {
                                     return au::LocalizedString{};
                                   }
                                   return au::LocalizedString{
                                       archive.get().empty()
                                           ? az::msg::ui::list::empty_open()
                                           : az::msg::ui::list::empty_filter()};
                                 }))
                                 .set_font_size(13.0F));
  empty_hint.set_text_align(au::TextAlign::Center);
  empty_hint.set_modifier(au::Modifier{}.padding(au::EdgeInsets{.left = 0.0F, .top = 16.0F, .right = 0.0F, .bottom = 16.0F}));

  // 错误态：损坏 / 缺密码 / 不支持格式 / 缺分卷等给出标题 + 修复建议，占位文案不再抢戏。
  auto error_title = au::Text(au::TextProps()
                                  .set_content(au::computed([code = state.load_error_code] {
                                    return load_error_title(code.get());
                                  }))
                                  .set_font_size(14.0F));
  error_title.set_font_weight(au::FontWeight::SemiBold);
  auto error_body = au::Text(au::TextProps()
                                 .set_content(au::computed([code = state.load_error_code] {
                                   return load_error_body(code.get());
                                 }))
                                 .set_font_size(12.0F)
                                 .set_max_lines(3));
  error_body.set_text_align(au::TextAlign::Center);
  auto error_icon = icon_node("warning", 28.0F);
  auto error_column = au::Column({au::Node{std::move(error_icon)},
                                  au::Node{std::move(error_title)},
                                  au::Node{std::move(error_body)}});
  error_column.set_gap(8.0F);
  error_column.set_main_axis_size(au::MainAxisSize::Min);
  error_column.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  auto error_row = au::Row({au::Node{std::move(error_column)}});
  error_row.set_main_axis_size(au::MainAxisSize::Max);
  error_row.set_main_axis_alignment(au::MainAxisAlignment::Center);
  error_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  error_row.set_modifier(au::Modifier{}.height(140.0F));
  auto error_visible = au::computed([error = state.load_error] {
    return !error.get().empty();
  });
  auto error_block = au::Show(error_visible, au::Node{std::move(error_row)});

  auto column = au::Column({au::Node{std::move(header)}, au::Node{std::move(error_block)},
                            au::Node{std::move(empty_hint)},
                            au::Node{std::move(list_holder)},
                            au::Node{std::move(footer_row)}});
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 6.0F, .top = 6.0F, .right = 6.0F, .bottom = 6.0F}));
  return au::Node{std::move(column)};
}

/// @brief 构建详情面板：预览卡 + 属性键值（03-gui.md §2 DetailsPane）。
///
/// 值绑定 `selection_version`：选择集合或档案变化后重算，不依赖重建整棵树。
/// @param state Root state（选中集合与条目快照）。
/// @return 详情面板节点。
[[nodiscard]] auto build_details_pane(AppState &state) -> au::Node {
  const auto selected = [&state]() -> const EntryInfo * {
    if (!state.entries || state.selection.empty()) {
      return nullptr;
    }
    const std::uint32_t index = state.selection.front();
    if (index >= state.entries->size()) {
      return nullptr;
    }
    return &(*state.entries)[index];
  };

  auto heading = au::Text(au::TextProps()
                              .set_content(az::msg::ui::details::title())
                              .set_font_size(13.0F));
  heading.set_font_weight(au::FontWeight::SemiBold);
  auto heading_row =
      au::Row({au::Node{std::move(heading)},
               icon_button("star", az::msg::ui::details::favorite(),
                           [&state] { toggle_favorite(state); })});
  heading_row.set_main_axis_size(au::MainAxisSize::Max);
  heading_row.set_main_axis_alignment(au::MainAxisAlignment::SpaceBetween);
  heading_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);

  // 预览卡：160dp 高、圆角 12、container_high 底。占位态是类型图标 +
  // “暂无预览”；选中可预览条目后由异步任务把 ImageView / Text 换到前台。
  auto centered = [](au::Node child) {
    auto row = au::Row({std::move(child)});
    row.set_main_axis_size(au::MainAxisSize::Max);
    row.set_main_axis_alignment(au::MainAxisAlignment::Center);
    return au::Node{std::move(row)};
  };
  auto preview_body = au::Column({centered(icon_node("image", 32.0F)),
                                  centered(label_node(az::msg::ui::details::no_preview(), 11.0F))});
  preview_body.set_gap(8.0F);
  preview_body.set_main_axis_size(au::MainAxisSize::Min);
  preview_body.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  auto preview_center = au::Column({au::Node{std::move(preview_body)}});
  preview_center.set_main_axis_alignment(au::MainAxisAlignment::Center);
  preview_center.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  preview_center.set_modifier(au::Modifier{}.expand());

  auto preview_image = std::make_shared<au::ImageView>();
  preview_image->set_modifier(au::Modifier{}.expand());
  auto preview_text = std::make_shared<au::Text>(
      au::TextProps().set_content(au::LocalizedString{}).set_font_size(11.0F));
  preview_text->set_overflow(au::TextOverflow::Ellipsis);
  preview_text->set_max_lines(9);
  preview_text->set_modifier(
      au::Modifier{}.expand().padding(au::EdgeInsets{10.0F}));
  state.preview.image = preview_image;
  state.preview.text = preview_text;

  auto preview_cards = au::Stack(
      {au::Show(state.preview.show_image, au::Node{preview_image}),
       au::Show(state.preview.show_text, au::Node{preview_text}),
       au::Show(state.preview.show_placeholder, au::Node{std::move(preview_center)})});
  preview_cards.set_modifier(au::Modifier{}.expand());
  ThemedPanel preview(au::Node{std::move(preview_cards)},
                      ThemedPanel::Role::ContainerHigh, 12.0F);
  preview.set_modifier(au::Modifier{}.height(160.0F));

  auto name = au::Text(au::TextProps()
                           .set_content(au::computed([version = state.selection_version,
                                                      archive = state.archive, selected] {
                             (void)version.get();
                             if (const EntryInfo *entry = selected()) {
                               return au::LocalizedString{entry->name};
                             }
                             return au::LocalizedString{archive.get().empty()
                                                            ? az::msg::ui::details::no_archive()
                                                            : path_name(archive.get())};
                           }))
                           .set_font_size(13.0F));
  name.set_font_weight(au::FontWeight::SemiBold);
  name.set_overflow(au::TextOverflow::Ellipsis);
  name.set_max_lines(2);

  const auto kv = [](au::LocalizedString key,
                     au::ReadOnlyState<au::LocalizedString> value) -> au::Node {
    auto key_text = au::Text(au::TextProps()
                                 .set_content(std::move(key))
                                 .set_font_size(12.0F));
    key_text.set_modifier(au::Modifier{}.width(84.0F));
    auto value_text = au::Text(au::TextProps().set_content(value).set_font_size(12.0F));
    value_text.set_overflow(au::TextOverflow::Ellipsis);
    value_text.set_max_lines(1);
    value_text.set_modifier(au::Modifier{}.expand());
    auto row = au::Row({au::Node{std::move(key_text)}, au::Node{std::move(value_text)}});
    row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    row.set_modifier(au::Modifier{}.height(22.0F));
    return au::Node{std::move(row)};
  };

  const auto value_for = [&state, selected](
                             std::function<std::string(const EntryInfo &)> formatter,
                             std::function<std::string(const std::string &)> archive_formatter)
      -> au::ReadOnlyState<au::LocalizedString> {
    return au::computed([version = state.selection_version, meta = state.meta_version, selected, formatter,
                         archive_formatter, archive = state.archive] {
      (void)version.get();
      (void)meta.get();
      if (const EntryInfo *entry = selected()) {
        if (!formatter) {
          return entry->directory ? az::msg::ui::details::type_folder()
                                  : az::msg::ui::details::type_file();
        }
        return au::LocalizedString{formatter(*entry)};
      }
      // 未选中条目时退到档案级属性（设计稿的详情面板在空选中下也显示内容）。
      if (archive.get().empty()) {
        return au::LocalizedString{"--"};
      }
      if (!archive_formatter) {
        return az::msg::ui::details::type_archive();
      }
      return au::LocalizedString{archive_formatter(archive.get())};
    });
  };

  const auto archive_size = [&state](const std::string &path) -> std::string {
    if (state.archive_meta.total_size >= 0) {
      return format_bytes(static_cast<std::uint64_t>(state.archive_meta.total_size));
    }
    std::error_code ec;
    const auto bytes = fs::file_size(path, ec);
    return ec ? std::string{"--"} : format_bytes(bytes);
  };
  const auto archive_modified = [](const std::string &path) -> std::string {
    std::error_code ec;
    const auto stamp = fs::last_write_time(path, ec);
    if (ec) {
      return "--";
    }
    const auto epoch = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::clock_cast<std::chrono::system_clock>(stamp)
                               .time_since_epoch())
                           .count();
    return format_modified(static_cast<std::int64_t>(epoch));
  };

  auto format_row = kv(
      az::msg::ui::details::format(),
      au::computed([version = state.meta_version, &state]() -> au::LocalizedString {
        (void)version.get();
        const auto label = format_label(state.archive_meta.format);
        return au::LocalizedString{label.empty() ? "--" : label};
      }));
  auto entries_row = kv(
      az::msg::ui::details::entries(),
      au::computed([version = state.meta_version, &state]() -> au::LocalizedString {
        (void)version.get();
        if (state.archive.get().empty()) {
          return au::LocalizedString{"--"};
        }
        return au::LocalizedString{std::to_string(state.entries->size())};
      }));

  auto archive_comment = au::Text(
      au::TextProps()
          .set_content(au::computed([version = state.meta_version, &state]() -> au::LocalizedString {
            (void)version.get();
            return au::LocalizedString{state.archive_meta.comment};
          }))
          .set_font_size(11.0F));
  archive_comment.set_max_lines(4);
  archive_comment.set_overflow(au::TextOverflow::Ellipsis);
  auto comment_label = au::Text(au::TextProps()
                                    .set_content(az::msg::ui::details::comment())
                                    .set_font_size(12.0F));
  auto comment_body = au::Column({au::Node{std::move(comment_label)},
                                  au::Node{std::move(archive_comment)}});
  comment_body.set_gap(2.0F);
  comment_body.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  auto comment_block = au::Show(
      au::computed([version = state.meta_version, &state] {
        (void)version.get();
        return !state.archive_meta.comment.empty();
      }),
      au::Node{std::move(comment_body)});

  auto encrypted = kv(az::msg::ui::details::encrypted(),
                      au::computed([version = state.selection_version, selected] {
    (void)version.get();
    const EntryInfo *entry = selected();
    return entry != nullptr && entry->encrypted ? az::msg::ui::details::yes()
                                                : az::msg::ui::details::no();
  }));

  auto column = au::Column({au::Node{std::move(heading_row)},
                            au::Node{std::move(preview)},
                            au::Node{std::move(name)},
                            kv(az::msg::ui::details::size(),
                               value_for(format_size, archive_size)),
                            kv(az::msg::ui::details::packed(),
                               value_for(format_packed,
                                         [&state](const std::string &) {
                                           return state.archive_meta.packed_size >= 0
                                                      ? format_bytes(static_cast<std::uint64_t>(
                                                           state.archive_meta.packed_size))
                                                     : std::string{"--"};
                                         })),
                            kv(az::msg::ui::details::modified(),
                               value_for([](const EntryInfo &entry) {
                                 return format_modified(entry.modified);
                               },
                                         archive_modified)),
                            kv(az::msg::ui::details::type(),
                               value_for(nullptr, nullptr)),
                            std::move(format_row),
                            std::move(entries_row),
                            au::Node{std::move(comment_block)},
                            std::move(encrypted)});
  column.set_gap(10.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.padding(18.0F).expand());
  ThemedPanel panel(au::Node{std::move(column)},
                    ThemedPanel::Role::SurfaceContainerLow);
  panel.set_modifier(au::Modifier{}.width(288.0F));
  return au::Node{std::move(panel)};
}

/// @brief Build one 44dp task row bound to the row's reactive slots.
/// @param state Root state (for button callbacks).
/// @param row Fixed row slot.
/// @return Row node.
[[nodiscard]] auto build_task_row(AppState &state, TaskRowView &row)
    -> au::Node {
  auto title = au::Text(
      au::TextProps()
          .set_content(au::computed([title = row.title] {
            return au::LocalizedString{title.get()};
          }))
          .set_font_size(12.0F));
  auto meta = au::Text(au::TextProps()
                           .set_content(au::computed([meta = row.meta] {
                             return au::LocalizedString{meta.get()};
                           }))
                           .set_font_size(11.0F));

  auto progress =
      au::ProgressIndicator{au::ReadOnlyState<double>{row.fraction}};
  progress.set_thickness(4.0F);
  progress.set_corner_radius(2.0F);
  progress.set_modifier(au::Modifier{}.height(4.0F).expand());
  auto progress_node = au::Node{std::move(progress)};

  auto info = au::Column(
      {au::Node{std::move(title)}, au::Node{std::move(meta)}, progress_node});
  info.set_gap(2.0F);
  info.set_main_axis_size(au::MainAxisSize::Min);
  info.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  info.set_modifier(au::Modifier{}.expand());
  auto info_node = au::Node{std::move(info)};

  auto pause = au::Button(au::ButtonProps().set_label(
      au::computed([paused = row.paused]() -> au::LocalizedString {
        return paused.get() ? az::msg::ui::dock::resume() : az::msg::ui::dock::pause();
      })));
  pause.set_on_click([&state, &row] { task_toggle_pause(state, row.entry_id); });
  pause.set_modifier(au::Modifier{}.width(64.0F).height(28.0F));
  auto pause_node = au::Node{std::move(pause)};

  auto cancel = au::Button(std::string{"X"});
  cancel.set_on_click([&state, &row] { task_cancel(state, row.entry_id); });
  cancel.set_modifier(au::Modifier{}.width(32.0F).height(28.0F));
  auto cancel_node = au::Node{std::move(cancel)};
  row.pause_button = static_cast<au::Button *>(&pause_node.widget());
  row.cancel_button = static_cast<au::Button *>(&cancel_node.widget());

  auto report = au::Button(
      au::ButtonProps().set_label(au::computed([text = row.report_text] {
        return au::LocalizedString{text.get()};
      })));
  report.set_on_click([&state, &row] {
    auto entry = find_task(state.tasks, row.entry_id);
    if (entry != nullptr) {
      const std::string name = state.archive.get().empty()
                                   ? entry->title
                                   : path_name(state.archive.get());
      open_error_report(state, name, entry->failures);
    }
  });
  report.set_modifier(au::Modifier{}.width(112.0F).height(28.0F));
  auto report_node = au::Node{std::move(report)};
  auto report_show = au::Show(row.report_visible, report_node);

  auto row_widget = au::Row(
      {info_node, au::Node{std::move(report_show)}, pause_node, cancel_node});
  row_widget.set_gap(6.0F);
  row_widget.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row_widget.set_modifier(au::Modifier{}.height(44.0F).padding(au::EdgeInsets{
      .left = 6.0F, .top = 0.0F, .right = 6.0F, .bottom = 0.0F}));
  auto show = au::Show(row.visible, au::Node{std::move(row_widget)});
  auto row_node = au::Node{std::move(show)};
  row.container = &row_node.widget();
  return row_node;
}

/// @brief 构建任务中心条：真正的队列/进度/暂停/取消（T5.5 FR-GUI-05）。
/// @param state Root state。
/// @return 任务条节点。
[[nodiscard]] auto build_task_dock(AppState &state) -> au::Node {
  auto heading = au::Text(
      au::TextProps()
          .set_content(au::computed([active = state.tasks.active,
                                     queued = state.tasks.queued] {
            return tr_now(az::msg::ui::dock::title(
                std::to_string(active.get()), std::to_string(queued.get())));
          }))
          .set_font_size(12.0F));

  auto expand = text_button(az::msg::ui::dock::expand());
  expand.set_on_click([&state] {
    state.tasks.expanded.set(true);
    apply_task_dock_layout(state);
    // Dialog 自行压宿主权威焦点作用域（AI-010 已由 aurora 0444f773 修复）。
    if (auto *dialog = state.tasks.dialog; dialog != nullptr) {
      dialog->show();
    }
  });
  auto expand_node = au::Node{std::move(expand)};
  expand_node.widget().set_modifier(au::Modifier{}.height(28.0F).width(76.0F));

  auto clear = text_button(az::msg::ui::tasks::clear_done());
  clear.set_on_click([&state] { clear_finished_tasks(state); });
  clear.set_modifier(au::Modifier{}.height(28.0F).width(88.0F));
  auto clear_node = au::Node{std::move(clear)};

  auto header = au::Row({au::Node{std::move(heading)}, au::Node{au::Spacer()},
                         std::move(expand_node), std::move(clear_node)});
  header.set_gap(8.0F);
  header.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  header.set_modifier(au::Modifier{}.height(40.0F).padding(au::EdgeInsets{
      .left = 12.0F, .top = 0.0F, .right = 12.0F, .bottom = 0.0F}));

  std::vector<au::Node> children;
  children.push_back(au::Node{std::move(header)});
  for (auto &row : state.tasks.rows) {
    children.push_back(build_task_row(state, row));
  }
  auto column = au::Column(std::move(children));
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);

  ThemedPanel card(au::Node{std::move(column)},
                   ThemedPanel::Role::SurfaceContainerLow, 14.0F);
  card.set_modifier(au::Modifier{}.expand().height(128.0F));
  auto card_node = au::Node{std::move(card)};
  state.tasks.dock_card = &card_node.widget();
  auto outer = au::Row({std::move(card_node)});
  outer.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  outer.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 12.0F, .top = 0.0F, .right = 12.0F, .bottom = 10.0F}));
  return au::Node{au::Show(state.tasks.dock_visible, au::Node{std::move(outer)})};
}

/// @brief Build the expanded task-centre window (UI_DESIGN #s-tasks).
/// @param state Root state.
/// @return Window content node.
[[nodiscard]] auto build_task_center(AppState &state) -> au::Node {
  auto title = au::Text(
      au::TextProps().set_content(az::msg::ui::tasks::title()).set_font_size(16.0F));
  auto count = au::Text(
      au::TextProps()
          .set_content(au::computed([submitted = state.tasks.submitted] {
            return tr_now(az::msg::ui::tasks::today(std::to_string(submitted.get())));
          }))
          .set_font_size(12.0F));
  auto close = au::Button(std::string{"X"});
  close.set_modifier(au::Modifier{}.width(32.0F).height(28.0F));
  close.set_on_click([&state] {
    state.tasks.expanded.set(false);
    // Dialog 自行解析宿主权威 FocusManager（AI-010 已由 aurora 0444f773 修复）。
    if (auto *dialog = state.tasks.dialog; dialog != nullptr) {
      dialog->close();
    }
  });
  auto title_row = au::Row({au::Node{std::move(title)}, au::Node{au::Spacer()},
                            au::Node{std::move(count)},
                            au::Node{std::move(close)}});
  title_row.set_gap(10.0F);
  title_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  title_row.set_modifier(au::Modifier{}.height(38.0F));

  auto cancel_all = text_button(az::msg::ui::tasks::cancel_all());
  cancel_all.set_modifier(au::Modifier{}.height(28.0F).width(96.0F));
  cancel_all.set_on_click([&state] { cancel_all_tasks(state); });
  auto clear = text_button(az::msg::ui::tasks::clear_done());
  clear.set_modifier(au::Modifier{}.height(28.0F).width(96.0F));
  clear.set_on_click([&state] { clear_finished_tasks(state); });
  auto tools = au::Row({au::Node{au::Text(
                            au::TextProps()
                                .set_content(az::msg::ui::tasks::all())
                                .set_font_size(12.0F))},
                        au::Node{au::Spacer()}, au::Node{std::move(cancel_all)},
                        au::Node{std::move(clear)}});
  tools.set_gap(8.0F);
  tools.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  tools.set_modifier(au::Modifier{}.height(40.0F));

  std::vector<au::Node> children;
  children.push_back(au::Node{std::move(title_row)});
  children.push_back(au::Node{std::move(tools)});
  for (auto &row : state.tasks.full_rows) {
    children.push_back(build_task_row(state, row));
  }
  auto column = au::Column(std::move(children));
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 20.0F, .top = 18.0F, .right = 20.0F, .bottom = 18.0F}));
  ThemedPanel panel(au::Node{std::move(column)}, ThemedPanel::Role::Surface, 20.0F);
  panel.set_modifier(au::Modifier{}.width(860.0F).height(580.0F));
  return au::Node{std::move(panel)};
}

/// @brief 构建状态栏：状态文本 + 选中摘要 + 磁盘余量 + 编码（03-gui.md §2 StatusBar）。
/// @param state Root state。
/// @return 状态栏节点。
[[nodiscard]] auto build_status_bar(AppState &state) -> au::Node {
  auto summary =
      au::Text(au::TextProps()
                   .set_content(au::computed([version = state.selection_version,
                                              &state] {
                     (void)version.get();
                     if (state.selection.empty() || !state.entries) {
                       return au::LocalizedString{};
                     }
                     std::uint64_t bytes = 0;
                     for (const std::uint32_t index : state.selection) {
                       if (index < state.entries->size() &&
                           !(*state.entries)[index].directory) {
                         bytes += (*state.entries)[index].size;
                       }
                     }
                     return tr_now(az::msg::ui::status::selected(
                         std::to_string(state.selection.size()),
                         format_bytes(bytes)));
                   }))
                   .set_font_size(11.0F));

  auto disk_text = au::Text(au::TextProps()
                                .set_content(au::computed([archive = state.archive] {
                                  (void)azgui::g_locale_revision.get();
                                  std::error_code ec;
                                  const std::string path = archive.get();
                                  const fs::path target =
                                      path.empty() ? fs::current_path(ec)
                                                   : az::io::to_path(path).parent_path();
                                  const fs::space_info space = fs::space(target, ec);
                                  if (ec) {
                                    return au::LocalizedString{};
                                  }
                                  return tr_now(az::msg::ui::status::free(
                                      format_bytes(space.available)));
                                }))
                                .set_font_size(11.0F));
  // UTF-8 是编码标识，不是句子，保持字面量。
  auto encoding =
      au::Text(au::TextProps().set_content(std::string{"UTF-8"}).set_font_size(11.0F));
  auto bar = bar_node({status_label(state), flexible_gap(),
                       au::Node{std::move(summary)}, au::Node{std::move(disk_text)},
                       au::Node{std::move(encoding)}},
                      34.0F, 16.0F, 14.0F);
  return bar;
}

/// @brief Close-with-tasks confirmation content (T5.1 three-way folded to two
/// real choices: cancel tasks and close, or stay).
[[nodiscard]] auto build_close_confirm(AppState &state) -> au::Node {
  auto title = au::Text(au::TextProps()
                            .set_content(az::msg::ui::close::title())
                            .set_font_size(16.0F));
  auto body = au::Text(au::TextProps()
                           .set_content(az::msg::ui::close::body())
                           .set_font_size(12.0F));
  auto cancel = text_button(az::msg::ui::close::confirm());
  cancel.set_on_click([&state] {
    state.close_when_idle = true;
    cancel_all_tasks(state);
    // Dialog 自行解析宿主权威 FocusManager（AI-010 已由 aurora 0444f773 修复）。
    if (auto *dialog = state.close_dialog; dialog != nullptr) {
      dialog->close();
    }
  });
  auto stay = text_button(az::msg::ui::close::stay());
  stay.set_on_click([&state] {
    if (auto *dialog = state.close_dialog; dialog != nullptr) {
      dialog->close();
    }
  });
  auto buttons = au::Row({au::Node{au::Spacer()}, au::Node{std::move(stay)},
                          au::Node{std::move(cancel)}});
  buttons.set_gap(8.0F);
  buttons.set_cross_axis_alignment(au::CrossAxisAlignment::Center);

  auto column = au::Column({au::Node{std::move(title)}, au::Node{std::move(body)},
                            au::Node{std::move(buttons)}});
  column.set_gap(12.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.width(460.0F).padding(au::EdgeInsets{
      .left = 24.0F, .top = 20.0F, .right = 24.0F, .bottom = 18.0F}));
  return au::Node{std::move(column)};
}

#ifdef _WIN32
/// @brief Enable SE_SHUTDOWN_NAME for the current process; failure is reported by the caller.
auto enable_shutdown_privilege() -> bool {
  HANDLE token = nullptr;
  if (::OpenProcessToken(::GetCurrentProcess(),
                         TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) == FALSE) {
    return false;
  }
  LUID luid{};
  if (::LookupPrivilegeValueW(nullptr, L"SeShutdownPrivilege", &luid) == FALSE) {
    ::CloseHandle(token);
    return false;
  }
  TOKEN_PRIVILEGES privileges{};
  privileges.PrivilegeCount = 1;
  privileges.Privileges[0].Luid = luid;
  privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  const BOOL adjusted =
      ::AdjustTokenPrivileges(token, FALSE, &privileges, sizeof(privileges), nullptr, nullptr);
  ::CloseHandle(token);
  return adjusted != FALSE && ::GetLastError() == ERROR_SUCCESS;
}
#endif

/// @brief Run one post-task action after the user confirms it (FR-CMP-14).
/// @param state Root state (status line and window close).
/// @param action `none` / `shutdown` / `sleep` / `exit`.
void run_post_action(AppState &state, const std::string &action) {
  if (action == "exit") {
    if (state.app != nullptr) {
      state.app->close_window(state.close_window_id);
    }
    return;
  }
#ifdef _WIN32
  if (action == "sleep") {
    if (::SetSuspendState(FALSE, FALSE, FALSE) == FALSE) {
      state.status.set(tr_text(az::msg::ui::post::failed()));
    }
    return;
  }
  if (action == "shutdown") {
    if (!enable_shutdown_privilege() ||
        ::ExitWindowsEx(EWX_SHUTDOWN | EWX_FORCEIFHUNG,
                        SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER |
                            SHTDN_REASON_FLAG_PLANNED) == FALSE) {
      state.status.set(tr_text(az::msg::ui::post::failed()));
    }
    return;
  }
#else
  (void)action;
  state.status.set(tr_text(az::msg::ui::post::failed()));
#endif
}

/// @brief Localized label for one post-task action.
auto post_action_label(const std::string &action) -> au::LocalizedString {
  if (action == "shutdown") {
    return az::msg::ui::post::shutdown();
  }
  if (action == "sleep") {
    return az::msg::ui::post::sleep();
  }
  return az::msg::ui::post::exit();
}

/// @brief Confirmation content for a finished task's post-action (FR-CMP-14).
[[nodiscard]] auto build_post_confirm(AppState &state) -> au::Node {
  auto title = au::Text(au::TextProps()
                            .set_content(az::msg::ui::post::title())
                            .set_font_size(16.0F));
  auto body = au::Text(
      au::TextProps()
          .set_content(az::msg::ui::post::body(
              tr_text(post_action_label(state.post_action_pending))))
          .set_font_size(12.0F));
  auto cancel = text_button(az::msg::ui::post::cancel());
  cancel.set_on_click([&state] {
    if (auto *dialog = state.post_dialog; dialog != nullptr) {
      dialog->close();
    }
  });
  auto run = text_button(az::msg::ui::post::run());
  run.set_on_click([&state] {
    const std::string action = state.post_action_pending;
    if (auto *dialog = state.post_dialog; dialog != nullptr) {
      dialog->close();
    }
    run_post_action(state, action);
  });
  auto buttons = au::Row({au::Node{au::Spacer()}, au::Node{std::move(cancel)},
                          au::Node{std::move(run)}});
  buttons.set_gap(8.0F);
  buttons.set_cross_axis_alignment(au::CrossAxisAlignment::Center);

  auto column = au::Column({au::Node{std::move(title)}, au::Node{std::move(body)},
                            au::Node{std::move(buttons)}});
  column.set_gap(12.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.width(420.0F).padding(au::EdgeInsets{
      .left = 24.0F, .top = 20.0F, .right = 24.0F, .bottom = 18.0F}));
  return au::Node{std::move(column)};
}

/// @brief Show the post-task confirmation once, right after a task succeeds.
void maybe_prompt_post_action(AppState &state, TaskEntry &entry) {
  if (entry.post_prompted || entry.post_action.empty() ||
      entry.post_action == "none") {
    return;
  }
  entry.post_prompted = true;
  state.post_action_pending = entry.post_action;
  if (state.post_dialog != nullptr) {
    state.post_dialog->set_content(build_post_confirm(state));
    state.post_dialog->show();
  }
}

/// @brief Unix seconds -> local `YYYY-MM-DD` for the conflict comparison.
[[nodiscard]] auto format_mtime(std::uint64_t seconds) -> std::string {  if (seconds == 0) {
    return tr_text(az::msg::ui::tasks::unknown_time());
  }
  std::time_t stamp = static_cast<std::time_t>(seconds);
  std::tm local{};
#ifdef _WIN32
  if (localtime_s(&local, &stamp) != 0) {
    return tr_text(az::msg::ui::tasks::unknown_time());
  }
#else
  if (localtime_r(&stamp, &local) == nullptr) {
    return tr_text(az::msg::ui::tasks::unknown_time());
  }
#endif
  char text[16] = {};
  std::strftime(text, sizeof(text), "%Y-%m-%d", &local);
  return text;
}

/// @brief Small comparison card for one side of a name conflict.
[[nodiscard]] auto conflict_card(au::LocalizedString heading,
                                 const std::string &name, std::uint64_t mtime,
                                 const std::string &relative) -> au::Node {
  auto title = au::Text(
      au::TextProps().set_content(std::move(heading)).set_font_size(11.0F));
  auto file = au::Text(au::TextProps().set_content(name).set_font_size(13.0F));
  auto meta = au::Text(au::TextProps()
                           .set_content(format_mtime(mtime) + " · " + relative)
                           .set_font_size(11.0F));
  auto column = au::Column({au::Node{std::move(title)}, au::Node{std::move(file)},
                            au::Node{std::move(meta)}});
  column.set_gap(4.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 12.0F, .top = 10.0F, .right = 12.0F, .bottom = 10.0F}));
  ThemedPanel panel(au::Node{std::move(column)},
                    ThemedPanel::Role::SurfaceContainerLow, 10.0F);
  return au::Node{std::move(panel)};
}

/// @brief 密码强度分档的本地化名称（UI_DESIGN #wizard 第 3 页）。
/// @param level 档位。
/// @return 当前区域下的档位词；Empty 返回空串。
[[nodiscard]] auto strength_level_text(az::security::Strength level) -> std::string {
  switch (level) {
  case az::security::Strength::VeryWeak:
    return tr_text(az::msg::ui::security::level_very_weak());
  case az::security::Strength::Weak:
    return tr_text(az::msg::ui::security::level_weak());
  case az::security::Strength::Fair:
    return tr_text(az::msg::ui::security::level_fair());
  case az::security::Strength::Strong:
    return tr_text(az::msg::ui::security::level_strong());
  case az::security::Strength::VeryStrong:
    return tr_text(az::msg::ui::security::level_very_strong());
  case az::security::Strength::Empty:
    break;
  }
  return {};
}

/// @brief 强度条 4 段的填充数与颜色（UI_DESIGN `.str` 三色档）。
struct StrengthPaint {
  int filled = 0;
  au::Color color;
};

/// @brief 档位 → 填充段数与颜色。
/// @param level 档位。
/// @param danger 危险色（`error` 角色）。
/// @param warn 警示色（扩展令牌）。
/// @param good 成功色（扩展令牌）。
/// @return 填充段数（0..4）与填充色。
[[nodiscard]] auto strength_paint(az::security::Strength level, const au::Color &danger,
                                  const au::Color &warn, const au::Color &good)
    -> StrengthPaint {
  switch (level) {
  case az::security::Strength::VeryWeak:
    return {1, danger};
  case az::security::Strength::Weak:
    return {2, danger};
  case az::security::Strength::Fair:
    return {3, warn};
  case az::security::Strength::Strong:
    return {3, good};
  case az::security::Strength::VeryStrong:
    return {4, good};
  case az::security::Strength::Empty:
    break;
  }
  return {0, danger};
}

/// @brief 密码强度指示（4 段 3dp 条 + 一行提示），随输入实时重算。
///
/// 判定在 GUI 侧完成（`az::security::assess` 是纯函数，不进引擎，也不改变密码生命周期）；
/// 提示文案与条色只表达建议，不阻断提交（FR-SEC-04 只要求「指示分级准确」）。
/// @param state Root state（明暗档取色）。
/// @param value 当前密码文本（响应式）。
/// @return 强度条 + 提示行的列节点。
[[nodiscard]] auto strength_meter(AppState &state,
                                  au::ReadOnlyState<std::string> value)
    -> au::Node {
  const auto roles = design_theme(state.scheme.get()).roles;
  const bool dark = state.scheme.get() == au::ColorScheme::Dark;
  const au::Color danger = roles.error;
  const au::Color warn = dark ? au::Color{251, 191, 36} : au::Color{217, 119, 6};
  const au::Color good = dark ? au::Color{74, 222, 128} : au::Color{22, 163, 74};
  const au::Color track = roles.surface_container_highest;

  constexpr std::array<az::security::Strength, 6> kBands = {
      az::security::Strength::Empty,   az::security::Strength::VeryWeak,
      az::security::Strength::Weak,    az::security::Strength::Fair,
      az::security::Strength::Strong,  az::security::Strength::VeryStrong};
  std::vector<au::Node> variants;
  variants.reserve(kBands.size());
  for (const auto band : kBands) {
    const StrengthPaint paint = strength_paint(band, danger, warn, good);
    std::vector<au::Node> bars;
    bars.reserve(4);
    for (int i = 0; i < 4; ++i) {
      au::Row bar({});
      bar.set_modifier(au::Modifier{}
                           .expand()
                           .height(3.0F)
                           .background(i < paint.filled ? paint.color : track, 2.0F));
      bars.push_back(au::Node{std::move(bar)});
    }
    au::Row row(std::move(bars));
    row.set_gap(4.0F);
    row.set_modifier(au::Modifier{}.height(3.0F));
    variants.push_back(au::Show(
        au::computed([value, band] {
          return az::security::assess(value.get()).level == band;
        }),
        au::Node{std::move(row)}));
  }
  au::Row meter(std::move(variants));
  meter.set_gap(4.0F);
  meter.set_cross_axis_alignment(au::CrossAxisAlignment::Center);

  auto hint = au::Text(au::TextProps().set_font_size(11.0F));
  hint.set_color(variant_color(state));
  hint.set_content(au::computed([value]() -> au::LocalizedString {
    const auto report = az::security::assess(value.get());
    if (report.level == az::security::Strength::Empty) {
      return az::msg::ui::security::strength_empty();
    }
    return az::msg::ui::security::strength(strength_level_text(report.level));
  }));

  auto column = au::Column({au::Node{std::move(meter)}, au::Node{std::move(hint)}});
  column.set_gap(2.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  return au::Node{std::move(column)};
}

/// @brief 风险条目确认层内容（定义在密码强度条之后）。
/// @param state Root state。
/// @return 面板节点。
[[nodiscard]] auto build_risky_gate(AppState &state) -> au::Node;

/// @brief 风险确认层的取消语义：撤掉待办与档案名；不关窗。
/// @param state Root state。
void reset_risky_gate(AppState &state) {
  auto &gate = state.risky;
  gate.open = false;
  gate.flagged.clear();
  gate.pending = az::JobSpec{};
  gate.archive.clear();
}

/// @brief 关闭风险条目确认层（不启动任务）。
/// @param state Root state。
void close_risky_gate(AppState &state) {
  reset_risky_gate(state);
  if (auto *dialog = state.risky.dialog; dialog != nullptr) {
    dialog->close();
  }
}

/// @brief 打开风险条目确认层（FR-SEC-08，05 §5）。
/// @param state Root state。
/// @param job 待提交的解压任务。
/// @param flagged 命中清单（已去重）。
void open_risky_gate(AppState &state, az::JobSpec job,
                     std::vector<std::string> flagged) {
  auto &gate = state.risky;
  gate.open = true;
  gate.pending = std::move(job);
  gate.archive = path_name(gate.pending.archive);
  gate.flagged = std::move(flagged);
  if (auto *dialog = gate.dialog; dialog != nullptr) {
    dialog->set_content(build_risky_gate(state));
    dialog->show();
  }
}

/// @brief 风险条目确认层的内容：标题 + 说明 + 命中列表 + 三选一动作。
/// @param state Root state。
/// @return 面板节点。
[[nodiscard]] auto build_risky_gate(AppState &state) -> au::Node {
  auto &gate = state.risky;
  auto title = au::Text(au::TextProps()
                            .set_content(az::msg::ui::risk::title())
                            .set_font_size(15.0F));
  title.set_font_weight(au::FontWeight::Medium);
  auto heading = au::Text(au::TextProps()
                              .set_content(au::LocalizedString{gate.archive})
                              .set_font_size(12.0F));
  heading.set_color(variant_color(state));

  auto body = au::Text(au::TextProps()
                           .set_content(az::msg::ui::risk::body(
                               static_cast<std::int64_t>(gate.flagged.size())))
                           .set_font_size(12.0F)
                           .set_soft_wrap(true));
  body.set_color(variant_color(state));

  // 命中清单：最多 6 行，其余折成「还有 N 个」（UI_DESIGN #s-errors 告警行形态）。
  constexpr std::size_t kMaxRows = 6;
  const std::size_t shown = std::min(gate.flagged.size(), kMaxRows);
  std::vector<au::Node> rows;
  rows.reserve(shown + 1);
  for (std::size_t i = 0; i < shown; ++i) {
    auto name = au::Text(au::TextProps()
                             .set_content(au::LocalizedString{gate.flagged[i]})
                             .set_font_size(12.0F)
                             .set_max_lines(1)
                             .set_overflow(au::TextOverflow::Ellipsis));
    name.set_color(warning_color(state));
    rows.push_back(au::Node{std::move(name)});
  }
  if (gate.flagged.size() > shown) {
    auto more = au::Text(au::TextProps()
                             .set_content(az::msg::ui::risk::more(
                                 static_cast<std::int64_t>(gate.flagged.size() - shown)))
                             .set_font_size(11.0F));
    more.set_color(variant_color(state));
    rows.push_back(au::Node{std::move(more)});
  }
  auto list = au::Column(std::move(rows));
  list.set_gap(4.0F);
  list.set_main_axis_size(au::MainAxisSize::Min);
  list.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);

  auto cancel = text_button(az::msg::ui::risk::cancel());
  cancel.set_on_click([&state] { close_risky_gate(state); });
  auto exclude = action_button(
      "trash", az::msg::ui::risk::exclude(), au::ButtonVariant::Tonal,
      [&state] {
        auto &gate = state.risky;
        az::JobSpec job = std::move(gate.pending);
        // 引擎侧的支持面是排除模式：条目名不含通配符时即精确匹配。
        for (const auto &name : gate.flagged) {
          job.exclude_patterns.push_back(name);
        }
        close_risky_gate(state);
        submit(job, state);
      });
  auto go = action_button(
      "archive_extract", az::msg::ui::risk::extract_anyway(),
      au::ButtonVariant::Filled, [&state] {
        auto &gate = state.risky;
        az::JobSpec job = std::move(gate.pending);
        close_risky_gate(state);
        submit(job, state);
      });

  auto footer = au::Row({au::Node{std::move(cancel)}, au::Node{au::Spacer()},
                         std::move(exclude), std::move(go)});
  footer.set_gap(8.0F);
  footer.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  footer.set_main_axis_size(au::MainAxisSize::Max);

  auto column = au::Column({au::Node{std::move(title)}, au::Node{std::move(heading)},
                            au::Node{std::move(body)}, au::Node{std::move(list)},
                            au::Node{std::move(footer)}});
  column.set_gap(10.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  // 定宽 + 随可见行数收紧高度：Modifier 必须落在内容根上（ThemedPanel 不消费尺寸修饰）。
  const float rows_height = 24.0F * static_cast<float>(shown) +
                            (gate.flagged.size() > shown ? 22.0F : 0.0F);
  column.set_modifier(au::Modifier{}
                          .width(460.0F)
                          .height(210.0F + rows_height)
                          .padding(au::EdgeInsets{
                              .left = 20.0F, .top = 18.0F, .right = 20.0F, .bottom = 16.0F}));
  ThemedPanel panel(au::Node{std::move(column)}, ThemedPanel::Role::Surface, 14.0F);
  return au::Node{std::move(panel)};
}

/// @brief 提交一次解压：先按设置扫描风险条目，命中时先问再跑（FR-SEC-08）。
/// @param state Root state。
/// @param job 已编译的解压任务。
void begin_extract(AppState &state, az::JobSpec job) {
  az::security::RiskyPolicy policy;
  policy.warn = state.settings.risk_warn;
  policy.extra = az::security::parse_extension_list(state.settings.risk_extra);
  policy.allowed = az::security::parse_extension_list(state.settings.risk_allowed);
  if (state.entries != nullptr) {
    std::vector<std::string> paths;
    paths.reserve(state.entries->size());
    for (const auto &entry : *state.entries) {
      if (!entry.directory) {
        paths.push_back(entry.name);
      }
    }
    auto hits = az::security::flagged(paths, policy);
    if (!hits.empty()) {
      open_risky_gate(state, std::move(job), std::move(hits));
      return;
    }
  }
  submit(job, state);
}

/// @brief 解压前可选病毒扫描；扫描失败/超时只提示，不阻断（FR-EXT-08）。
/// @param state Root state。
/// @param job 已编译的解压任务。
void request_extract(AppState &state, az::JobSpec job) {
  if (!state.settings.scan_before_extract || job.archive.empty()) {
    begin_extract(state, std::move(job));
    return;
  }
  const std::string archive = job.archive;
  state.status.set(tr_text(az::msg::ui::status::scanning()));
  auto task = au::async([archive]() { return az::tools::scan_file(archive); });
  task.then([&state, job](const au::Result<az::tools::ScanResult> &result) mutable {
    if (result) {
      const az::tools::ScanResult &scan = result.value();
      if (scan.verdict == az::tools::ScanVerdict::Threat) {
        state.status.set(tr_text(az::msg::ui::status::scan_threat()) + " " + scan.message);
      } else if (scan.verdict != az::tools::ScanVerdict::Clean) {
        state.status.set(tr_text(az::msg::ui::status::scan_warning()) + " " + scan.message);
      }
    } else {
      state.status.set(tr_text(az::msg::ui::status::scan_warning()) + " scanner task failed");
    }
    begin_extract(state, std::move(job));
  });
}

/// @brief Reverse-prompt actions (implemented below the dialog builder).
void submit_prompt_password(AppState &state);
void submit_prompt_overwrite(AppState &state);
void cancel_prompt_task(AppState &state);
void close_prompt_dialog(AppState &state);

/// @brief Reverse-prompt content, rebuilt for every Needs* event.
[[nodiscard]] auto build_prompt_content(AppState &state) -> au::Node {
  auto &prompt = state.prompts;
  const PromptNotice &notice = prompt.current;

  auto title = au::Text(
      au::TextProps()
          .set_content(notice.kind == AZ_EVENT_NEEDS_PASSWORD
                           ? az::msg::ui::prompt::input_password()
                           : az::msg::ui::prompt::file_exists())
          .set_font_size(16.0F));
  auto file_name = au::Text(
      au::TextProps().set_content(path_name(notice.item)).set_font_size(13.0F));
  auto detail = au::Text(
      au::TextProps()
          .set_content(notice.kind == AZ_EVENT_NEEDS_PASSWORD
                           ? au::LocalizedString{notice.message}
                           : az::msg::ui::prompt::conflict_count(1))
          .set_font_size(11.0F));

  std::vector<au::Node> children;
  children.push_back(au::Node{std::move(title)});
  children.push_back(au::Node{std::move(file_name)});
  children.push_back(au::Node{std::move(detail)});

  if (notice.kind == AZ_EVENT_NEEDS_PASSWORD) {
    auto password = au::TextInput(au::TextInputProps()
                                      .set_value(prompt.password)
                                      .set_obscure_text(true)
                                      .set_font_size(13.0F)
                                      .set_corner_radius(8.0F));
    password.set_modifier(au::Modifier{}.expand().height(38.0F));
    au::Node password_node{std::move(password)};
    prompt.focus_target = &password_node.widget();
    auto remember = au::Checkbox(prompt.remember);
    remember.set_modifier(au::Modifier{}.width(20.0F).height(20.0F));
    auto remember_label = au::Text(
        au::TextProps()
            .set_content(az::msg::ui::prompt::remember_session())
            .set_font_size(12.0F));
    auto remember_row =
        au::Row({au::Node{std::move(remember)}, au::Node{std::move(remember_label)}});
    remember_row.set_gap(8.0F);
    remember_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    auto security = au::Text(
        au::TextProps()
            .set_content(az::msg::ui::prompt::security_note())
            .set_font_size(11.0F));
    auto error = au::Text(au::TextProps()
                              .set_content(au::computed([&prompt] {
                                return au::LocalizedString{prompt.error.get()};
                              }))
                              .set_font_size(11.0F));
    children.push_back(au::Node{std::move(password_node)});
    children.push_back(strength_meter(state, prompt.password));
    children.push_back(au::Node{std::move(remember_row)});
    if (state.settings.remember_passwords) {
      auto store = au::Checkbox(prompt.store);
      store.set_modifier(au::Modifier{}.width(20.0F).height(20.0F));
      auto store_label = au::Text(au::TextProps()
                                      .set_content(az::msg::ui::prompt::remember_device())
                                      .set_font_size(12.0F));
      auto store_row =
          au::Row({au::Node{std::move(store)}, au::Node{std::move(store_label)}});
      store_row.set_gap(8.0F);
      store_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
      children.push_back(au::Node{std::move(store_row)});
    }
    children.push_back(au::Node{std::move(security)});
    children.push_back(au::Node{std::move(error)});
  } else {
    auto target = au::Text(au::TextProps()
                               .set_content(notice.target)
                               .set_font_size(11.0F)
                               .set_soft_wrap(true)
                               .set_max_lines(2)
                               .set_overflow(au::TextOverflow::Ellipsis));
    auto newer = tr_text(notice.existing_mtime >= notice.entry_mtime
                             ? az::msg::ui::prompt::newer()
                             : az::msg::ui::prompt::older());
    auto extracted_newer = tr_text(notice.entry_mtime >= notice.existing_mtime
                                       ? az::msg::ui::prompt::newer()
                                       : az::msg::ui::prompt::older());
    auto cards = au::Row(
        {conflict_card(az::msg::ui::prompt::current_file(), path_name(notice.item),
                       notice.existing_mtime, newer),
         au::Node{au::Text(au::TextProps()
                               .set_content(az::msg::ui::prompt::vs())
                               .set_font_size(11.0F))},
         conflict_card(az::msg::ui::prompt::from_archive(), path_name(notice.item),
                       notice.entry_mtime, extracted_newer)});
    cards.set_gap(10.0F);
    cards.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    // `RadioGroup` 只收 `std::string`（AI-018），故先把四条词条解析成当前区域文本。
    auto choices = au::RadioGroup(
        std::vector<std::string>{tr_text(az::msg::ui::prompt::keep_newer()),
                                 tr_text(az::msg::ui::prompt::replace_existing()),
                                 tr_text(az::msg::ui::prompt::skip_existing()),
                                 tr_text(az::msg::ui::prompt::rename_both())},
        prompt.overwrite_choice.get(), false);
    choices.set_on_change(
        [&prompt](int index) { prompt.overwrite_choice.set(index); });
    choices.set_row_height(30.0F);
    choices.set_font_size(12.0F);
    au::Node choices_node{std::move(choices)};
    prompt.focus_target = &choices_node.widget();
    auto apply = au::Checkbox(prompt.apply_to_all);
    apply.set_modifier(au::Modifier{}.width(20.0F).height(20.0F));
    auto apply_label = au::Text(
        au::TextProps()
            .set_content(az::msg::ui::prompt::conflict_apply_all())
            .set_font_size(12.0F));
    auto apply_row =
        au::Row({au::Node{std::move(apply)}, au::Node{std::move(apply_label)}});
    apply_row.set_gap(8.0F);
    apply_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    children.push_back(au::Node{std::move(target)});
    children.push_back(au::Node{std::move(cards)});
    children.push_back(au::Node{std::move(choices_node)});
    children.push_back(au::Node{std::move(apply_row)});
    auto error = au::Text(au::TextProps()
                              .set_content(au::computed([&prompt] {
                                return au::LocalizedString{prompt.error.get()};
                              }))
                              .set_font_size(11.0F));
    children.push_back(au::Node{std::move(error)});
  }

  auto cancel = text_button(az::msg::ui::prompt::cancel_task());
  cancel.set_on_click([&state] { cancel_prompt_task(state); });
  auto confirm = au::Button(au::ButtonProps().set_label(
      notice.kind == AZ_EVENT_NEEDS_PASSWORD ? az::msg::ui::common::ok()
                                             : az::msg::ui::common::proceed()));
  confirm.set_on_click([&state] {
    if (state.prompts.current.kind == AZ_EVENT_NEEDS_PASSWORD) {
      submit_prompt_password(state);
    } else {
      submit_prompt_overwrite(state);
    }
  });
  auto buttons = au::Row({au::Node{au::Spacer()}, au::Node{std::move(cancel)},
                          au::Node{std::move(confirm)}});
  buttons.set_gap(8.0F);
  buttons.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  children.push_back(au::Node{std::move(buttons)});

  auto column = au::Column(std::move(children));
  column.set_gap(10.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.expand().padding(au::EdgeInsets{
      .left = 24.0F, .top = 20.0F, .right = 24.0F, .bottom = 18.0F}));
  ThemedPanel panel(au::Node{std::move(column)}, ThemedPanel::Role::Surface, 16.0F);
  panel.set_modifier(
      au::Modifier{}.width(480.0F).height(notice.kind == AZ_EVENT_NEEDS_PASSWORD
                                                  ? 400.0F
                                                  : 680.0F));
  return au::Node{std::move(panel)};
}

/// @brief 清理密码提示层的会话状态（不关窗）；关窗由调用方决定。
/// @param state Root state。
void reset_prompt_dialog(AppState &state) {
  state.prompts.active = false;
  state.prompts.focus_target = nullptr;
  state.prompts.current = PromptNotice{};
  state.prompts.password.set(std::string{});
  state.prompts.error.set(std::string{});
}

/// @brief Close the prompt dialog without answering (main thread).
void close_prompt_dialog(AppState &state) {
  auto *dialog = state.prompts.dialog;
  if (dialog == nullptr || state.prompts.closing) {
    return;
  }
  state.prompts.closing = true;
  // Dialog 只弹自己压过的那一帧焦点作用域（AI-010 已由 aurora 0444f773 修复）。
  dialog->close();
  reset_prompt_dialog(state);
  state.prompts.closing = false;
}

/// @brief Answer the parked password prompt (main thread).
void submit_prompt_password(AppState &state) {
  auto &prompt = state.prompts;
  const std::string &text = prompt.password.get();
  const std::string typed = text;
  if (text.empty()) {
    prompt.error.set(tr_text(az::msg::ui::prompt::password_empty()));
    return;
  }
  if (!prompt.active) {
    return;
  }
  auto entry = find_task(state.tasks, prompt.current.task_id);
  if (entry == nullptr || entry->handle == nullptr) {
    close_prompt_dialog(state);
    return;
  }
  auto secret = std::make_shared<az::SecureBuffer>(text);
  prompt.password.set(std::string{});
  az_error_info detail = {};
  detail.struct_size = sizeof(az_error_info);
  const auto bytes = secret->bytes();
  const az_status replied = az_task_answer_ex(
      entry->handle, prompt.current.prompt, AZ_ANSWER_PASSWORD,
      reinterpret_cast<const char *>(bytes.data()), bytes.size(), 0, &detail);
  if (replied != AZ_OK) {
    prompt.error.set(detail.message != nullptr ? detail.message
                                                : "cannot answer the prompt");
    return;
  }
  if (state.settings.remember_passwords && prompt.store.get() &&
      !state.archive.get().empty()) {
    // 落库失败只是「没记住」，不阻塞本次应答：错误留在状态栏提示。
    state.vault.set(state.archive.get(), typed);
    if (!state.vault.save()) {
      state.status.set(tr_text(az::msg::ui::prompt::vault_save_failed()));
    }
  }
  if (prompt.remember.get()) {
    prompt.remembered = std::move(secret);
    prompt.remembered_task = entry->id;
  }
  close_prompt_dialog(state);
}

/// @brief Answer the parked overwrite prompt (main thread).
void submit_prompt_overwrite(AppState &state) {
  auto &prompt = state.prompts;
  if (!prompt.active) {
    return;
  }
  auto entry = find_task(state.tasks, prompt.current.task_id);
  if (entry == nullptr || entry->handle == nullptr) {
    close_prompt_dialog(state);
    return;
  }
  const int32_t kinds[] = {AZ_ANSWER_KEEP_NEWER, AZ_ANSWER_OVERWRITE,
                           AZ_ANSWER_SKIP, AZ_ANSWER_RENAME};
  const int index = std::clamp(prompt.overwrite_choice.get(), 0, 3);
  az_error_info detail = {};
  detail.struct_size = sizeof(az_error_info);
  const az_status replied = az_task_answer_ex(
      entry->handle, prompt.current.prompt, kinds[index], nullptr, 0,
      prompt.apply_to_all.get() ? 1 : 0, &detail);
  if (replied != AZ_OK) {
    prompt.error.set(detail.message != nullptr ? detail.message
                                                : "cannot answer the prompt");
    return;
  }
  close_prompt_dialog(state);
}

/// @brief Cancel the task that is waiting on the prompt (main thread).
void cancel_prompt_task(AppState &state) {
  auto &prompt = state.prompts;
  auto entry = find_task(state.tasks, prompt.current.task_id);
  if (entry != nullptr && entry->handle != nullptr) {
    az_task_cancel(entry->handle);
    if (entry->phase == azgui::TaskPhase::Running ||
        entry->phase == azgui::TaskPhase::Paused) {
      entry->phase = azgui::TaskPhase::Cancelling;
    }
  }
  close_prompt_dialog(state);
}

/// @brief Open one prompt in the reverse-interaction dialog (main thread).
void open_prompt_dialog(AppState &state, PromptNotice notice) {
  auto &prompt = state.prompts;
  prompt.active = true;
  prompt.closing = false;
  prompt.current = std::move(notice);
  prompt.password.set(std::string{});
  prompt.store.set(false);
  prompt.used_vault = false;
  if (prompt.current.kind == AZ_EVENT_NEEDS_PASSWORD &&
      state.settings.remember_passwords && !state.archive.get().empty()) {
    if (auto hit = state.vault.find(state.archive.get()); hit.has_value()) {
      prompt.password.set(*hit);
      prompt.used_vault = true;
    }
  }
  prompt.error.set(std::string{});
  prompt.remember.set(true);
  prompt.overwrite_choice.set(0);
  prompt.apply_to_all.set(true);
  auto *dialog = prompt.dialog;
  if (dialog == nullptr) {
    prompt.active = false;
    return;
  }
  // 内容按事件重建；show() 与换内容同批执行。Dialog 自行压宿主权威焦点作用域，
  // 栈内外现在是同一份栈（AI-010 已由 aurora 0444f773 修复）。
  auto content = build_prompt_content(state);
  dialog->set_content(std::move(content));
  dialog->show();
  if (state.app != nullptr && prompt.focus_target != nullptr) {
    auto *target = prompt.focus_target;
    const std::uint64_t prompt_id = prompt.current.prompt;
    // 新内容还没有布局，立即 set_focus 会被可见性/命中判定拒绝；等一帧后再聚焦。
    state.app->scheduler().set_timeout(std::chrono::milliseconds{80}, [&state, target, prompt_id] {
      if (state.prompts.active && state.prompts.current.prompt == prompt_id &&
          target != nullptr) {
        state.app->focus().set_focus(target);
      }
    });
  }
}

/// @brief Build one row of the error panel (3dp severity bar + path + detail).
/// @param log Failure snapshot.
/// @param index Row index.
/// @param dark Whether the current scheme is dark.
/// @return Row node.
[[nodiscard]] auto build_failure_row(
    const std::shared_ptr<azgui::FailureAggregator> &log, int index,
    bool dark) -> au::Node {
  const auto index_u = static_cast<std::size_t>(index);
  if (index < 0 || index_u >= log->items().size()) {
    return au::Node{au::Row({})};
  }
  const auto &item = log->items()[index_u];
  const au::Color accent = item.warning ? au::Color{217, 119, 6}
                                        : (dark ? au::Color{248, 113, 113}
                                                : au::Color{185, 28, 28});
  auto bar = au::Row({});
  bar.set_modifier(au::Modifier{}
                       .width(3.0F)
                       .height(44.0F)
                       .background(accent, 1.5F));

  auto path = au::Text(
      au::TextProps().set_content(item.entry).set_font_size(12.0F));
  path.set_overflow(au::TextOverflow::Ellipsis);
  path.set_max_lines(1);
  path.set_modifier(au::Modifier{}.expand());

  const bool has_code = item.code != 0;
  auto tag = au::Text(au::TextProps()
                          .set_content(has_code
                                           ? tr_now(az::msg::ui::report::code(
                                                 std::to_string(item.code)))
                                           : std::string{})
                          .set_font_size(11.0F)
                          .set_color(au::Color{110, 114, 126}));

  auto heading = au::Row({au::Node{std::move(path)}, au::Node{std::move(tag)}});
  heading.set_gap(8.0F);
  heading.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  heading.set_main_axis_size(au::MainAxisSize::Max);

  auto detail = au::Text(
      au::TextProps().set_content(item.message).set_font_size(11.0F));
  detail.set_overflow(au::TextOverflow::Ellipsis);
  detail.set_max_lines(1);
  detail.set_color(au::Color{110, 114, 126});

  auto column = au::Column({au::Node{std::move(heading)}, au::Node{std::move(detail)}});
  column.set_gap(2.0F);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  column.set_modifier(au::Modifier{}.expand());

  auto row = au::Row({au::Node{std::move(bar)}, au::Node{std::move(column)}});
  row.set_gap(10.0F);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.height(56.0F).padding(au::EdgeInsets{
      .left = 8.0F, .top = 0.0F, .right = 8.0F, .bottom = 0.0F}));
  return au::Node{std::move(row)};
}

/// @brief Build the error-summary panel content (T5.8, UI_DESIGN #s-errors).
/// @param state Root state.
/// @return Panel node.
[[nodiscard]] auto build_error_report(AppState &state) -> au::Node {
  auto log = state.report.log;
  if (!log) {
    log = std::make_shared<azgui::FailureAggregator>();
  }
  const bool dark = state.scheme.get() == au::ColorScheme::Dark;
  auto roles = design_theme(state.scheme.get()).roles;

  auto title = au::Text(au::TextProps()
                            .set_content(tr_now(az::msg::ui::report::title(
                                state.report.title)))
                            .set_font_size(15.0F));
  title.set_font_weight(au::FontWeight::Medium);

  auto errors = au::Text(
      au::TextProps()
          .set_content(tr_now(az::msg::ui::report::errors(
              std::to_string(log->error_count()))))
          .set_font_size(12.0F)
          .set_color(roles.error));
  auto warnings = au::Text(
      au::TextProps()
          .set_content(tr_now(az::msg::ui::report::warnings(
              std::to_string(log->warning_count()))))
          .set_font_size(12.0F)
          .set_color(dark ? au::Color{251, 191, 36} : au::Color{217, 119, 6}));
  auto success = au::Text(
      au::TextProps()
          .set_content(tr_now(az::msg::ui::report::success(
              std::to_string(log->succeeded()))))
          .set_font_size(12.0F)
          .set_color(dark ? au::Color{74, 222, 128} : au::Color{21, 128, 61}));

  const std::size_t total = log->items().size() +
                            static_cast<std::size_t>(log->succeeded());
  const int rate = total == 0
                       ? 0
                       : static_cast<int>((log->error_count() * 100U) / total);
  auto rate_text = au::Text(
      au::TextProps()
          .set_content(tr_now(az::msg::ui::report::rate(std::to_string(rate))))
          .set_font_size(11.0F)
          .set_color(roles.on_surface_variant));
  auto kept = au::Text(
      au::TextProps()
          .set_content(az::msg::ui::report::all_kept())
          .set_font_size(11.0F)
          .set_color(roles.on_surface_variant));

  auto chips = au::Row({au::Node{std::move(errors)},
                        au::Node{std::move(warnings)},
                        au::Node{std::move(success)}, au::Spacer(),
                        au::Node{std::move(rate_text)},
                        au::Node{std::move(kept)}});
  chips.set_gap(12.0F);
  chips.set_cross_axis_alignment(au::CrossAxisAlignment::Center);

  auto header = au::Column({au::Node{std::move(title)}, au::Node{std::move(chips)}});
  header.set_main_axis_size(au::MainAxisSize::Min);
  header.set_gap(8.0F);
  header.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  header.set_modifier(au::Modifier{}.height(84.0F).padding(au::EdgeInsets{
      .left = 20.0F, .top = 16.0F, .right = 20.0F, .bottom = 10.0F}));

  std::vector<au::Node> body_children;
  if (log->items().empty()) {
    auto empty = au::Text(
        au::TextProps()
            .set_content(az::msg::ui::report::empty())
            .set_font_size(12.0F)
            .set_color(roles.on_surface_variant));
    auto holder = au::Row({au::Node{std::move(empty)}});
    holder.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
        .left = 20.0F, .top = 12.0F, .right = 20.0F, .bottom = 12.0F}));
    body_children.push_back(au::Node{std::move(holder)});
  } else {
    auto list = std::make_shared<au::LazyList>(
        static_cast<int>(log->items().size()),
        [log, dark](int index) { return build_failure_row(log, index, dark); },
        56.0F);
    auto holder = au::Node{list};
    holder.widget().set_modifier(au::Modifier{}.expand());
    body_children.push_back(std::move(holder));
  }
  auto body = au::Column(std::move(body_children));
  body.set_main_axis_size(au::MainAxisSize::Max);
  body.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  body.set_modifier(au::Modifier{}.height(340.0F));

  auto copy = text_button(az::msg::ui::report::copy());
  copy.set_on_click([log, title = state.report.title] {
    (void)au::Clipboard::set_text(log->export_text(title));
  });
  auto export_log = text_button(az::msg::ui::report::export_log());
  export_log.set_on_click([log, title = state.report.title] {
    au::file_dialog::Options options;
    options.title = tr_text(az::msg::ui::report::export_title());
    options.suggested_name = tr_text(az::msg::ui::report::export_name());
    options.default_extension = "txt";
    auto picked = au::file_dialog::save_file(options);
    if (!picked || picked.value().empty()) {
      return;
    }
    std::ofstream out(picked.value(), std::ios::binary | std::ios::trunc);
    if (out) {
      out << log->export_text(title);
    }
  });
  auto done = text_button(az::msg::ui::report::done());
  done.set_on_click([&state] {
    if (auto *dialog = state.report.dialog; dialog != nullptr) {
      dialog->close();
    }
  });

  auto footer = au::Row({au::Node{std::move(copy)}, au::Spacer(),
                         au::Node{std::move(export_log)},
                         au::Node{std::move(done)}});
  footer.set_gap(8.0F);
  footer.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  footer.set_modifier(au::Modifier{}.height(56.0F).padding(au::EdgeInsets{
      .left = 20.0F, .top = 10.0F, .right = 20.0F, .bottom = 16.0F}));

  auto root = au::Column({au::Node{std::move(header)}, std::move(body),
                          au::Node{std::move(footer)}});
  root.set_main_axis_size(au::MainAxisSize::Max);
  root.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  root.set_modifier(au::Modifier{}.width(640.0F).height(480.0F));
  ThemedPanel panel(au::Node{std::move(root)}, ThemedPanel::Role::Surface);
  return au::Node{std::move(panel)};
}

/// @brief Replace the panel snapshot and show it.
void open_error_report(AppState &state, std::string title,
                       azgui::FailureAggregator log) {
  auto *dialog = state.report.dialog;
  if (dialog == nullptr) {
    return;
  }
  state.report.log = std::make_shared<azgui::FailureAggregator>(std::move(log));
  state.report.title = std::move(title);
  dialog->set_content(build_error_report(state));
  dialog->show();
}

/// @brief Selected worker-thread counts exposed by the settings dropdown.
constexpr std::array<int, 9> kThreadOptions{0, 1, 2, 4, 8, 12, 16, 24, 32};

/// @brief Map a stored thread count to its dropdown index.
auto thread_index(int value) -> int {
  for (std::size_t i = 0; i < kThreadOptions.size(); ++i) {
    if (kThreadOptions[i] == value) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

/// @brief Push the persisted theme mode into the live color scheme.
void apply_theme_mode(AppState &state) {
  switch (state.settings.theme) {
    case azgui::ThemeMode::Light:
      state.scheme.set(au::ColorScheme::Light);
      break;
    case azgui::ThemeMode::Dark:
      state.scheme.set(au::ColorScheme::Dark);
      break;
    case azgui::ThemeMode::System:
    default:
      state.scheme.set(au::os_color_scheme());
      break;
  }
}

/// @brief Read the persisted settings snapshot from a store.
auto read_settings(au::preferences::Preferences &prefs) -> azgui::AppSettings {
  std::unordered_map<std::string, std::string> map;
  for (const auto &[key, value] : azgui::settings_to_map(azgui::AppSettings{})) {
    map[key] = prefs.get<std::string>(key, value);
  }
  return azgui::settings_from_map(map, azgui::AppSettings{});
}

/// @brief 收藏档案列表的偏好键（换行分隔；档案路径不含换行）。
constexpr std::string_view kFavoritesKey{"gui.favorites"};

/// @brief 解析换行分隔的路径列表（空行跳过）。
auto decode_path_list(std::string_view raw) -> std::vector<std::string> {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start < raw.size()) {
    const std::size_t end = raw.find('\n', start);
    const std::size_t stop = end == std::string_view::npos ? raw.size() : end;
    if (stop > start) {
      out.emplace_back(raw.substr(start, stop - start));
    }
    start = stop + 1;
  }
  return out;
}

/// @brief 把路径列表编码为换行分隔文本。
auto encode_path_list(const std::vector<std::string> &paths) -> std::string {
  std::string out;
  for (const auto &path : paths) {
    if (path.empty()) {
      continue;
    }
    if (!out.empty()) {
      out.push_back('\n');
    }
    out.append(path);
  }
  return out;
}

/// @brief 启动时装载最近/收藏列表（呼叫点早于树构建）。
void load_sidebar_lists(AppState &state, au::preferences::Preferences &prefs) {
  auto &docs = au::RecentDocuments::instance();
  docs.attach(prefs);
  state.recent = docs.list();
  state.favorites = decode_path_list(prefs.get<std::string>(std::string{kFavoritesKey}, ""));
}

/// @brief 落盘收藏列表（内存状态已更新，失败不回滚）。
void persist_favorites(AppState &state) {
  if (state.prefs == nullptr) {
    return;
  }
  state.prefs->set(std::string{kFavoritesKey}, encode_path_list(state.favorites));
  (void)state.prefs->flush();
}

/// @brief 记录一次成功打开：置顶去重、同步偏好并刷新侧栏。
void record_recent(AppState &state, const std::string &path) {
  if (path.empty()) {
    return;
  }
  auto &docs = au::RecentDocuments::instance();
  docs.add(path);
  docs.sync();
  state.recent = docs.list();
  state.recent_version.set(state.recent_version.get() + 1);
  if (state.prefs != nullptr) {
    (void)state.prefs->flush();
  }
}

/// @brief 清空最近列表（内存 + 偏好墓碑），不动档案本身。
void clear_recent(AppState &state) {
  auto &docs = au::RecentDocuments::instance();
  docs.clear();
  docs.sync();
  state.recent.clear();
  state.recent_version.set(state.recent_version.get() + 1);
  if (state.prefs != nullptr) {
    (void)state.prefs->flush();
  }
}

/// @brief 切换当前档案的收藏状态（空档案时无动作）。
void toggle_favorite(AppState &state) {
  const std::string path = state.archive.get();
  if (path.empty()) {
    return;
  }
  const auto found = std::ranges::find(state.favorites, path);
  if (found == state.favorites.end()) {
    state.favorites.insert(state.favorites.begin(), path);
    if (state.favorites.size() > 6) {
      state.favorites.resize(6);
    }
  } else {
    state.favorites.erase(found);
  }
  state.favorites_version.set(state.favorites_version.get() + 1);
  persist_favorites(state);
}

/// @brief Resolve a persisted language policy into a concrete locale.
/// @param mode Persisted policy (`System` follows the OS UI language).
/// @return Locale injected into the window.
auto resolve_ui_locale(azgui::LocaleMode mode) -> au::Locale {
  switch (mode) {
    case azgui::LocaleMode::English:
      return au::Locale{.language = "en"};
    case azgui::LocaleMode::Chinese:
      return au::Locale{.language = "zh", .script = "Hans", .region = "CN"};
    case azgui::LocaleMode::Traditional:
      return au::Locale{.language = "zh", .script = "Hant", .region = "TW"};
    case azgui::LocaleMode::Japanese:
      return au::Locale{.language = "ja", .region = "JP"};
    case azgui::LocaleMode::Korean:
      return au::Locale{.language = "ko", .region = "KR"};
    case azgui::LocaleMode::System:
    default:
      return azgui::app_locale();
  }
}

/// @brief Push the language policy into the live window (next frame applies).
void apply_ui_locale(AppState &state, azgui::LocaleMode mode) {
  azgui::g_ui_locale = resolve_ui_locale(mode);
  if (state.search_input != nullptr) {
    state.search_input->set_placeholder(
        tr_text(az::msg::ui::toolbar::search()));
  }
  if (state.archive.get().empty()) {
    state.status.set(tr_text(az::msg::ui::status::no_archive()));
  }
  if (state.app != nullptr) {
    if (auto *window = state.app->window(); window != nullptr) {
      window->set_locale(azgui::g_ui_locale);
    }
  }
  // 最后自增版本号，让依赖它的 computed（表头、列表页脚、状态栏余量）按新区域重算。
  azgui::g_locale_revision.set(azgui::g_locale_revision.get() + 1);
}

/// @brief Load the persisted settings snapshot into `state` and UI states.
void load_settings(AppState &state) {
  if (state.prefs == nullptr) {
    return;
  }
  state.settings = read_settings(*state.prefs);
  auto &ui = state.settings_ui;
  ui.reopen_last.set(state.settings.reopen_last);
  ui.confirm_close.set(state.settings.confirm_close);
  ui.theme.set(static_cast<int>(state.settings.theme));
  ui.locale.set(static_cast<int>(state.settings.locale));
  ui.accent.set(state.settings.accent);
  ui.reduce_motion.set(state.settings.reduce_motion);
  ui.dense_rows.set(state.settings.dense_rows);
  ui.level.set(state.settings.level);
  ui.format.set(state.settings.format);
  ui.solid.set(state.settings.solid);
  ui.threads_index.set(thread_index(state.settings.threads));
  ui.utf8_names.set(state.settings.utf8_names);
  ui.extract_mode.set(static_cast<int>(state.settings.extract_mode));
  ui.conflict.set(static_cast<int>(state.settings.conflict));
  ui.preserve_timestamps.set(state.settings.preserve_timestamps);
  ui.open_folder.set(state.settings.open_folder);
  ui.assoc_mask.set(state.settings.assoc_mask);
  ui.context_mask.set(state.settings.context_mask);
  ui.temp_dir.set(state.settings.temp_dir);
  ui.complete.set(static_cast<int>(state.settings.complete));
  ui.telemetry.set(state.settings.telemetry);
  ui.risk_warn.set(state.settings.risk_warn);
  ui.scan_before_extract.set(state.settings.scan_before_extract);
  ui.remember_passwords.set(state.settings.remember_passwords);
  ui.risk_extra.set(state.settings.risk_extra);
  ui.risk_allowed.set(state.settings.risk_allowed);
  // 记住密码打开时把密码库读进内存；读失败不阻塞启动，首个需要口令的任务
  // 会退回输入框（05 §6）。
  if (state.settings.remember_passwords) {
    (void)state.vault.load();
  }
}

/// @brief Write UI states back into `state.settings`, clamp, and flush.
void persist_settings(AppState &state) {
  auto &ui = state.settings_ui;
  azgui::AppSettings value = state.settings;
  value.reopen_last = ui.reopen_last.get();
  value.confirm_close = ui.confirm_close.get();
  value.theme = static_cast<azgui::ThemeMode>(ui.theme.get());
  value.locale = static_cast<azgui::LocaleMode>(ui.locale.get());
  value.accent = ui.accent.get();
  value.reduce_motion = ui.reduce_motion.get();
  value.dense_rows = ui.dense_rows.get();
  value.level = ui.level.get();
  value.format = ui.format.get();
  value.solid = ui.solid.get();
  value.threads = kThreadOptions[static_cast<std::size_t>(
      std::clamp(ui.threads_index.get(), 0,
                 static_cast<int>(kThreadOptions.size()) - 1))];
  value.utf8_names = ui.utf8_names.get();
  value.extract_mode =
      static_cast<azgui::ExtractMode>(ui.extract_mode.get());
  value.conflict = static_cast<azgui::ConflictPolicy>(ui.conflict.get());
  value.preserve_timestamps = ui.preserve_timestamps.get();
  value.open_folder = ui.open_folder.get();
  value.assoc_mask = ui.assoc_mask.get();
  value.context_mask = ui.context_mask.get();
  value.temp_dir = ui.temp_dir.get();
  value.complete = static_cast<azgui::CompleteAction>(ui.complete.get());
  value.telemetry = ui.telemetry.get();
  value.risk_warn = ui.risk_warn.get();
  value.scan_before_extract = ui.scan_before_extract.get();
  value.remember_passwords = ui.remember_passwords.get();
  const bool vault_was_on = state.settings.remember_passwords;
  value.risk_extra = ui.risk_extra.get();
  value.risk_allowed = ui.risk_allowed.get();
  state.settings = azgui::sanitize_settings(value);
  // 关到开补读密码库，开到关清内存并抹掉磁盘密文（05 §6）。
  if (state.settings.remember_passwords && !vault_was_on) {
    (void)state.vault.load();
  } else if (!state.settings.remember_passwords && vault_was_on) {
    state.vault.clear();
    (void)state.vault.save();
  }
  apply_theme_mode(state);
  // 匿名使用统计实时跟随 `advanced.telemetry` 开关（T7.4，FR-DEP-06），
  // 且被企业策略键 DisableTelemetry 强制关闭（T7.3，FR-DEP-04；ARCH §7）。
  az::diagnostics::set_usage_enabled(state.settings.telemetry &&
                                     !az::pa::policy_disables_telemetry());
  if (state.prefs != nullptr) {
    for (const auto &[key, text] :
         azgui::settings_to_map(state.settings)) {
      state.prefs->set(key, text);
    }
    (void)state.prefs->flush();
  }
}

/// @brief Extension handled by the association switch at `bit` (T6.4).
/// @param bit Association bit index (0..3).
/// @return Extension without the leading dot, or nullptr for unused bits.
[[nodiscard]] auto assoc_extension_for_bit(int bit) -> const char * {
  switch (bit) {
  case 0:
    return "zip";
  case 1:
    return "7z";
  case 2:
    return "tar";
  case 3:
    return "gz";
  default:
    return nullptr;
  }
}

/// @brief MIME for the association extension.
///
/// zip/7z/tar/gz are outside the aurora MIME vocabulary table, and
/// `register_file_association` requires a MIME when the table has no mapping;
/// the Windows backend does not consume it, but Linux/macOS declarations do.
[[nodiscard]] auto assoc_mime_for_bit(int bit) -> const char * {
  switch (bit) {
  case 0:
    return "application/zip";
  case 1:
    return "application/x-7z-compressed";
  case 2:
    return "application/x-tar";
  case 3:
    return "application/gzip";
  default:
    return "";
  }
}

/// @brief Absolute path of the running GUI (argv[0] may be relative).
[[nodiscard]] auto current_executable_path() -> std::string {
#ifdef _WIN32
  wchar_t buffer[MAX_PATH * 4] = {};
  const DWORD length =
      GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
  if (length == 0 || length >= std::size(buffer)) {
    return {};
  }
  // `-1` 让返回值包含终止符；显式长度的返回值不含终止符，会截掉末字符。
  const int bytes =
      WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
  if (bytes <= 1) {
    return {};
  }
  std::string value(static_cast<std::size_t>(bytes - 1), '\0');
  (void)WideCharToMultiByte(CP_UTF8, 0, buffer, -1, value.data(), bytes,
                            nullptr, nullptr);
  return value;
#else
  return {};
#endif
}

/// @brief Identity used for association declarations (exe path feeds the OS
///        command template).
[[nodiscard]] auto association_identity() -> au::AppIdentity {
  au::AppIdentity identity;
  identity.executable_path = current_executable_path();
  identity.instance_key = azgui::kInstanceKey;
  return identity;
}

/// @brief Declare / retract the OS "Open with" candidacy for one extension.
///
/// The default handler is never touched: aurora writes only HKCU ProgID +
/// Capabilities + RegisteredApplications (04 §4, FR-SHL-05; Windows forbids
/// changing the default programmatically since Win8 anyway).
/// @param state Root state (status-bar feedback).
/// @param bit Association bit (0..3).
/// @param on true declares, false retracts.
void apply_file_association(AppState &state, int bit, bool on) {
  const char *ext = assoc_extension_for_bit(bit);
  if (ext == nullptr) {
    return;
  }
  const au::AppIdentity identity = association_identity();
  const aurora::Result<void> outcome =
      on ? aurora::register_file_association(
               aurora::AssociationDeclaration{ext, assoc_mime_for_bit(bit), "AuroraZip"},
               identity)
         : aurora::unregister_file_association(ext, identity);
  if (outcome.ok()) {
    state.status.set(tr_text(on ? az::msg::ui::settings::assoc_applied(ext)
                                : az::msg::ui::settings::assoc_removed(ext)));
    return;
  }
  const std::string reason =
      outcome.error().message.empty() ? "unknown error" : outcome.error().message;
  state.status.set(tr_text(az::msg::ui::settings::assoc_failed(reason)));
}

/// @brief Sync the stored association mask once at startup (both sides are
///        idempotent: declare replaces, retract without a registration succeeds).
/// @param state Root state with `settings.assoc_mask` already loaded.
void sync_file_associations(AppState &state) {
  const au::AppIdentity identity = association_identity();
  for (int bit = 0; bit < 4; ++bit) {
    const char *ext = assoc_extension_for_bit(bit);
    if (ext == nullptr) {
      continue;
    }
    if ((state.settings.assoc_mask & (1 << bit)) != 0) {
      aurora::AssociationDeclaration declaration;
      declaration.extension = ext;
      declaration.mime_type = assoc_mime_for_bit(bit);
      declaration.display_name = "AuroraZip";
      (void)aurora::register_file_association(declaration, identity);
    } else {
      (void)aurora::unregister_file_association(ext, identity);
    }
  }
}

/// @brief One settings row: title + hint on the left, control on the right.
auto settings_row(au::LocalizedString title, au::LocalizedString hint,
                  au::Node control) -> au::Node {
  auto title_text = au::Text(au::TextProps()
                                 .set_content(std::move(title))
                                 .set_font_size(13.0F));
  auto hint_text = au::Text(au::TextProps()
                                .set_content(std::move(hint))
                                .set_font_size(11.0F)
                                .set_color(au::Color{100, 104, 118}));
  hint_text.set_max_lines(2);
  auto labels = au::Column(
      {au::Node{std::move(title_text)}, au::Node{std::move(hint_text)}});
  labels.set_gap(2.0F);
  labels.set_cross_axis_alignment(au::CrossAxisAlignment::Start);
  labels.set_modifier(au::Modifier{}.expand());
  auto row = au::Row({au::Node{std::move(labels)}, std::move(control)});
  row.set_gap(24.0F);
  row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  row.set_modifier(au::Modifier{}.height(58.0F).padding(au::EdgeInsets{
      .left = 4.0F, .top = 6.0F, .right = 4.0F, .bottom = 6.0F}));
  return au::Node{std::move(row)};
}

/// @brief Build a reactive settings switch bound to one UI field.
/// @param state Root state (used for persistence).
/// @param value Bound state.
/// @return Switch node.
auto setting_switch(AppState &state, au::State<bool> value) -> au::Node {
  auto control = au::Switch(value, [&state](bool) { persist_settings(state); });
  control.set_modifier(au::Modifier{}.width(42.0F).height(24.0F));
  return au::Node{std::move(control)};
}

/// @brief Build a reactive settings segmented control.
auto setting_segments(AppState &state, std::vector<std::string> labels,
                      int selected, std::function<void(int)> on_change)
    -> au::Node {
  auto control = au::SegmentedControl(std::move(labels), selected);
  control.set_on_change([&state, on_change = std::move(on_change)](int index) {
    on_change(index);
    persist_settings(state);
  });
  control.set_modifier(au::Modifier{}.width(232.0F).height(30.0F));
  return au::Node{std::move(control)};
}

/// @brief Build a reactive settings dropdown.
auto setting_dropdown(AppState &state, std::vector<std::string> labels,
                      int selected, std::function<void(int)> on_change)
    -> au::Node {
  auto control = au::Dropdown(std::move(labels), selected);
  control.set_on_change(
      [&state, on_change = std::move(on_change)](int index) {
        on_change(index);
        persist_settings(state);
      });
  control.set_box_height(30.0F);
  control.set_modifier(au::Modifier{}.width(232.0F));
  return au::Node{std::move(control)};
}

/// @brief Build one tab pill for the settings header.
auto settings_tab(AppState &state, int index, au::LocalizedString label)
    -> au::Node {
  auto text = au::Text(au::TextProps()
                           .set_content(std::move(label))
                           .set_font_size(12.0F));
  auto row = au::Row({au::Node{std::move(text)}});
  row.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 14.0F, .top = 0.0F, .right = 14.0F, .bottom = 0.0F}));
  auto item = std::make_shared<NavItem>(au::Node{std::move(row)});
  auto *raw = item.get();
  item->set_selected(state.settings_ui.tab.get() == index);
  item->set_on_click([&state, index, raw] {
    state.settings_ui.tab.set(index);
    for (NavItem *other : state.settings_ui.tabs) {
      if (other != nullptr) {
        other->set_selected(other == raw);
      }
    }
  });
  state.settings_ui.tabs.push_back(raw);
  return au::Node{item};
}

/// @brief Build the settings dialog content (UI_DESIGN #s-settings).
auto build_settings(AppState &state) -> au::Node {
  auto &ui = state.settings_ui;
  ui.tabs.clear();

  auto title = au::Text(au::TextProps()
                            .set_content(az::msg::ui::settings::title())
                            .set_font_size(15.0F));
  title.set_font_weight(au::FontWeight::Medium);
  auto close = au::Button(std::string{"X"});
  close.set_on_click([&state] {
    if (auto *dialog = state.settings_ui.dialog; dialog != nullptr) {
      dialog->close();
    }
  });
  close.set_modifier(au::Modifier{}.width(28.0F).height(28.0F));
  auto title_row = au::Row({au::Node{std::move(title)}, au::Node{au::Spacer()},
                            au::Node{std::move(close)}});
  title_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  title_row.set_modifier(au::Modifier{}.height(48.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 14.0F, .bottom = 0.0F}));

  auto tabs = au::Row(
      {settings_tab(state, 0, az::msg::ui::settings::tab_general()),
       settings_tab(state, 1, az::msg::ui::settings::tab_theme()),
       settings_tab(state, 2, az::msg::ui::settings::tab_compress()),
       settings_tab(state, 3, az::msg::ui::settings::tab_extract()),
       settings_tab(state, 4, az::msg::ui::settings::tab_shell()),
       settings_tab(state, 5, az::msg::ui::settings::tab_advanced())});
  tabs.set_gap(4.0F);
  tabs.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  tabs.set_modifier(au::Modifier{}.height(44.0F).padding(au::EdgeInsets{
      .left = 20.0F, .top = 0.0F, .right = 20.0F, .bottom = 6.0F}));

  // ----- General -----
  auto general = au::Column(
      {settings_row(
           az::msg::ui::settings::reopen_last(),
           az::msg::ui::settings::reopen_last_hint(),
           setting_switch(state, ui.reopen_last)),
       settings_row(
           az::msg::ui::settings::confirm_close(),
           az::msg::ui::settings::confirm_close_hint(),
           setting_switch(state, ui.confirm_close))});
  general.set_gap(2.0F);
  general.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  general.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 22.0F, .top = 4.0F, .right = 22.0F, .bottom = 0.0F}));

  // ----- Theme & language -----
  auto theme_labels =
      std::vector<std::string>{tr_text(az::msg::ui::settings::theme_system()),
                               tr_text(az::msg::ui::settings::theme_light()),
                               tr_text(az::msg::ui::settings::theme_dark())};
  auto theme_page = au::Column(
      {settings_row(
           az::msg::ui::settings::theme(),
           az::msg::ui::settings::theme_hint(),
           setting_segments(state, theme_labels, ui.theme.get(),
                            [&ui](int index) { ui.theme.set(index); })),
       settings_row(
           az::msg::ui::settings::locale(),
           az::msg::ui::settings::locale_hint(),
           setting_segments(
               state,
               {tr_text(az::msg::ui::settings::locale_system()),
                tr_text(az::msg::ui::settings::locale_english()),
                tr_text(az::msg::ui::settings::locale_chinese()),
                tr_text(az::msg::ui::settings::locale_traditional()),
                tr_text(az::msg::ui::settings::locale_japanese()),
                tr_text(az::msg::ui::settings::locale_korean())},
               ui.locale.get(),
               [&ui, &state](int index) {
                 ui.locale.set(index);
                 apply_ui_locale(
                     state, static_cast<azgui::LocaleMode>(std::clamp(index, 0, 5)));
                 refresh_localized_dialogs_soon(state);
               })),
       settings_row(
           az::msg::ui::settings::accent(),
           az::msg::ui::settings::accent_hint(),
           [&ui] {
             auto text = au::Text(
                 au::TextProps().set_content(ui.accent.get()).set_font_size(12.0F));
             text.set_modifier(au::Modifier{}.width(232.0F));
             return au::Node{std::move(text)};
           }()),
       settings_row(
           az::msg::ui::settings::reduce_motion(),
           az::msg::ui::settings::reduce_motion_hint(),
           setting_switch(state, ui.reduce_motion)),
       settings_row(
           az::msg::ui::settings::dense_rows(),
           az::msg::ui::settings::dense_rows_hint(),
           setting_switch(state, ui.dense_rows))});
  theme_page.set_gap(2.0F);
  theme_page.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  theme_page.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 22.0F, .top = 4.0F, .right = 22.0F, .bottom = 0.0F}));

  // ----- Compression -----
  std::vector<std::string> levels;
  levels.reserve(10);
  for (int i = 0; i <= 9; ++i) {
    levels.push_back(std::to_string(i));
  }
  auto format_labels = std::vector<std::string>{
      tr_text(az::msg::ui::settings::format_zip()),
      tr_text(az::msg::ui::settings::format_7z()),
      tr_text(az::msg::ui::settings::format_tar()),
      tr_text(az::msg::ui::settings::format_zstd())};
  std::vector<std::string> threads;
  for (const int value : kThreadOptions) {
    threads.push_back(value == 0
                          ? tr_text(az::msg::ui::settings::threads_auto())
                          : std::to_string(value));
  }
  auto compress_page = au::Column(
      {settings_row(
           az::msg::ui::settings::level(),
           az::msg::ui::settings::level_hint(),
           setting_dropdown(state, levels, ui.level.get(),
                            [&ui](int index) { ui.level.set(index); })),
       settings_row(
           az::msg::ui::settings::format(),
           az::msg::ui::settings::format_hint(),
           setting_dropdown(state, format_labels, ui.format.get(),
                            [&ui](int index) { ui.format.set(index); })),
       settings_row(
           az::msg::ui::settings::solid(),
           az::msg::ui::settings::solid_hint(),
           setting_switch(state, ui.solid)),
       settings_row(
           az::msg::ui::settings::threads(),
           az::msg::ui::settings::threads_hint(),
           setting_dropdown(state, threads, ui.threads_index.get(),
                            [&ui](int index) { ui.threads_index.set(index); })),
       settings_row(
           az::msg::ui::settings::utf8_names(),
           az::msg::ui::settings::utf8_names_hint(),
           setting_switch(state, ui.utf8_names))});
  compress_page.set_gap(2.0F);
  compress_page.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  compress_page.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 22.0F, .top = 4.0F, .right = 22.0F, .bottom = 0.0F}));

  // ----- Extraction -----
  auto extract_page = au::Column(
      {settings_row(
           az::msg::ui::settings::extract_mode(),
           az::msg::ui::settings::extract_mode_hint(),
           setting_dropdown(
               state,
               {tr_text(az::msg::ui::settings::extract_smart()),
                tr_text(az::msg::ui::settings::extract_here()),
                tr_text(az::msg::ui::settings::extract_named()),
                tr_text(az::msg::ui::settings::extract_flat())},
               ui.extract_mode.get(),
               [&ui](int index) { ui.extract_mode.set(index); })),
       settings_row(
           az::msg::ui::settings::conflict(),
           az::msg::ui::settings::conflict_hint(),
           setting_dropdown(
               state,
               {tr_text(az::msg::ui::settings::conflict_ask()),
                tr_text(az::msg::ui::settings::conflict_skip()),
                tr_text(az::msg::ui::settings::conflict_overwrite()),
                tr_text(az::msg::ui::settings::conflict_keep_both()),
                tr_text(az::msg::ui::settings::conflict_keep_newer())},
               ui.conflict.get(),
               [&ui](int index) { ui.conflict.set(index); })),
       settings_row(
           az::msg::ui::settings::preserve_timestamps(),
           az::msg::ui::settings::preserve_timestamps_hint(),
           setting_switch(state, ui.preserve_timestamps)),
       settings_row(
           az::msg::ui::settings::open_folder(),
           az::msg::ui::settings::open_folder_hint(),
           setting_switch(state, ui.open_folder))});
  extract_page.set_gap(2.0F);
  extract_page.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  extract_page.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 22.0F, .top = 4.0F, .right = 22.0F, .bottom = 0.0F}));

  // ----- Associations / context menu -----
  auto bit_switch = [&state](au::State<int> &mask, int bit) {
    const int bit_flag = 1 << bit;
    auto value = au::State<bool>{(mask.get() & bit_flag) != 0};
    auto control = au::Switch(value, [&state, &mask, bit, bit_flag](bool on) {
      const int current = mask.get();
      mask.set(on ? (current | bit_flag) : (current & ~bit_flag));
      persist_settings(state);
      apply_file_association(state, bit, on);
    });
    control.set_modifier(au::Modifier{}.width(42.0F).height(24.0F));
    return au::Node{std::move(control)};
  };
  auto shell_page = au::Column(
      {settings_row(
           az::msg::ui::settings::assoc_formats(),
           az::msg::ui::settings::assoc_hint(),
           [] {
             auto text = au::Text(
                 au::TextProps().set_content("ZIP / 7Z / TAR / GZ / XZ / ZSTD")
                                    .set_font_size(11.0F));
             return au::Node{std::move(text)};
           }()),
       settings_row(az::msg::ui::settings::assoc_zip(),
                    az::msg::ui::settings::assoc_hint(),
                    bit_switch(ui.assoc_mask, 0)),
       settings_row(az::msg::ui::settings::assoc_7z(),
                    az::msg::ui::settings::assoc_hint(),
                    bit_switch(ui.assoc_mask, 1)),
       settings_row(az::msg::ui::settings::assoc_tar(),
                    az::msg::ui::settings::assoc_hint(),
                    bit_switch(ui.assoc_mask, 2)),
       settings_row(az::msg::ui::settings::assoc_gz(),
                    az::msg::ui::settings::assoc_hint(),
                    bit_switch(ui.assoc_mask, 3))});
  shell_page.set_gap(2.0F);
  shell_page.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  shell_page.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 22.0F, .top = 4.0F, .right = 22.0F, .bottom = 0.0F}));

  // ----- Advanced -----
  auto advanced_page = au::Column(
      {settings_row(
           az::msg::ui::settings::temp_dir(),
           az::msg::ui::settings::temp_dir_hint(),
           [&ui, &state]() -> au::Node {
             auto input =
                 au::TextInput(au::TextInputProps().set_value(ui.temp_dir.get()));
             input.set_on_changed([&ui, &state](const std::string &text) {
               ui.temp_dir.set(text);
               persist_settings(state);
             });
             input.set_modifier(au::Modifier{}.width(232.0F).height(30.0F));
             return au::Node{std::move(input)};
           }()),
       settings_row(
           az::msg::ui::settings::complete(),
           az::msg::ui::settings::complete_hint(),
           setting_dropdown(
               state,
               {tr_text(az::msg::ui::settings::complete_none()),
                tr_text(az::msg::ui::settings::complete_folder()),
                tr_text(az::msg::ui::settings::complete_exit()),
                tr_text(az::msg::ui::settings::complete_sleep()),
                tr_text(az::msg::ui::settings::complete_shutdown())},
               ui.complete.get(),
               [&ui](int index) { ui.complete.set(index); })),
       settings_row(
           az::msg::ui::settings::telemetry(),
           az::msg::ui::settings::telemetry_hint(),
           setting_switch(state, ui.telemetry)),
       settings_row(
           az::msg::ui::settings::risk_warn(),
           az::msg::ui::settings::risk_warn_hint(),
           setting_switch(state, ui.risk_warn)),
       settings_row(
           az::msg::ui::settings::scan_before_extract(),
           az::msg::ui::settings::scan_before_extract_hint(),
           setting_switch(state, ui.scan_before_extract)),
       settings_row(
           az::msg::ui::settings::remember_passwords(),
           az::msg::ui::settings::remember_passwords_hint(),
           setting_switch(state, ui.remember_passwords)),
       settings_row(
           az::msg::ui::settings::clear_passwords(),
           az::msg::ui::settings::clear_passwords_hint(),
           [&state] {
             auto wipe = text_button(
                 az::msg::ui::settings::clear_passwords_action());
             wipe.set_on_click([&state] {
               state.vault.clear();
               state.status.set(
                   state.vault.save()
                       ? tr_text(az::msg::ui::status::vault_cleared())
                       : tr_text(az::msg::ui::status::vault_clear_failed()));
             });
             return au::Node{std::move(wipe)};
           }()),
       settings_row(
           az::msg::ui::settings::risk_extra(),
           az::msg::ui::settings::risk_extra_hint(),
           [&ui, &state]() -> au::Node {
             auto input =
                 au::TextInput(au::TextInputProps().set_value(ui.risk_extra.get()));
             input.set_on_changed([&ui, &state](const std::string &text) {
               ui.risk_extra.set(text);
               persist_settings(state);
             });
             input.set_modifier(au::Modifier{}.width(232.0F).height(30.0F));
             return au::Node{std::move(input)};
           }()),
       settings_row(
           az::msg::ui::settings::risk_allowed(),
           az::msg::ui::settings::risk_allowed_hint(),
           [&ui, &state]() -> au::Node {
             auto input = au::TextInput(
                 au::TextInputProps().set_value(ui.risk_allowed.get()));
             input.set_on_changed([&ui, &state](const std::string &text) {
               ui.risk_allowed.set(text);
               persist_settings(state);
             });
             input.set_modifier(au::Modifier{}.width(232.0F).height(30.0F));
             return au::Node{std::move(input)};
           }()),
       settings_row(
           az::msg::ui::settings::clear_recent(),
           az::msg::ui::settings::clear_recent_hint(),
           [&state] {
             auto clear = text_button(az::msg::ui::settings::clear_recent_action());
             clear.set_on_click([&state] { clear_recent(state); });
             return au::Node{std::move(clear)};
           }()),
       settings_row(
           az::msg::ui::settings::shell_restart(),
           az::msg::ui::settings::shell_restart_hint(),
           [&state] {
             auto reset = text_button(az::msg::ui::settings::restore());
             reset.set_on_click([&state] {
               state.settings = azgui::AppSettings{};
               load_settings(state);
               persist_settings(state);
               if (auto *dialog = state.settings_ui.dialog;
                   dialog != nullptr) {
                 dialog->set_content(build_settings(state));
               }
             });
             return au::Node{std::move(reset)};
           }())});
  advanced_page.set_gap(2.0F);
  advanced_page.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  advanced_page.set_modifier(au::Modifier{}.padding(au::EdgeInsets{
      .left = 22.0F, .top = 4.0F, .right = 22.0F, .bottom = 0.0F}));

  auto pages = au::Column(
      {au::Show(au::computed([tab = ui.tab] { return tab.get() == 0; }),
                au::Node{std::move(general)}),
       au::Show(au::computed([tab = ui.tab] { return tab.get() == 1; }),
                au::Node{std::move(theme_page)}),
       au::Show(au::computed([tab = ui.tab] { return tab.get() == 2; }),
                au::Node{std::move(compress_page)}),
       au::Show(au::computed([tab = ui.tab] { return tab.get() == 3; }),
                au::Node{std::move(extract_page)}),
       au::Show(au::computed([tab = ui.tab] { return tab.get() == 4; }),
                au::Node{std::move(shell_page)}),
       au::Show(au::computed([tab = ui.tab] { return tab.get() == 5; }),
                au::Node{std::move(advanced_page)})});
  pages.set_main_axis_size(au::MainAxisSize::Max);
  pages.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  pages.set_modifier(au::Modifier{}.height(430.0F));

  auto saved = au::Text(au::TextProps()
                            .set_content(az::msg::ui::settings::saved())
                            .set_font_size(11.0F)
                            .set_color(au::Color{100, 104, 118}));
  auto portable =
      au::Text(au::TextProps()
                   .set_content(az::msg::ui::settings::portable())
                   .set_font_size(11.0F)
                   .set_color(au::Color{100, 104, 118}));
  auto status = au::Row({au::Node{std::move(saved)}, au::Node{au::Spacer()},
                         au::Node{std::move(portable)}});
  status.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  status.set_modifier(au::Modifier{}.height(34.0F).padding(au::EdgeInsets{
      .left = 22.0F, .top = 0.0F, .right = 22.0F, .bottom = 0.0F}));

  auto root = au::Column({au::Node{std::move(title_row)}, au::Node{std::move(tabs)},
                          au::Node{std::move(pages)}, au::Node{std::move(status)}});
  root.set_main_axis_size(au::MainAxisSize::Max);
  root.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  root.set_modifier(au::Modifier{}.width(860.0F).height(560.0F));
  ThemedPanel panel(au::Node{std::move(root)}, ThemedPanel::Role::Surface);
  return au::Node{std::move(panel)};
}

/// @brief Convert/merge dialog content (T9.2, UI follows the settings dialog shell).
[[nodiscard]] auto build_tools_dialog(AppState &state) -> au::Node {
  auto &tools = state.tools;
  const bool convert = tools.mode.get() == 0;

  auto title = au::Text(
      au::TextProps().set_content(az::msg::ui::tools::title()).set_font_size(16.0F));
  auto close_button = text_button(az::msg::ui::common::cancel());
  close_button.set_on_click([&state] {
    if (auto *dialog = state.tools.dialog; dialog != nullptr) {
      dialog->close();
    }
  });

  auto mode = au::SegmentedControl(
      std::vector<std::string>{tr_text(az::msg::ui::tools::mode_convert()),
                               tr_text(az::msg::ui::tools::mode_merge())},
      tools.mode.get());
  mode.set_corner_radius(8.0F);
  mode.set_modifier(au::Modifier{}.width(512.0F).height(30.0F));
  mode.set_on_change([&state](int index) {
    state.tools.mode.set(index);
    if (auto *dialog = state.tools.dialog; dialog != nullptr) {
      dialog->set_content(build_tools_dialog(state));
    }
  });

  auto source_input = au::TextInput(au::TextInputProps()
                                        .set_value(tools.source)
                                        .set_font_size(13.0F)
                                        .set_corner_radius(8.0F));
  source_input.set_modifier(au::Modifier{}.expand().height(32.0F));
  source_input.set_on_changed(
      [&tools](const std::string &text) { tools.source.set(text); });
  auto source_browse = text_button(az::msg::ui::common::browse());
  source_browse.set_on_click([&state] {
    auto &tools = state.tools;
    au::file_dialog::Options options;
    options.title = tr_text(az::msg::ui::tools::dialog_source_title());
    auto picked = au::file_dialog::open_file(options);
    if (!picked || picked.value().empty()) {
      return;
    }
    const std::string source = picked.value().front();
    tools.source.set(source);
    if (tools.output.get().empty()) {
      if (tools.mode.get() == 0) {
        tools.output.set(with_format_extension(source, tools.format.get()));
      } else {
        tools.output.set(source + ".merged");
      }
    }
  });
  auto source_row =
      au::Row({au::Node{std::move(source_input)}, au::Node{std::move(source_browse)}});
  source_row.set_gap(8.0F);
  source_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  auto source_label = convert ? az::msg::ui::tools::field_source()
                              : az::msg::ui::tools::field_first_volume();
  auto source_field = au::FormField(
      wizard_row(source_label, au::Node{std::move(source_row)}),
      [&tools] { return tools.source.get(); },
      au::Validator{[](const std::string &value) {
        return value.empty() ? std::string{"source is required"} : std::string{};
      }});

  auto output_input = au::TextInput(au::TextInputProps()
                                        .set_value(tools.output)
                                        .set_font_size(13.0F)
                                        .set_corner_radius(8.0F));
  output_input.set_modifier(au::Modifier{}.expand().height(32.0F));
  output_input.set_on_changed(
      [&tools](const std::string &text) { tools.output.set(text); });
  auto output_browse = text_button(az::msg::ui::common::browse());
  output_browse.set_on_click([&state] {
    auto &tools = state.tools;
    au::file_dialog::Options options;
    options.title = tr_text(az::msg::ui::wizard::dialog_output_title());
    options.suggested_name =
        std::filesystem::path{tools.output.get()}.filename().string();
    auto picked = au::file_dialog::save_file(options);
    if (picked && !picked.value().empty()) {
      tools.output.set(picked.value());
    }
  });
  auto output_row =
      au::Row({au::Node{std::move(output_input)}, au::Node{std::move(output_browse)}});
  output_row.set_gap(8.0F);
  output_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  auto output_field = au::FormField(
      wizard_row(az::msg::ui::wizard::field_output(), au::Node{std::move(output_row)}),
      [&tools] { return tools.output.get(); },
      au::Validator{[](const std::string &value) {
        return value.empty() ? std::string{"output is required"} : std::string{};
      }});

  auto format = au::SegmentedControl(
      std::vector<std::string>{tr_text(az::msg::ui::settings::format_zip()),
                               tr_text(az::msg::ui::settings::format_7z()),
                               tr_text(az::msg::ui::settings::format_tar())},
      tools.format.get());
  format.set_corner_radius(8.0F);
  format.set_modifier(au::Modifier{}.width(512.0F).height(30.0F));
  format.set_on_change([&state](int index) {
    auto &tools = state.tools;
    tools.format.set(index);
    if (!tools.output.get().empty()) {
      tools.output.set(with_format_extension(tools.output.get(), index));
    }
    if (auto *dialog = tools.dialog; dialog != nullptr) {
      dialog->set_content(build_tools_dialog(state));
    }
  });

  auto volume_input = au::TextInput(au::TextInputProps()
                                        .set_value(tools.volume)
                                        .set_font_size(13.0F)
                                        .set_corner_radius(8.0F));
  volume_input.set_placeholder(tr_text(az::msg::ui::wizard::placeholder_volume()));
  volume_input.set_modifier(au::Modifier{}.expand().height(32.0F));
  volume_input.set_on_changed(
      [&tools](const std::string &text) { tools.volume.set(text); });

  auto password_input = au::TextInput(au::TextInputProps()
                                          .set_value(tools.password)
                                          .set_obscure_text(true)
                                          .set_font_size(13.0F)
                                          .set_corner_radius(8.0F));
  password_input.set_modifier(au::Modifier{}.expand().height(32.0F));
  password_input.set_on_changed(
      [&tools](const std::string &text) { tools.password.set(text); });

  auto error = au::Text(au::TextProps().set_font_size(11.0F));
  error.set_content(au::computed(
      [&tools] { return au::LocalizedString{tools.error.get()}; }));

  auto cancel = text_button(az::msg::ui::common::cancel());
  cancel.set_on_click([&state] {
    if (auto *dialog = state.tools.dialog; dialog != nullptr) {
      dialog->close();
    }
  });
  auto start = text_button(az::msg::ui::common::start());
  start.set_on_click([&state] {
    auto &tools = state.tools;
    const bool convert = tools.mode.get() == 0;
    const std::string source = tools.source.get();
    std::string output = tools.output.get();
    if (source.empty()) {
      tools.error.set(tr_text(az::msg::ui::tools::source_required()));
      return;
    }
    if (output.empty()) {
      tools.error.set(tr_text(az::msg::ui::tools::output_required()));
      return;
    }
    if (convert) {
      output = with_format_extension(output, tools.format.get());
      tools.output.set(output);
    }
    std::error_code ec;
    const auto source_path =
        std::filesystem::absolute(std::filesystem::path{source}, ec).lexically_normal();
    ec.clear();
    const auto output_path =
        std::filesystem::absolute(std::filesystem::path{output}, ec).lexically_normal();
    if (!ec && source_path == output_path) {
      tools.error.set(tr_text(az::msg::ui::tools::same_path()));
      return;
    }

    az::JobSpec job;
    job.action = convert ? az::AzAction::Convert : az::AzAction::Merge;
    job.archive = output;
    job.inputs = {source};
    job.quiet = true;
    if (convert) {
      job.format = tools.format.get() == 1 ? "7z"
                   : tools.format.get() == 2 ? "tar"
                                             : "zip";
    }
    job.volume = tools.volume.get();
    const std::string password = tools.password.get();
    if (!password.empty()) {
      job.password = std::make_shared<az::SecureBuffer>(password);
    }
    tools.error.set(std::string{});
    submit(job, state);
    tools.password.set(std::string{});
    if (auto *dialog = tools.dialog; dialog != nullptr) {
      dialog->close();
    }
  });

  std::vector<au::Node> fields;
  fields.emplace_back(std::move(source_field));
  fields.emplace_back(std::move(output_field));
  if (convert) {
    fields.emplace_back(wizard_row(az::msg::ui::wizard::field_format(),
                                   au::Node{std::move(format)}));
  }
  fields.emplace_back(wizard_row(az::msg::ui::wizard::field_volume(),
                                 au::Node{std::move(volume_input)}));
  fields.emplace_back(wizard_row(az::msg::ui::wizard::field_password(),
                                 au::Node{std::move(password_input)}));
  fields.emplace_back(au::Node{std::move(error)});

  auto buttons = au::Row({au::Node{au::Spacer()}, au::Node{std::move(cancel)},
                          au::Node{std::move(start)}});
  buttons.set_gap(8.0F);
  buttons.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  buttons.set_modifier(au::Modifier{}.height(32.0F));

  auto heading = au::Row({au::Node{std::move(title)}, au::Node{au::Spacer()},
                          au::Node{std::move(close_button)}});
  heading.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  heading.set_modifier(au::Modifier{}.height(28.0F));
  std::vector<au::Node> content;
  content.emplace_back(std::move(heading));
  content.emplace_back(std::move(mode));
  for (auto &field : fields) {
    content.emplace_back(std::move(field));
  }
  content.emplace_back(std::move(buttons));
  auto column = au::Column(std::move(content));
  column.set_gap(12.0F);
  column.set_main_axis_size(au::MainAxisSize::Min);
  column.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  // 内容根必须显式给高：Dialog 会把 Min 轴撑到整窗，标题会被顶到中部。
  column.set_modifier(au::Modifier{}
                          .width(560.0F)
                          .height(convert ? 424.0F : 372.0F)
                          .padding(au::EdgeInsets{.left = 24.0F,
                                                  .top = 20.0F,
                                                  .right = 24.0F,
                                                  .bottom = 18.0F}));
  ThemedPanel panel(au::Node{std::move(column)}, ThemedPanel::Role::Surface, 14.0F);
  return au::Node{std::move(panel)};
}

/// @brief Open the convert/merge dialog in the requested mode.
void open_tools(AppState &state, int mode) {
  auto *dialog = state.tools.dialog;
  if (dialog == nullptr) {
    return;
  }
  state.tools.mode.set(std::clamp(mode, 0, 1));
  state.tools.error.set(std::string{});
  dialog->set_content(build_tools_dialog(state));
  dialog->show();
}

/// @brief Rebuild every open dialog so `std::string`-only controls pick the new locale.
void refresh_localized_dialogs(AppState &state) {
  auto &ui = state.settings_ui;
  if (ui.dialog != nullptr && ui.dialog->is_open()) {
    ui.dialog->set_content(build_settings(state));
  }
  if (auto *dialog = state.wizard.dialog; dialog != nullptr && dialog->is_open()) {
    dialog->set_content(build_wizard(state));
  }
  if (auto *dialog = state.prompts.dialog; dialog != nullptr && dialog->is_open()) {
    dialog->set_content(build_prompt_content(state));
  }
  if (auto *dialog = state.report.dialog; dialog != nullptr && dialog->is_open()) {
    dialog->set_content(build_error_report(state));
  }
  if (auto *dialog = state.tasks.dialog; dialog != nullptr && dialog->is_open()) {
    dialog->set_content(build_task_center(state));
  }
  if (auto *dialog = state.risky.dialog; dialog != nullptr && dialog->is_open()) {
    dialog->set_content(build_risky_gate(state));
  }
  if (auto *dialog = state.tools.dialog; dialog != nullptr && dialog->is_open()) {
    dialog->set_content(build_tools_dialog(state));
  }
}

/// @brief Rebuild dialogs on the next main-thread tick (never during dispatch).
void refresh_localized_dialogs_soon(AppState &state) {
  if (state.app == nullptr) {
    return;
  }
  (void)state.app->scheduler().set_timeout(
      std::chrono::milliseconds{120},
      [&state] { refresh_localized_dialogs(state); });
}

/// @brief Show the settings dialog and refresh its content from the store.
void open_settings(AppState &state) {
  auto *dialog = state.settings_ui.dialog;
  if (dialog == nullptr) {
    return;
  }
  load_settings(state);
  state.settings_ui.tab.set(0);
  dialog->set_content(build_settings(state));
  dialog->show();
}

/// @brief Drain Needs* events and drive the single prompt dialog.
void refresh_prompts(AppState &state) {
  auto &prompt = state.prompts;
  std::vector<PromptNotice> fresh;
  for (const auto &entry : state.tasks.entries) {
    if (entry->sink != nullptr) {
      entry->sink->take_prompts(fresh);
    }
  }
  for (auto &notice : fresh) {
    const bool duplicate =
        std::any_of(prompt.backlog.begin(), prompt.backlog.end(),
                    [&notice](const PromptNotice &queued) {
                      return queued.task_id == notice.task_id &&
                             queued.prompt == notice.prompt;
                    });
    if (!duplicate) {
      prompt.backlog.push_back(std::move(notice));
    }
  }

  if (prompt.active) {
    auto entry = find_task(state.tasks, prompt.current.task_id);
    if (entry == nullptr || entry->handle == nullptr ||
        task_terminal(entry->phase)) {
      close_prompt_dialog(state);
    }
    return;
  }
  if (prompt.backlog.empty()) {
    return;
  }

  auto notice = std::move(prompt.backlog.front());
  prompt.backlog.erase(prompt.backlog.begin());
  if (notice.kind == AZ_EVENT_NEEDS_PASSWORD &&
      prompt.remembered != nullptr && prompt.remembered_task == notice.task_id) {
    // "Remember for this session" answers the next prompt of the same task without
    // showing the dialog again; a wrong secret simply produces another prompt.
    auto entry = find_task(state.tasks, notice.task_id);
    if (entry != nullptr && entry->handle != nullptr) {
      az_error_info detail = {};
      detail.struct_size = sizeof(az_error_info);
      const auto bytes = prompt.remembered->bytes();
      const az_status replied = az_task_answer_ex(
          entry->handle, notice.prompt, AZ_ANSWER_PASSWORD,
          reinterpret_cast<const char *>(bytes.data()), bytes.size(), 0, &detail);
      prompt.remembered.reset();
      prompt.remembered_task = 0;
      if (replied == AZ_OK) {
        return;
      }
    }
  }
  if (notice.kind == AZ_EVENT_NEEDS_CODEPAGE) {
    // Codepage is a separate dialog (T5.7); keep the queue moving meanwhile.
    prompt.backlog.insert(prompt.backlog.begin(), std::move(notice));
    return;
  }
  open_prompt_dialog(state, std::move(notice));
}

/// @brief Build the current widget tree.
/// @param state Root state captured by the callbacks.
/// @return Root node.
[[nodiscard]] auto build_root(AppState &state) -> au::Node {
  auto side_nav = build_side_nav(state);
  auto entry_view = build_entry_view(state);
  auto details_pane = build_details_pane(state);

  // 详情面板固定 288dp，侧栏固定 224dp，条目区吃掉剩余宽度（UI_DESIGN
  // 基准窗口）。窄视口（含 200% 缩放）按断点折叠侧栏/详情，条目区优先。
  auto body = au::Row(
      {au::Show(state.show_sidebar, std::move(side_nav)), std::move(entry_view),
       au::Show(state.show_details, std::move(details_pane))});
  body.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  body.set_modifier(au::Modifier{}.expand());

  auto root = au::Column({build_tool_bar(state), std::move(body),
                          build_task_dock(state), build_status_bar(state)});
  root.set_main_axis_size(au::MainAxisSize::Max);
  root.set_cross_axis_alignment(au::CrossAxisAlignment::Stretch);
  root.set_modifier(au::Modifier{}.expand());
  // 整窗铺 `surface`：工具栏 / 状态栏 / 内容带都落在同一张表面上（UI_DESIGN 底色）。
  ThemedPanel shell(au::Node{std::move(root)}, ThemedPanel::Role::Surface);
  shell.set_modifier(au::Modifier{}.expand());

  auto dialog = std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.wizard.dialog = dialog.get();
  dialog->set_content(build_wizard(state));
  // Esc 取消：与「取消」按钮同一套清理（密钥必须先清，不能只关窗）。
  dialog->set_on_dismiss([&state] { reset_wizard(state.wizard); });

  // Dialog 必须挂在 OverlayHost 的浮层槽位，不能与基础内容并列塞进 Stack：
  // 后者的命中/焦点链不认遮罩语义（utest_dialog 的端到端形态即
  // Host(base)+overlay）。
  auto host = std::make_shared<au::OverlayHost>(au::Node{std::move(shell)});
  (void)host->add_overlay(au::Node{dialog});
  auto task_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.tasks.dialog = task_dialog.get();
  task_dialog->set_content(build_task_center(state));
  task_dialog->set_on_dismiss([&state] { state.tasks.expanded.set(false); });
  (void)host->add_overlay(au::Node{task_dialog});
  auto close_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.close_dialog = close_dialog.get();
  close_dialog->set_content(build_close_confirm(state));
  (void)host->add_overlay(au::Node{close_dialog});
  auto post_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.post_dialog = post_dialog.get();
  post_dialog->set_content(au::Node{au::Text(std::string{})});
  (void)host->add_overlay(au::Node{post_dialog});
  auto prompt_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.prompts.dialog = prompt_dialog.get();
  prompt_dialog->set_content(au::Node{au::Text(std::string{})});
  // Esc = 不回答：清掉已敲入的密码与驻留的提示。
  prompt_dialog->set_on_dismiss([&state] { reset_prompt_dialog(state); });
  (void)host->add_overlay(au::Node{prompt_dialog});
  auto report_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.report.dialog = report_dialog.get();
  report_dialog->set_content(au::Node{au::Text(std::string{})});
  (void)host->add_overlay(au::Node{report_dialog});
  auto settings_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.settings_ui.dialog = settings_dialog.get();
  settings_dialog->set_content(au::Node{au::Text(std::string{})});
  (void)host->add_overlay(au::Node{settings_dialog});
  auto risky_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.risky.dialog = risky_dialog.get();
  risky_dialog->set_content(au::Node{au::Text(std::string{})});
  // Esc = 不继续：撤掉暂存的 JobSpec 与风险清单，避免下次误用。
  risky_dialog->set_on_dismiss([&state] { reset_risky_gate(state); });
  (void)host->add_overlay(au::Node{risky_dialog});
  auto tools_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.tools.dialog = tools_dialog.get();
  tools_dialog->set_content(build_tools_dialog(state));
  (void)host->add_overlay(au::Node{tools_dialog});
  au::NotificationCenter::set_on_notification_activated(
      [&state](std::string tag) {
        constexpr const char *prefix = "aztask/";
        if (tag.rfind(prefix, 0) != 0) {
          return;
        }
        std::uint64_t id = 0;
        try {
          id = std::stoull(tag.substr(std::strlen(prefix)));
        } catch (...) {
          return;
        }
        auto entry = find_task(state.tasks, id);
        if (entry != nullptr) {
          const std::string name = state.archive.get().empty()
                                       ? entry->title
                                       : path_name(state.archive.get());
          open_error_report(state, name, entry->failures);
        }
      });
  host->set_modifier(au::Modifier{}.expand());
  apply_task_dock_layout(state);
  if (std::getenv("AURORAZIP_GUI_WIZARD_OPEN") != nullptr) {
    // 手工验收入口：AURORAZIP_GUI_WIZARD_OPEN=1 直接打开向导，
    // AURORAZIP_GUI_WIZARD_STEP=0..3 定到指定步（默认 0）。正常启动不受影响。
    if (const char *raw = std::getenv("AURORAZIP_GUI_WIZARD_STEP");
        raw != nullptr) {
      const int step = std::atoi(raw);
      state.wizard.step.set(std::clamp(step, 0, 3));
    }
    state.wizard.dialog->show();
  }
  if (std::getenv("AURORAZIP_GUI_TOOLS_OPEN") != nullptr) {
    // 手工验收入口：AURORAZIP_GUI_TOOLS_OPEN=0/1 直接打开转换/合并对话框。
    if (const char *raw = std::getenv("AURORAZIP_GUI_TOOLS_MODE");
        raw != nullptr) {
      open_tools(state, std::atoi(raw));
    } else {
      open_tools(state, 0);
    }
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

  // 图标资产：aurora 不内置，语义名与 SVG 由本应用注册；必须在建窗前一次完成。
  azgui::register_app_icons();

  // 单实例：二次启动把 URI 转交给首实例后立即退出；转交失败才降级为新实例。
  au::AppIdentity identity;
  identity.executable_path = executable_path;
  identity.arguments.assign(arguments.begin() + 1, arguments.end());
  identity.instance_key = azgui::kInstanceKey;
  const auto outcome = au::SingleInstance::instance().acquire(identity);
  if (outcome && outcome.value() == au::SingleInstanceOutcome::Forwarded) {
    return 0;
  }

  // Shell 移交（T6.2）：`--job-file <json>` 提交一个已编译任务，`--open <archive>`
  // 直接打开档案；文件读入后立即删除，JSON 里没有密码。
  std::string pending_job;
  std::string pending_open;
  {
    std::string job_file;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
      if (arguments[i] == "--job-file" && i + 1 < arguments.size()) {
        job_file = arguments[++i];
      } else if (arguments[i] == "--open" && i + 1 < arguments.size()) {
        pending_open = arguments[++i];
      } else if (pending_open.empty() && i == 1 && !arguments[i].empty() &&
                 arguments[i][0] != '-') {
        pending_open = arguments[i];
      }
    }
    if (!job_file.empty()) {
      std::ifstream in{job_file, std::ios::binary};
      if (in) {
        std::ostringstream buffer;
        buffer << in.rdbuf();
        pending_job = buffer.str();
        if (pending_job.size() >= 3 && pending_job.compare(0, 3, "\xEF\xBB\xBF") == 0) {
          pending_job.erase(0, 3);
        }
        in.close();
      }
      std::error_code ec;
      std::filesystem::remove(job_file, ec);
    }
  }

  // 本地化：先钉区域（设置 → OS 语言 → 支持档，`AURORAZIP_GUI_LOCALE` 可覆盖），
  // 再载入 AUM1 词表；状态栏初值等启动期文案依赖它，故必须早于 `AppState`。
  // 便携模式（T7.1，FR-DEP-02）：exe 同目录有 portable.flag 时配置就地存
  // `aurorazip.json`，与安装版（LOCALAPPDATA）数据隔离、并存不串。
  const std::filesystem::path exe_dir = std::filesystem::path(executable_path).parent_path();
  const bool portable = !exe_dir.empty() && std::filesystem::exists(exe_dir / "portable.flag");
  auto &boot_prefs = portable
                         ? au::preferences::Preferences::instance_at(
                               "aurorazip", exe_dir / "aurorazip.json")
                         : au::preferences::Preferences::instance("aurorazip");
  auto boot_settings = azgui::read_settings(boot_prefs);
  azgui::g_ui_locale = azgui::resolve_ui_locale(boot_settings.locale);
  (void)azgui::initialize_i18n();

  azgui::AppState state;
  state.prefs = &boot_prefs;
  state.settings = boot_settings;
  load_settings(state);
  // 最近档案走 aurora store（Preferences 同篮子持久化）；收藏用同篮子的换行列表。
  load_sidebar_lists(state, boot_prefs);
  apply_theme_mode(state);
  // 关联声明（T6.4）：按持久化 mask 幂等同步 HKCU 候选；默认程序不受影响。
  sync_file_associations(state);
  // 诊断（T7.4，FR-DEP-06/08）：崩溃转储本地落盘（便携随程序目录），使用
  // 统计仅按 `advanced.telemetry` 明示开启后记录（默认关，无路径无内容，
  // 无任何联网行为）。设置页保存路径（persist_settings）实时跟随开关。
  // 诊断根与 journal 同篮（ARCH §6）：%LOCALAPPDATA%\AuroraZip；便携随程序目录。
  const std::filesystem::path diag_root = [&] {
    if (portable) {
      return exe_dir;
    }
    char *local = nullptr;
    size_t len = 0;
    if (_dupenv_s(&local, &len, "LOCALAPPDATA") == 0 && local != nullptr) {
      std::filesystem::path root = std::filesystem::path{local} / "AuroraZip";
      free(local);
      return root;
    }
    return std::filesystem::temp_directory_path() / "AuroraZip";
  }();
  (void)az::diagnostics::install_crash_handler(diag_root / "crash", 5);
  az::diagnostics::set_usage_enabled(state.settings.telemetry);
  state.diag_usage_log = diag_root / "usage.jsonl";

  // 主题：显式钉风格档，明暗档跟随 OS。`scheme` 初值现读一次，运行期由
  // Application 的 OS 偏好回调推进；ThemeProvider 与窗口根主题两条路同时生效，
  // 保证窗口背景/标题栏与子树观感一致。
  auto theme =
      au::computed([&state] { return azgui::design_theme(state.scheme.get()); });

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
  // 窗口语言与词表区域保持一致：标题栏、系统级文本都按同一档走。
  main_window->set_locale(azgui::g_ui_locale);

  // 窄视口断点：逻辑宽度 <760 收侧栏，<1100 收详情。200% 缩放下 1180dp
  // 窗口只剩 590dp，条目区必须优先拿到宽度；每帧读窗口尺寸推进断点。
  auto apply_breakpoints = [&state](float width) {
    state.show_sidebar.set(width >= 760.0F);
    state.show_details.set(width >= 1100.0F);
    state.show_tool_test.set(width >= 760.0F);
    if (state.search_input) {
      const float search_width = width >= 760.0F ? 236.0F : 160.0F;
      state.search_input->set_modifier(
          au::Modifier{}.width(search_width).height(32.0F));
    }
  };
  apply_breakpoints(main_window->size().width);
  au::Window *main_window_ptr = main_window.get();

  auto themed = au::ThemeProvider{theme, azgui::build_root(state)};
  apply_breakpoints(main_window_ptr->size().width);  // 建树后再对齐一次搜索框宽度
  au::Node root{std::move(themed)};

  au::Application app{au::Scene{std::move(root)}, std::move(main_window)};
  state.app = &app;
  float last_width = main_window_ptr->size().width;
  // 手工验收入口：首帧后再打开/选中，避免在窗口运行前向异步队列投递。
  std::string initial_archive;
  int initial_select = -1;
  if (const char *archive = std::getenv("AURORAZIP_GUI_ARCHIVE");
      archive != nullptr && *archive != '\0') {
    initial_archive = archive;
  }
  if (const char *select = std::getenv("AURORAZIP_GUI_SELECT");
      select != nullptr && *select != '\0') {
    initial_select = std::atoi(select);
  }
  app.set_on_frame([&state, &apply_breakpoints, main_window_ptr, last_width,
                    initial_archive, initial_select, recovery_done = false,
                    pending_job, pending_open]() mutable {
    if (!recovery_done) {
      recovery_done = true;
      (void)recover_journal_tasks(state);
    }
    if (!pending_open.empty()) {
      auto path = std::move(pending_open);
      pending_open.clear();
      azgui::open_archive(state, path);
    }
    if (!pending_job.empty()) {
      auto text = std::move(pending_job);
      pending_job.clear();
      auto parsed = az::jobspec_from_json(text);
      if (parsed.ok()) {
        submit(parsed.value(), state);
      } else {
        state.status.set("cannot start the shell task");
      }
    }
    const float width = main_window_ptr->size().width;
    if (width != last_width) {
      last_width = width;
      apply_breakpoints(width);
    }
    if (!initial_archive.empty()) {
      auto path = std::move(initial_archive);
      initial_archive.clear();
      azgui::open_archive(state, path);
    }
    if (initial_select >= 0 && state.archive_loaded && state.entries != nullptr) {
      if (static_cast<std::size_t>(initial_select) < state.entries->size()) {
        state.selection.assign(1, static_cast<std::uint32_t>(initial_select));
        state.anchor = static_cast<std::uint32_t>(initial_select);
        state.anchor_valid = true;
        state.selection_version.set(state.selection_version.get() + 1);
        azgui::refresh_selection(state);
        request_preview(state);
      }
      initial_select = -1;
    }
  });
  start_task_poller(state, app);

  // 转交来的 URI/JobSpec 目前只落到状态行；真正的导入/解包路由在 T6.2。
  au::SingleInstance::instance().set_on_uri_received(
      [&state](std::string_view uri) {
        state.status.set(azgui::tr_text(az::msg::ui::status::forwarded(std::string{uri})));
      });

  // 关窗闸门：无运行中任务直接放行；有任务时撤销关闭并抬出两选一确认
  // （取消任务并退出 / 留在窗口）。Dialog 自行解析宿主权威焦点作用域（AI-010）。
  app.set_on_close_requested(
      [&state](au::WindowId id, au::CloseRequestSource) -> bool {
        if (!state.task_running || !state.settings.confirm_close) {
          return true;
        }
        state.close_window_id = id;
        state.status.set(azgui::tr_text(az::msg::ui::status::close_pending()));
        if (auto *dialog = state.close_dialog; dialog != nullptr) {
          dialog->show();
        }
        return false;
      });

  // OS 明暗切换：只有「跟随系统」时接管；显式浅/深色不被系统偏好覆盖。
  app.set_on_os_color_scheme(
      [&state](au::ColorScheme next) {
        if (state.settings.theme == azgui::ThemeMode::System) {
          state.scheme.set(next);
        }
      });
  app.refresh_os_color_scheme();
  state.scheme.set(app.os_color_scheme_state().get());

  app.run();
  stop_task_poller(state);
  // 正常关窗：本次会话的 journal 已不再需要续接（FR-GUI-11）。
  azgui::journal::erase_all(azgui::journal::default_dir());
  // 拖出暂存目录整棵删除（物化文件只在拖放期间有意义）。
  {
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::temp_directory_path(ec) / "AuroraZip-drag", ec);
  }
  // 预览临时目录整棵删除（解压副本只在本次会话内用于解码/读文本）。
  if (!state.preview.temp_root.empty()) {
    std::error_code ec;
    std::filesystem::remove_all(az::io::to_path(state.preview.temp_root), ec);
  }
  au::SingleInstance::instance().release();
  return 0;
}
