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
#include <ctime>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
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
#include "aurora/app/scheduler.h"
#include "aurora/aurora.h"
#include "aurora/state/async.h"

#include "az/az_api.h"
#include "az/crypto/password.h"
#include "az/io/path.h"
#include "az/jobspec.h"
#include "az/version.h"
#include "gui/archive_io.h"
#include "gui/entry_index.h"
#include "gui/task_model.h"
#include "gui/wizard_model.h"

namespace azgui {

namespace fs = std::filesystem;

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
  au::State<int> input_revision{0}; ///< 选中集合变化的响应式世代

  std::vector<std::string> inputs;  ///< 主线程持有的输入路径集合
  au::Dialog *dialog = nullptr;     ///< 非拥有；覆盖层根
  au::Widget *scene_root = nullptr; ///< 非拥有；打开/关闭后请求整树重排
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
  std::mutex message_mutex;
  std::string message;
  std::vector<PromptNotice> prompts;  ///< guarded by message_mutex

  void observe(const az_event_info &event) {
    if (event.struct_size != sizeof(az_event_info)) {
      return;
    }
    if (event.kind == AZ_EVENT_PROGRESS || event.kind == AZ_EVENT_ITEM_DONE) {
      done.store(event.done, std::memory_order_relaxed);
      total.store(event.total, std::memory_order_relaxed);
      saw_progress.store(true, std::memory_order_relaxed);
    }
    if ((event.kind == AZ_EVENT_ERROR || event.kind == AZ_EVENT_WARNING) &&
        event.message != nullptr) {
      std::lock_guard<std::mutex> lock(message_mutex);
      message = event.message;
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
  std::chrono::steady_clock::time_point started{};
};

/// @brief Reactive slots for one fixed TaskDock row.
struct TaskRowView {
  au::State<std::string> title{std::string{"No tasks"}};
  au::State<std::string> meta{std::string{"Tasks you start appear here."}};
  au::State<double> fraction{0.0};
  au::State<bool> paused{false};
  au::State<bool> visible{true};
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
  std::array<TaskRowView, kMaxRows> rows;
  std::array<TaskRowView, kFullRows> full_rows;
  au::Widget *dock_card = nullptr;
  /// @brief Expanded task-centre window (UI_DESIGN #s-tasks).
  au::Dialog *dialog = nullptr;
  au::Widget *full_scene_root = nullptr;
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
  au::State<int> overwrite_choice{0}; ///< 0 keep newer, 1 replace, 2 skip, 3 rename
  au::State<bool> apply_to_all{true};
  au::State<std::string> error{std::string{}};
  au::Dialog *dialog = nullptr;
  au::Widget *scene_root = nullptr;
  au::Widget *focus_target = nullptr; ///< first control to focus when the dialog opens
  /// @brief Secret kept for this task only (session memory, wiped on close).
  std::shared_ptr<az::SecureBuffer> remembered;
  std::uint64_t remembered_task = 0;
};

/// @brief Application root state (codespec/specification/03 §3).
struct AppState {
  au::State<std::string> status{std::string{"No archive selected."}};
  au::State<std::string> archive{std::string{}};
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
  /// @brief 任务中心（T5.5）。
  TaskCenterState tasks;
  /// @brief 密码 / 覆盖反向交互对话框（T5.6）。
  PromptState prompts;
  /// @brief 关窗三选一确认浮层（非拥有）。
  au::Dialog *close_dialog = nullptr;
  au::Widget *close_scene_root = nullptr;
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

/// @brief 打开一份档案：后台读条目，回主线程换列表（03-gui.md §3）。
void open_archive(AppState &state, const std::string &path);

/// @brief 打开压缩向导；`inputs` 非空时预填输入集合（拖入即压缩）。
void open_compress_wizard(AppState &state, std::vector<std::string> inputs = {});

/// @brief 选中集合变化后按同一排列重建行（不重排）。
void refresh_selection(AppState &state);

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

/// @brief Drain Needs* events into the reverse-prompt dialog (T5.6).
void refresh_prompts(AppState &state);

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
}

/// @brief Reflow the two-row dock and the expanded task-centre window.
void apply_task_dock_layout(AppState &state) {
  auto &center = state.tasks;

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
  az_task handle = az_job_from_json(job.to_json().c_str(), &detail);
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
  entry->sink = std::make_shared<TaskEventSink>();
  if (handle == nullptr) {
    entry->phase = azgui::TaskPhase::Failed;
    entry->message =
        detail.message != nullptr ? detail.message : "cannot build the task";
  }
  center.entries.push_back(entry);
  state.submissions.set(state.submissions.get() + 1);
  if (handle == nullptr) {
    state.status.set(entry->title + " -> " + entry->message);
  } else {
    state.status.set("Queued: " + entry->title);
  }
  refresh_task_center(state);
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
    const au::Color color = role_ == Role::Surface           ? roles.surface
                            : role_ == Role::PrimaryContainer ? roles.primary_container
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
      wizard.input_revision.set(wizard.input_revision.get() + 1);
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
        wizard.input_revision.set(1);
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
        (void)wizard.input_revision.get();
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
    state.status.set(std::to_string(wizard.inputs.size()) + " input(s) dropped -- review the wizard");
  }
  wizard.step.set(0);
  wizard.error.set(std::string{});
  auto *dialog = wizard.dialog;
  auto *root = wizard.scene_root;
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
    au::file_dialog::Options options;
    options.title = "Open archive";
    auto picked = au::file_dialog::open_file(options);
    if (picked && !picked.value().empty()) {
      open_archive(state, picked.value().front());
    }
  });

  auto add_button = au::Button(std::string{"Add"});
  add_button.set_on_click([&state] { open_compress_wizard(state); });

  auto extract_button = au::Button(std::string{"Extract"});
  extract_button.set_on_click([&state] {
    if (state.archive.get().empty()) {
      state.status.set(std::string{"Open an archive first"});
      return;
    }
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
/// @brief 条目行的列单元（名称弹性 / 大小 92 / 压缩后 92 / 修改时间 104 / 标志 28）。
/// @param cells 五列文本。
/// @return 单元节点，交给 `EntryDragRow` 或 `entry_row` 组装。
[[nodiscard]] auto entry_row_cells(const std::vector<std::string> &cells) -> std::vector<au::Node> {
  const std::array<float, 5> widths{0.0F, 92.0F, 92.0F, 104.0F, 28.0F};
  std::vector<au::Node> children;
  children.reserve(cells.size());
  for (std::size_t i = 0; i < cells.size() && i < widths.size(); ++i) {
    au::Text cell(au::TextProps().set_content(cells[i]).set_font_size(13.0F));
    cell.set_modifier(i == 0 ? au::Modifier{}.expand()
                             : au::Modifier{}.width(widths[i]));
    children.emplace_back(std::move(cell));
  }
  return children;
}

[[nodiscard]] auto entry_row(const std::vector<std::string> &cells) -> au::Node {
  au::Row row(entry_row_cells(cells));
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

/// @brief 选中集合变化后按同一排列重建行（不重排）。
/// @param state Root state。
void refresh_selection(AppState &state) {
  if (state.entry_list == nullptr || state.last_order.empty()) {
    return;
  }
  apply_entry_order(state, state.last_order);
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
    // 挂一个空 clickable：命中链由「自身可点击」进入本行，落点查询与指针事件才会
    // 落到行上（单元格 Text 不再成为命中目标）。选择逻辑在自己的 on_pointer_event 里。
    set_modifier(au::Modifier{}.height(32.0F).clickable([] {}));
  }

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override {
    return "EntryDragRow";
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
      state->status.set(std::string{"Dragged out to the drop target"});
      break;
    case au::SystemDragOutcome::Cancelled:
      state->status.set(std::string{"Drag cancelled"});
      break;
    case au::SystemDragOutcome::Rejected:
      state->status.set(std::string{"The drop target refused the files"});
      break;
    case au::SystemDragOutcome::Failed:
      state->status.set(std::string{"Drag failed; see the status log"});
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
};

/// @brief 把一份下标排列装进虚拟列表（只换 builder，不复制条目）。
void apply_entry_order(AppState &state, std::vector<std::uint32_t> order) {
  auto source = state.entries;
  const int count = static_cast<int>(order.size());
  state.visible_entries.set(count);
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
          return entry_row({"", "", "", "", ""});
        }
        const std::uint32_t source_index = order[static_cast<std::size_t>(index)];
        auto row = std::make_shared<EntryDragRow>(
            entry_row_cells(entry_cells((*source)[static_cast<std::size_t>(source_index)])),
            state, source_index);
        const bool selected =
            std::find(state.selection.begin(), state.selection.end(), source_index) != state.selection.end();
        if (!selected) {
          return au::Node{std::move(row)};
        }
        // 选中行铺 primary_container 底色，与未选中行形成整行对比。
        ThemedPanel panel(au::Node{std::move(row)}, ThemedPanel::Role::PrimaryContainer, 4.0F);
        return au::Node{std::move(panel)};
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
  state.archive.set(path);
  state.status.set("Reading " + path_name(path) + " ...");
  auto secret = state.archive_secret;
  auto task = au::async([path, secret]() { return list_archive(path, secret.get()); });
  task.then([&state, path](const au::Result<ArchiveListResult> &outcome) {
    if (!outcome) {
      state.status.set(path_name(path) + ": cannot read the archive");
      return;
    }
    const ArchiveListResult &listed = outcome.value();
    auto holder = std::make_shared<std::vector<EntryInfo>>();
    if (listed.error.empty()) {
      *holder = listed.entries;
    }
    state.entries = holder;
    state.selection.clear();
    state.anchor_valid = false;
    state.archive_loaded = listed.error.empty();
    if (listed.error.empty()) {
      state.status.set(std::to_string(holder->size()) + " entries in " + path_name(path));
    } else {
      state.status.set(path_name(path) + ": " + listed.error);
    }
    refresh_entries_async(state);
  });
}

/// @brief 拖入落点：档案 → 打开；其余 → 压缩向导预填（03-gui.md §4）。
/// @param state Root state。
/// @param paths 拖入的本地路径。
void handle_dropped_paths(AppState &state, std::vector<std::string> paths) {
  if (paths.empty()) {
    state.status.set(std::string{"Drop contained no local files"});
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
      target_state->status.set(std::string{"drop: cannot read the file list"});
      return;
    }
    handle_dropped_paths(*target_state, files.value());
  });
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
      : au::LazyList(0, [](int) -> au::Node { return entry_row({"", "", "", "", ""}); }, 32.0F),
        state_(&state) {}

  /// @brief 控件类型名。
  /// @return 字符串字面量。
  [[nodiscard]] auto type_name() const -> const char * override { return "EntryList"; }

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

  // 空态提示：没开档案时告诉用户「拖文件进来压缩 / 拖档案进来浏览」，这也正是
  // 条目区落点接受面（EntryList）的位置。
  auto empty_hint = au::Text(au::TextProps()
                                 .set_content(au::computed([count = state.visible_entries,
                                                            archive = state.archive] {
                                   if (count.get() > 0) {
                                     return au::LocalizedString{};
                                   }
                                   return au::LocalizedString{
                                       archive.get().empty()
                                           ? "No archive open - drop files here to compress, or drop an archive to browse it."
                                           : "No entries match the current filter."};
                                 }))
                                 .set_font_size(13.0F));
  empty_hint.set_modifier(au::Modifier{}.padding(au::EdgeInsets{.left = 0.0F, .top = 12.0F, .right = 0.0F, .bottom = 0.0F}));

  auto column = au::Column({au::Node{std::move(header)}, au::Node{std::move(empty_hint)},
                            au::Node{std::move(list_holder)}});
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
        return paused.get() ? "Resume" : "Pause";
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

  auto row_widget =
      au::Row({info_node, pause_node, cancel_node});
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
            return au::LocalizedString{
                "Task dock  [" + std::to_string(active.get()) + "/10 active, " +
                std::to_string(queued.get()) + " queued]"};
          }))
          .set_font_size(12.0F));

  auto expand = au::Button(std::string{"Expand"});
  expand.set_on_click([&state] {
    auto *dialog = state.tasks.dialog;
    auto *root = state.tasks.full_scene_root;
    state.tasks.expanded.set(true);
    apply_task_dock_layout(state);
    // aurora-issue: AI-008 —— Dialog 开合不能在按钮回调栈里同步做。
    au::detail::post_to_main([dialog, root] {
      if (dialog != nullptr) {
        dialog->show();
      }
      if (root != nullptr) {
        root->invalidate_subtree_caches();
        root->mark_needs_layout();
      }
    });
  });
  auto expand_node = au::Node{std::move(expand)};
  expand_node.widget().set_modifier(au::Modifier{}.height(28.0F).width(76.0F));

  auto clear = au::Button(std::string{"Clear done"});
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
  return au::Node{std::move(outer)};
}

/// @brief Build the expanded task-centre window (UI_DESIGN #s-tasks).
/// @param state Root state.
/// @return Window content node.
[[nodiscard]] auto build_task_center(AppState &state) -> au::Node {
  auto title = au::Text(
      au::TextProps().set_content(std::string{"Task center"}).set_font_size(16.0F));
  auto count = au::Text(
      au::TextProps()
          .set_content(au::computed([submitted = state.tasks.submitted] {
            return au::LocalizedString{"Today · " +
                                       std::to_string(submitted.get()) + " items"};
          }))
          .set_font_size(12.0F));
  auto close = au::Button(std::string{"X"});
  close.set_modifier(au::Modifier{}.width(32.0F).height(28.0F));
  close.set_on_click([&state] {
    auto *dialog = state.tasks.dialog;
    auto *root = state.tasks.full_scene_root;
    state.tasks.expanded.set(false);
    au::detail::post_to_main([dialog, root] {
      if (dialog != nullptr) {
        dialog->close();
      }
      if (root != nullptr) {
        root->invalidate_subtree_caches();
        root->mark_needs_layout();
      }
    });
  });
  auto title_row = au::Row({au::Node{std::move(title)}, au::Node{au::Spacer()},
                            au::Node{std::move(count)},
                            au::Node{std::move(close)}});
  title_row.set_gap(10.0F);
  title_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
  title_row.set_modifier(au::Modifier{}.height(38.0F));

  auto cancel_all = au::Button(std::string{"Cancel all"});
  cancel_all.set_modifier(au::Modifier{}.height(28.0F).width(96.0F));
  cancel_all.set_on_click([&state] { cancel_all_tasks(state); });
  auto clear = au::Button(std::string{"Clear done"});
  clear.set_modifier(au::Modifier{}.height(28.0F).width(96.0F));
  clear.set_on_click([&state] { clear_finished_tasks(state); });
  auto tools = au::Row({au::Node{au::Text(
                            au::TextProps()
                                .set_content(std::string{"All tasks"})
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

/// @brief Close-with-tasks confirmation content (T5.1 three-way folded to two
/// real choices: cancel tasks and close, or stay).
[[nodiscard]] auto build_close_confirm(AppState &state) -> au::Node {
  auto title = au::Text(au::TextProps()
                            .set_content(std::string{"Tasks are still running"})
                            .set_font_size(16.0F));
  auto body = au::Text(au::TextProps()
                           .set_content(std::string{
                               "Closing now would lose their progress. Cancel "
                               "the running and queued tasks, then close?"})
                           .set_font_size(12.0F));
  auto cancel = au::Button(std::string{"Cancel tasks & close"});
  cancel.set_on_click([&state] {
    state.close_when_idle = true;
    cancel_all_tasks(state);
    if (auto *dialog = state.close_dialog; dialog != nullptr) {
      au::detail::post_to_main([dialog, root = state.close_scene_root] {
        dialog->close();
        if (root != nullptr) {
          root->invalidate_subtree_caches();
          root->mark_needs_layout();
        }
      });
    }
  });
  auto stay = au::Button(std::string{"Stay"});
  stay.set_on_click([&state] {
    if (auto *dialog = state.close_dialog; dialog != nullptr) {
      au::detail::post_to_main([dialog, root = state.close_scene_root] {
        dialog->close();
        if (root != nullptr) {
          root->invalidate_subtree_caches();
          root->mark_needs_layout();
        }
      });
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

/// @brief Unix seconds -> local `YYYY-MM-DD` for the conflict comparison.
[[nodiscard]] auto format_mtime(std::uint64_t seconds) -> std::string {
  if (seconds == 0) {
    return "unknown time";
  }
  std::time_t stamp = static_cast<std::time_t>(seconds);
  std::tm local{};
#ifdef _WIN32
  if (localtime_s(&local, &stamp) != 0) {
    return "unknown time";
  }
#else
  if (localtime_r(&stamp, &local) == nullptr) {
    return "unknown time";
  }
#endif
  char text[16] = {};
  std::strftime(text, sizeof(text), "%Y-%m-%d", &local);
  return text;
}

/// @brief Small comparison card for one side of a name conflict.
[[nodiscard]] auto conflict_card(const std::string &heading, const std::string &name,
                                 std::uint64_t mtime, const std::string &relative)
    -> au::Node {
  auto title = au::Text(au::TextProps().set_content(heading).set_font_size(11.0F));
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

/// @brief Reverse-prompt actions (implemented below the dialog builder).
void submit_prompt_password(AppState &state);
void submit_prompt_overwrite(AppState &state);
void cancel_prompt_task(AppState &state);
void close_prompt_dialog(AppState &state);

/// @brief Reverse-prompt content, rebuilt for every Needs* event.
[[nodiscard]] auto build_prompt_content(AppState &state) -> au::Node {
  auto &prompt = state.prompts;
  const PromptNotice &notice = prompt.current;

  auto title = au::Text(au::TextProps()
                            .set_content(std::string{notice.kind == AZ_EVENT_NEEDS_PASSWORD
                                                         ? "Input password"
                                                         : "File already exists"})
                            .set_font_size(16.0F));
  auto file_name = au::Text(
      au::TextProps().set_content(path_name(notice.item)).set_font_size(13.0F));
  auto detail = au::Text(au::TextProps()
                             .set_content(notice.kind == AZ_EVENT_NEEDS_PASSWORD
                                              ? notice.message
                                              : std::string{"1 name conflict"})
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
            .set_content(std::string{"Remember for this session (memory only)"})
            .set_font_size(12.0F));
    auto remember_row =
        au::Row({au::Node{std::move(remember)}, au::Node{std::move(remember_label)}});
    remember_row.set_gap(8.0F);
    remember_row.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    auto security = au::Text(
        au::TextProps()
            .set_content(std::string{
                "Passwords never enter logs, task snapshots or crash dumps (I-4)."})
            .set_font_size(11.0F));
    auto error = au::Text(au::TextProps()
                              .set_content(au::computed([&prompt] {
                                return au::LocalizedString{prompt.error.get()};
                              }))
                              .set_font_size(11.0F));
    children.push_back(au::Node{std::move(password_node)});
    children.push_back(au::Node{std::move(remember_row)});
    children.push_back(au::Node{std::move(security)});
    children.push_back(au::Node{std::move(error)});
  } else {
    auto target = au::Text(au::TextProps()
                               .set_content(notice.target)
                               .set_font_size(11.0F)
                               .set_soft_wrap(true)
                               .set_max_lines(2)
                               .set_overflow(au::TextOverflow::Ellipsis));
    auto newer = notice.existing_mtime >= notice.entry_mtime ? "newer" : "older";
    auto extracted_newer =
        notice.entry_mtime >= notice.existing_mtime ? "newer" : "older";
    auto cards = au::Row(
        {conflict_card("Current file", path_name(notice.item),
                       notice.existing_mtime, newer),
         au::Node{au::Text(au::TextProps()
                               .set_content(std::string{"vs"})
                               .set_font_size(11.0F))},
         conflict_card("From archive", path_name(notice.item),
                       notice.entry_mtime, extracted_newer)});
    cards.set_gap(10.0F);
    cards.set_cross_axis_alignment(au::CrossAxisAlignment::Center);
    auto choices = au::RadioGroup(
        {"Keep the newer file", "Replace the existing file",
         "Keep the existing file (skip this entry)", "Rename to keep both"},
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
            .set_content(std::string{"Apply to all remaining conflicts"})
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

  auto cancel = au::Button(std::string{"Cancel task"});
  cancel.set_on_click([&state] { cancel_prompt_task(state); });
  auto confirm = au::Button(
      std::string{notice.kind == AZ_EVENT_NEEDS_PASSWORD ? "OK" : "Continue"});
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

/// @brief Close the prompt dialog without answering (main thread).
void close_prompt_dialog(AppState &state) {
  auto *dialog = state.prompts.dialog;
  auto *root = state.prompts.scene_root;
  if (dialog == nullptr || state.prompts.closing) {
    return;
  }
  state.prompts.closing = true;
  // aurora-issue: AI-008 —— Dialog 开合不能在按钮回调栈里同步做。
  au::detail::post_to_main([&state, dialog, root] {
    if (state.app != nullptr) {
      state.app->focus().pop_scope();
    }
    dialog->close();
    state.prompts.active = false;
    state.prompts.closing = false;
    state.prompts.focus_target = nullptr;
    state.prompts.current = PromptNotice{};
    state.prompts.password.set(std::string{});
    state.prompts.error.set(std::string{});
    if (root != nullptr) {
      root->invalidate_subtree_caches();
      root->mark_needs_layout();
    }
  });
}

/// @brief Answer the parked password prompt (main thread).
void submit_prompt_password(AppState &state) {
  auto &prompt = state.prompts;
  const std::string &text = prompt.password.get();
  if (text.empty()) {
    prompt.error.set(std::string{"Password cannot be empty."});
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
  prompt.error.set(std::string{});
  prompt.remember.set(true);
  prompt.overwrite_choice.set(0);
  prompt.apply_to_all.set(true);
  auto *dialog = prompt.dialog;
  auto *root = prompt.scene_root;
  if (dialog == nullptr) {
    prompt.active = false;
    return;
  }
  // 内容按事件重建；show() 与换内容同批执行，避免焦点作用域与旧控件树错位。
  au::detail::post_to_main([&state, dialog, root] {
    // Dialog 的 show/close 只认派发栈里的 FocusManager；主队列回调不在派发栈内，
    // 直接压/弹窗口宿主的真实焦点管理器，否则 Tab 与输入会留在工具栏（AI-010）。
    dialog->set_content(build_prompt_content(state));
    if (state.app != nullptr) {
      state.app->focus().push_scope(dialog);
    }
    dialog->show();
    if (state.app != nullptr && state.prompts.focus_target != nullptr) {
      auto *target = state.prompts.focus_target;
      const std::uint64_t prompt_id = state.prompts.current.prompt;
      // 新内容还没有布局，立即 set_focus 会被可见性/命中判定拒绝；等一帧后再聚焦。
      state.app->scheduler().set_timeout(std::chrono::milliseconds{80}, [&state, target, prompt_id] {
        if (state.prompts.active && state.prompts.current.prompt == prompt_id &&
            target != nullptr) {
          state.app->focus().set_focus(target);
        }
      });
    }
    if (root != nullptr) {
      root->invalidate_subtree_caches();
      root->mark_needs_layout();
    }
  });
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
  auto task_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.tasks.dialog = task_dialog.get();
  state.tasks.full_scene_root = host.get();
  task_dialog->set_content(build_task_center(state));
  (void)host->add_overlay(au::Node{task_dialog});
  auto close_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.close_dialog = close_dialog.get();
  close_dialog->set_content(build_close_confirm(state));
  (void)host->add_overlay(au::Node{close_dialog});
  auto prompt_dialog =
      std::make_shared<au::Dialog>(au::Node{au::Text(std::string{})});
  state.prompts.dialog = prompt_dialog.get();
  state.prompts.scene_root = host.get();
  prompt_dialog->set_content(au::Node{au::Text(std::string{})});
  (void)host->add_overlay(au::Node{prompt_dialog});
  host->set_modifier(au::Modifier{}.expand());
  state.wizard.scene_root = host.get();
  state.close_scene_root = host.get();
  apply_task_dock_layout(state);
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
  state.app = &app;
  start_task_poller(state, app);

  // 手工验收入口：AURORAZIP_GUI_ARCHIVE 在首帧后打开该档案（真实条目入列）。
  // 不能用启动期同步调用：`au::async` 的结果要主循环在岗才能回投。
  if (const char *archive = std::getenv("AURORAZIP_GUI_ARCHIVE");
      archive != nullptr && *archive != '\0') {
    const std::string path{archive};
    app.scheduler().set_timeout(std::chrono::milliseconds{50},
                                [&state, path] { azgui::open_archive(state, path); });
  }

  // 转交来的 URI/JobSpec 目前只落到状态行；真正的导入/解包路由在 T6.2。
  au::SingleInstance::instance().set_on_uri_received(
      [&state](std::string_view uri) {
        state.status.set(std::string{"Forwarded request: "} + std::string{uri});
      });

  // 关窗闸门：无运行中任务直接放行；有任务时撤销关闭并抬出两选一确认
  // （取消任务并退出 / 留在窗口）。开合按 AI-008 投递到下一帧。
  app.set_on_close_requested(
      [&state](au::WindowId id, au::CloseRequestSource) -> bool {
        if (!state.task_running) {
          return true;
        }
        state.close_window_id = id;
        state.status.set(std::string{"Tasks are running. Confirm before exit."});
        auto *dialog = state.close_dialog;
        auto *root = state.close_scene_root;
        au::detail::post_to_main([dialog, root] {
          if (dialog != nullptr) {
            dialog->show();
          }
          if (root != nullptr) {
            root->invalidate_subtree_caches();
            root->mark_needs_layout();
          }
        });
        return false;
      });

  // OS 明暗切换：应用级状态是唯一去重源，主题 State 由它推进。
  app.set_on_os_color_scheme(
      [scheme](au::ColorScheme next) { scheme.set(next); });
  app.refresh_os_color_scheme();
  scheme.set(app.os_color_scheme_state().get());

  app.run();
  stop_task_poller(state);
  // 拖出暂存目录整棵删除（物化文件只在拖放期间有意义）。
  {
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::temp_directory_path(ec) / "AuroraZip-drag", ec);
  }
  au::SingleInstance::instance().release();
  return 0;
}
