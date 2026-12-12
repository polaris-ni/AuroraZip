# 分册 03 · GUI 主程序设计（aurorazip-gui.exe）

> 覆盖需求：FR-GUI-01…14、NFR-ACC、NFR-L10N 界面侧。
> 框架：aurora C++20 静态库；范式：声明式 + 响应式（State/computed/effect、单向数据流）。
> 硬约束：UI 单线程；引擎事件经 `au::async` 回投主线程后才写 `State`（../ARCHITECTURE.md I-3）。

---

## 1 应用骨架

```cpp
au::App app;
app.title(az::tr(msg::app_title)).size(1180, 760)
   .view(ThemeProvider{ resolve_theme(), build_root_scene() })
   .run();
```

- 主题档显式钉 `ThemeStyle::Windows`（macOS/Linux 对应档）避免首帧风格探测（启动预算 §../ARCHITECTURE.md 9）；浅/深/跟随系统三态经 `os_color_scheme_state()` 订阅 + `set_os_color_scheme`（aurora:specification/07-environment-modifier.md theming），切换无需重启（FR-GUI-08）。
- 单实例：`SingleInstance::acquire("aurorazip.gui")`；二次启动（双击档案/右键）把 URI/JobSpec 转发给已运行实例（aurora:specification/06-app-platform.md §8.13）。
- 关窗闸门 `set_on_close_requested`：有运行中任务时询问「最小化到托盘 / 取消任务后退出 / 取消」。

## 2 界面结构

```text
MainWindow
├─ TitleBar(CSD) / MenuBar(NativeMenuBar 安装, 自绘回落)
├─ ToolBar[解压▾ 添加 测试 查看 删除 | 搜索框]
├─ Body(Row, 零分隔)
│   ├─ SideNav(224dp, 收藏/最近/文件系统树 TreeView)   FR-GUI-01
│   ├─ EntryView(弹性)                                 FR-GUI-01/02
│   │    ListView(列: 名称弹性/大小 92/压缩后 92/时间 104/属性 28) ⇄ GridView(预览)
│   └─ DetailsPane(288dp, 属性面板/预览, Show 折叠)    FR-GUI-13/06
├─ TaskDock(任务中心条, Badge 计数, Drawer 展开列表)     FR-GUI-05
└─ StatusBar(选中统计/磁盘空间/进度摘要)
辅助窗口/浮层: CompressWizard(Dialog 多页 Stepper) · ToolsDialog(转换/合并) ·
PasswordDialog · OverwriteDialog · SettingsWindow(独立窗口, TabBar) ·
ErrorReportPanel · ToastHost
```

主界面按 `codespec/UI_DESIGN.html` v2 的零分隔固定三栏落地：侧栏 224dp、详情 288dp、条目区吃剩余宽度，不设 `Splitter`（2026-12-08 用户决策）；窗口基准 1180×760 逻辑 dp，色板取设计稿明暗两列令牌。

各区域当前实现（`src/gui/main.cpp`，图标资产 `src/gui/icons.{h,cpp}`）：

| 区域 | 实现要点 |
| --- | --- |
| 工具栏（48dp） | 主按钮「Extract ▾」+ tonal「Add to archive…」+ tonal「Test」+ ghost 垃圾桶；弹性空白后接 236×32 胶囊搜索框、任务中心、工具与设置图标按钮。左右 12dp、项间 8dp |
| 侧栏（224dp） | `RECENT` 段固定 6 个槽位绑 `au::RecentDocuments`（新→旧、去重置顶、Preferences 持久化，打开成功即记录，空态 `No recent archives`）；`FAVORITES` 段固定 6 个槽位，存同一 Preferences 篮子的换行路径表，详情标题栏星标按钮切换当前档案收藏，空态 `No favorites yet`；`THIS PC` 段按 `fs::exists` 探测 C..Z 盘符生成导航项。项高 30dp、9dp 内边距、选中铺 `primary_container` |
| 条目区 | 列宽 名称弹性 / 大小 92 / 压缩后 92 / 时间 104 / 锁 28（大小与压缩后右对齐、各留 8dp 尾距）；行高 32dp、类型图标 16dp、目录名带 `/`、加密条目锁图标 12dp 取警示色；行底自绘并左右内缩 8dp（选中 `primary_container`、悬停 `roles.hover`、圆角 8）；页脚「N items - X in total」+ 拖出提示 |
| 详情面板（288dp） | 标题 `Details` + 星标收藏按钮（切换当前档案收藏）+ 160dp `container_high` 预览卡（`No preview` 居中）；名称随选中变化（空选中退到档案名）；键值行 Size/Packed/Modified/Type/Format/Entries/Encrypted + 可选注释块，空选中时显示档案级属性（元数据总大小/压缩后字节/存档时间/`Archive`/容器格式/条目数/注释，来自 `az_archive_meta_read`） |
| 状态栏（34dp） | 左：档案名与条目数或错误文案；右：选中摘要（`N selected - X`）、磁盘余量、编码 `UTF-8` |
| 任务 dock | 圆角 14 卡片，`entries` 为空时整块 `au::Show(false)` 隐藏 |

工具栏与状态栏的排版改用自写 `bar_node()`（`au::Row` + `MainAxisSize::Max`），不复用 `au::ToolBar`/`au::StatusBar`——后者子项无界宽测量且无 flex，右端分组会被推出可视区（`docs/aurora-issues.md` AI-014）。图标为应用侧注册的 SVG 语义集（23 个名），受内置光栅器能力限制只用基本图元、样式逐元素注入、源色纯白（AI-013）。文案全部经 `i18n/*.json` 词表（`az::msg::ui::*`，硬规则 11），表格中的英文写法即词表基准值，中文看 `messages_zh-Hans-CN.json`（详见 §7）。

## 3 状态层设计

应用级 store 均为 `au::State`，视图用 `computed` 派生，**没有命令式刷新**：

| State | 内容 | 关键需求 |
| --- | --- | --- |
| `archive_repo` : `Resource<ArchiveView>` | 当前档案加载三态（Loading/Ready/Failed→空态/骨架/错误引导文案） | FR-GUI-14 |
| `entries` : `ReadOnlyState<vector<EntryInfo>>` + `filter/computed`(排序/搜索/路径过滤派生) | 条目源数据 | FR-GUI-01/02 |
| `selection` : `State<SelectionSet>` | 单选/ctrl/shift/框选 | — |
| `tasks` : `State<std::vector<TaskInfo>>` | 任务中心（引擎事件回投后更新） | FR-GUI-05 |
| `prefs` : `Preferences::watch<T>(key)` 族 | 即改即生效 | FR-GUI-07 |

当前实现（T5.7）：`entries` 由 `open_archive` 在后台线程经 `azgui::list_archive`（`az_archive_list`）填成 `shared_ptr<const vector<EntryInfo>>` 后换表，失败时空表 + 状态栏写错误文案（`archive_repo` 三态的最小落点；Loading 期间列表保留上一份、`status` 行写 `Reading <name> …`）；`selection` 落为 `vector<uint32_t>` 源下标，单击单选、Ctrl 增删、Shift 从锚点按可见顺序连选，变化时按 `last_order` 原地重建行而不重排；框选仍属 P1。

### AZ-GUI-02 · 大档案虚拟列表（P0 性能项）

条目视图**必须**用 `LazyList`（`item_extent=32`，对齐 `UI_DESIGN.html` v2 的 32dp 行高；`cache_extent≈2 屏`）或 `GridView`；`ListView/DataTable/TreeView` 是全量实例化，仅用于侧栏树与小面板（千级以内）——aurora 明确契约：数据变更 `invalidate_items()`、总数变化 `set_count()`、搜索后重挂 `ItemBuilder`（aurora:specification/04-widget.md）。10 万条目验收（FR-GUI-02）路径：`entries` 源 vector 一次装填并由 `shared_ptr<const>` 共享 → LazyList 只物化可见行 → 增量搜索用后台 `au::async` 算命中集（`build_entry_order` 只产出 `uint32_t` permutation，不复制条目），回主线程后换 `ItemBuilder` 索引表并丢弃过期世代结果，≤ 1 s。列头排序只改 permutation；同键按源序稳定。外部异步结果换表后的重排依赖场景根显式 `invalidate_subtree_caches()` + `mark_needs_layout()`（aurora-issue AI-007，框架入口待补）。当前实现见 `src/gui/entry_index.{h,cpp}` 与 `src/gui/main.cpp`；10 万条目模型验收为 `utest_gui_entries`（过滤 8.7 ms、按大小排序 4.7 ms、按名称排序 143.6 ms），界面侧可用 `AURORAZIP_GUI_STRESS=100000` 复现真实 LazyList 滚动/搜索。

## 4 交互流

- **压缩向导**（FR-GUI-04）：Stepper 分区（目标/格式→级别预设→密码→分卷→高级折叠）；每步表单用 `Form/FormField` + `validate`；「高级」面板逐项映射 JobSpec 字段，页尾实时渲染等价 CLI 命令（CLI 分册 §8 复用反序列化器）；`Resource` 驱动的体积估算(P1)显示于底栏。当前实现：纯模型 `src/gui/wizard_model.{h,cpp}`（`WizardFormat` 仅 zip/7z/tar/zstd 四种可创建格式，不列 ZipCrypto/RAR；`validate_wizard` 逐字段校验扩展名、输入、密码一致性、分卷 `700m/4g`、线程 0..256、字典 64k..1g、级别 0..9；`build_wizard_job` 编译 `AzAction::Add`；`render_cli_command` 只反显裸 `-p`，命令串不含明文密码），测试 `tests/utest_gui_wizard.cpp`。界面在 `src/gui/main.cpp`，720dp `Dialog` 挂在 `OverlayHost` 浮层，自绘四步轨 `WizardStepRail`；第 1 步输出路径+格式+输入集合，第 2 步级别/固实+Advanced（线程/字典/包含/排除），第 3 步 AES-256 + 密码/确认，第 4 步分卷/完成后动作/注释；页尾 Back/Cancel/Next（末步 Start）。密码只在提交瞬间装 `SecureBuffer` 经 `az_job_set_password` 附加，结束 `clear()`，JobSpec/CLI 均无明文。密码强度指示（T2.5 P1）在第 3 步 `form` 之后、页尾提示之前插一条 4 段强度条 + 档位文案（口径见 05 §2）；放在 `form` 之后而非紧跟密码输入，是为了不改 `FormField` 的行结构——`Form` 内每行是一对「标题 + 输入」，塞入第三行需改表单原语，列为后续对齐项。**与设计稿差异（待后续任务）**：第 3 步的「加密文件名」「保存到本次会话」两复选未落 UI——`JobSpec`/CLI 目前没有 header-encryption 与会话密码缓存字段，避免给出无效开关。`Dialog` 同步开合在当前 aurora 无法复现黑屏/退出（AI-008 转待复现，需补后端、StrictMode、退出码、截图时刻四要素），UIA 语义树切页滞后（AI-009）；验收辅助环境变量 `AURORAZIP_GUI_WIZARD_OPEN=1`、`AURORAZIP_GUI_WIZARD_STEP=0..3`、`AURORAZIP_GUI_WIZARD_ADVANCED=1`（仅初始化入口，不改变正常启动）。验收：UIA 连点 Next 走完四步，Start 以 `docs/` 为输入产出 `wizard-demo.zip`（3 entries），状态栏 `add -> ok · submitted: 1`；联调同时修复 `common_base()` 对单目录输入把基准抬空导致 add 永不结束的引擎回归，`utest_api::test_execute_add_directory` 锁定。加密链路实机复验：UIA 以 `ValuePattern` 填入两组 `secret123` 后 Start 产出 6354 B 档案，CLI `-t -psecret123` 校验 3 条目全过，`-pwrong` 每条目报 `password does not match the entry`、退出码 1。
- **拖放**（FR-GUI-03 / FR-SHL-04）：拖出=选中条目 `begin_system_drag()`（MIME `Files`，drop 时引擎直写目标目录）；拖入=空态/目录树节点 `on_drop` 即开向导预填；aurora 跨进程拖放六后端均已接线（aurora:specification/06-app-platform.md §8.9）。当前实现（T5.7）：**拖入**由条目区落点承接——`EntryList`（行下空白）与 `EntryDragRow`（行上）都实现 `accepts_system_drag` / `query_system_drag_accept`（`text/uri-list` → `Copy`）/ `on_system_drop`，Drop 态 `files_async` 解码后分流：单一可读容器（扩展名命中 zip/7z/tar/gz/xz/zst/bz2/cab/iso/rpm/deb…）→ `open_archive`（`az_archive_list` 后台读条目、`shared_ptr<const>` 换表，状态栏 `N entries in <name>`），其余（多选或普通文件/目录）→ `open_compress_wizard(state, inputs)` 预填输入集合与 `同目录/<名字|archive>.zip` 输出；拖到按钮等不接受目标按框架语义拒绝，依附指针的 OS 光标反馈由宿主 `allowed` 驱动。**拖出**：`EntryDragRow` 按下记原点、位移越过 4dp 即 `begin_system_drag()`，`on_provide_drag` 回 `DragOffer{formats={text/uri-list},default_action=Copy}`；落放时在 `provide` 内同步把选中集合交给 `az_archive_extract`（目录项选整棵子树，见 `extract::Options::selection`）物化到 `%TEMP%/AuroraZip-drag`，再把本地路径编成 `file:///` URI 交给 OS，进程退出整目录删除。选中集：单击单选、Ctrl 单击增删、Shift 从锚点连选（锚点随单选/Ctrl 更新，换档案复位），选中行铺 `primary_container` 底色；拖某行时若它在选中集内则拖整组。行命中链：`EntryDragRow` 挂空 `clickable` 修饰，使行本身（而非行内 `Text`）成为命中目标，落点询问与指针事件才能落到行上。**已知限制**：物化在 `provide` 内同步完成，条目越大落放等待越久（UI 在此期间不重绘）；Windows 侧的 `CFSTR_FILEDESCRIPTORW/FILECONTENTS` 虚拟文件（真正「落放时直写」）aurora 桥尚未提供，仅 `text/uri-list`→`CF_HDROP`，登记为框架缺口（`docs/aurora-issues.md` AI-012）。验收环境变量 `AURORAZIP_GUI_ARCHIVE=<path>` 启动后 50 ms 自动打开档案（首帧后投递，避免建窗前用 `au::async`）。
- **右键**：条目/空白区 `Modifier::context_menu(vector<MenuItem>)`（框架自绘浮层，与原生菜单栏共享 MenuModel 数据源）。
- **工具对话框（T9.2，转换/合并）**：工具栏「工具」图标打开 560dp `Dialog`（`ToolsState` + `build_tools_dialog`），顶部 `SegmentedControl` 切换 Convert/Merge；字段为源（Merge 显示「第一个分卷」）、输出、目标格式（仅 Convert）、分卷大小、源密码；Browse 走 `file_dialog::open_file/save_file`，源选定后自动补输出名。Start 先做本地非空/同路径校验，再编译 `AzAction::Convert/Merge` 的 JobSpec 经同一 `submit()` 入队，密码只在该瞬间装 `SecureBuffer`；成功后清空密码并关层。对话框挂在 `OverlayHost`，语言切换由 `refresh_localized_dialogs()` 重建。UI_DESIGN 没有 convert/merge 专稿，视觉沿用设置/向导的 Surface 面板、48dp 工具栏与既有表单行距；验收辅助 `AURORAZIP_GUI_TOOLS_OPEN=1` 与 `AURORAZIP_GUI_TOOLS_MODE=0|1`（仅初始化入口）。实机截图确认标题、模式、五个字段、底部 Cancel/Start 完整显示且无穿透。
- **解压入口**：工具栏「解压▾」四项 = smart/here/named/flat 直接编译 JobSpec（FR-EXT-02）。工具栏主按钮（Extract）在提交前过一道风险扫描（FR-SEC-08，T2.5 P1）：`request_extract()` 按设置构造 `security::RiskyPolicy`，从当前条目表收集非目录名交给 `security::flagged()`，命中则弹「Executable content」确认层——460dp 定宽、高度随可见行（`210 + 24×行数`）的 `Dialog`，内容为标题 / 压缩包名 / 「N entries would run code if opened…」/ 命中清单（最多 6 行橙色条目名，其余折「and N more」）/ 底部 `Cancel`、`Exclude these entries`、`Continue`；`Exclude` 把命中名写进 `JobSpec::exclude_patterns` 再走同一 `submit()`，`Continue` 原样提交，`Cancel` 只关层不产生任务。命中清单用橙色文本行（与 `#s-errors` 告警行同口径），不用小尺寸图标：14 dp 的 `warning` 图标在该行渲染成实心圆角块，改用文字后视觉稳定。
- **密码弹窗**（FR-EXT-09）：`NeedsPassword` 事件→Dialog（区分内容加密/文件名加密两种文案，来自错误码表；会话内记忆经 `State<PasswordCache>`，仅内存）。当前实现：`PromptState` 持有单个 480×400 `Dialog`，条目名与引擎 message 分两行，密码框 `obscure` + 「Remember for this session (memory only)」+ I-4 说明 + `Cancel task`/`OK`；密码从 `State<string>` 取出后立即装 `SecureBuffer` 并清空 State，勾选记住只把 `shared_ptr<SecureBuffer>` 留在内存，同一任务下一次提示自动应答一次，关闭/进程结束即释放。应答走 `az_task_answer_ex(task,prompt,AZ_ANSWER_PASSWORD,payload,len,0)`，密码字节不经 `std::string` 事件或日志。`NeedsCodepage` 对话框、内容/文件名加密的文案细分列 P1。
- **覆盖对话框**（FR-EXT-03）：ask 策略的 `NeedsOverwrite` 应答，含「应用到全部」复选。当前实现：480×680 `Dialog`，标题 `File already exists`、条目名、固定 `1 name conflict`、目标路径只显示一次，`Current file`/`From archive` 双卡对比日期与 newer/older，`Keep the newer file`/`Replace the existing file`/`Keep the existing file (skip this entry)`/`Rename to keep both` 四选，`Apply to all remaining conflicts` 默认勾选；`Cancel task`/`Continue` 回应 `az_task_answer_ex(...,apply_to_all)`，覆盖事件携带 `target/entry_mtime/existing_mtime` 供比较。
- **异步弹层焦点**：aurora `0444f773` 起 `Dialog::show()` 在栈外也按控件布局父链匹配宿主已登记的权威 `FocusManager`，`post_to_main` 包住的开合已全部改回直接调用；应用侧不再手动 `push_scope/pop_scope`（AI-010 已关闭）。

## 5 任务中心（FR-GUI-05）

`TaskDock` 行：图标+名称+`ProgressIndicator`(确定/不确定-1)+速度/剩余 ETA(滑动平均)+暂停/取消按钮（取消即 `az_task_cancel`，UI 先置 `Cancelling`，引擎在下一个检查点确认后转 `Cancelled`）。当前实现（`src/gui/main.cpp` + `src/gui/task_model.{h,cpp}`）：

- Dock 固定两行、高 `40+44*shown`，无任务时首行显示 `No tasks / Tasks you start appear here.`；活动任务优先、终态按最近倒序补齐。
- 展开窗口 860×580、10 行（`#s-tasks` 卡片形态，`Cancel all` / `Clear done` / `X`）；超过 10 条只显示最近 10 条，滚动与「全部筛选」留待 P1。
- 采样由 `au::Scheduler::set_interval(200 ms)` 在主线程驱动（不另起线程投递 `MainQueue`，避免无值班窗口丢投递导致行冻结），每拍 `az_task_status` 查终态、`az_task_wait(1)` 取结果并 `az_task_free`；最多 10 个任务并发启动，其余 `Queued`。
- 进度分母取 payload 字节：`Add/Update` 在每块 `checkpoint()`，暂停/取消即时生效；输入读完后容器仍可能在压缩/收尾，此时行显示 `Finalizing | <bytes>` 而非假的 `100% | ETA 0:00`，终态再显示 `Done` / `Cancelled` / `Failed`。
- 取消闸门：`apply()` 在写循环后、`writer.finish()` 前后、`replace_file()` 前各查一次；取消落在内存压缩阶段时无法打断 `writer.add`，但收尾检查点会丢弃临时文件，绝不替换目标档案。
- 关窗闸门：有活动/排队任务时弹 `Stay` / `Cancel tasks & close`，后者发取消并在全部任务空闲后关窗。

`ProgressDialog` 目前不单独拆分，模态与非模态任务共用同一任务中心。错误汇总（FR-EXT-10，T5.8）已落地：`FailureAggregator`（`src/gui/task_model.{h,cpp}`）逐条追加 `Error/Warning`，不合并、不截断；终态时 `TaskEventSink::take_failures()` 一次性快照到 `TaskEntry`，`report.log` 持快照到面板关闭。任务行尾 `View N issues` 与系统通知点击都打开 640×480 的「解压报告 · <档案名>」面板（`UI_DESIGN #s-errors`）：红/黄 3dp 左色条 + 等宽路径 + 说明 + `code N`，`LazyList` 一行一条；顶部 chips 显示已拦截/告警/成功、错误率与「全部保留明细」，页脚「复制诊断信息 / 导出日志 / 完成」，导出经 `file_dialog::save_file` 写 UTF-8 文本。终态通知经 aurora `NotificationCenter`（`tag=aztask/<id>`）：成功 Low 4 s，失败/部分失败 Critical 10 s；后台服务不可用时静默降级为仅面板（aurora:specification/06-app-platform.md §8.7；FR-DEP 联动）。验收：`utest_gui_tasks::test_failure_aggregator_zero_loss` 1000 errors + 3 warnings + 46127 success 全量保留、顺序不变、导出 1005 行；实机 1000 条路径穿越档案解压后 chips 显示「已拦截 1000 / 告警 0 / 成功 0」，列表首行 `../escape_0000.txt`、尾行可滚动到达，点击「查看 1000 项问题」直接打开该面板。

验收（实机 UIA + 截图在 `build/`）：2 GiB 输入 Add 完成 `Done | 2.0 GiB`；运行中暂停 `Paused 0%`、恢复后继续；取消后 `Cancelled` 且目标档案未生成；关窗确认在 48% 时弹出 `Stay`/`Cancel tasks & close`；展开窗口有任务行截图 `gui-task-center-live2.png`、无任务行 `gui-task-center-empty2.png`、取消终态 `gui-task-center-cancel5b.png`。

## 6 设置中心（FR-GUI-07，独立窗口）

TabBar：常规 / 关联与右键（文件关联候选声明见分册 04 §4；右键菜单项排序开关）/ 解压 / 压缩 / 主题与语言 / 高级（线程、临时目录、完成后动作、遥测）。全部落 `Preferences`，`watch` 驱动即改即生效；需重启项（Shell 注册）显式提示。便携模式 `with_location("aurorazip", exe_dir)`。

当前实现（T5.9；T2.5 追加安全三行；T9.3 追加解压前扫描开关）：`src/gui/settings_model.{h,cpp}` 定义 `AppSettings` 与 25 个扁平点号键（`general.reopen_last` / `ui.theme` / `compress.level` / `extract.conflict` / `security.risk_warn|risk_extra|risk_allowed|scan_before_extract` / `shell.assoc_mask` / `advanced.complete` 等），`sanitize_settings` 钳制级别 0..9、线程 0..256、容器/布局/冲突/完成动作枚举，`settings_to_map` / `settings_from_map` 负责读写；`utest_gui_settings` 覆盖默认值、越界钳制与全字段往返。界面为 860×560 `Dialog`（`UI_DESIGN #s-settings`）：48 dp 标题栏「设置 · AuroraZip」+ X，胶囊 `NavItem` 六页签，行高 58、左标题 13 pt + 副标题 11 pt、右控件 232 dp、零分割线，页脚「更改自动保存 / 便携模式：配置存于程序目录」；六个页面用 `au::Show(computed(tab==i))` 叠放。持久化在启动期 `Preferences::instance("aurorazip")` 读取并先定界面区域，之后每次控件变更 `persist_settings()` 全量 `set` + `flush()`；`apply_theme_mode` 即时推进 `scheme`，OS 明暗回调只在「跟随系统」档生效。压缩默认（级别/容器/固实/线程）在 `open_compress_wizard` 灌入向导；解压工具栏按设置写 `AzOverwrite` / `AzExtractMode` / `post_action`；关窗闸门读 `general.confirm_close`。关联与右键、减弱动效、高密度列表本轮仅持久化并在行内注明「安装器或重启后生效」；写注册表与语言热切换分别留待安装器与 T5.10。验收：设置窗口六页签切换、开关即写 `Preferences`、再次打开回读一致，全量 ctest 62/62。T9.3 起「完成后动作」不再只是 JobSpec 字段：任务成功终态由 `maybe_prompt_post_action` 弹确认层（`build_post_confirm`），确认后 `run_post_action` 执行 shutdown（提权 + `ExitWindowsEx`）/sleep（`SetSuspendState`）/exit（关窗），失败落状态栏；动作来源仍是用户显式选择，自动执行必经二次确认。

## 7 无障碍与本地化

- NFR-ACC/FR-GUI-12：全键盘可达（Tab 链+快捷键 `CommandRegistry` 统一注册，`CommandPalette` 可选）；`a11y` 语义经控件 `accessibility` 属性声明名称/角色/状态（aurora 语义树 + UIA 桥）；对比度令牌在 theme roles 层钉 ≥ 4.5:1；200% 缩放走 MediaQuery + 弹性布局（`BreakpointBuilder` 窄档折叠侧栏）。
- 当前实现（T5.11 第一批，2026-12-10）：
  - 键盘链：动作按钮与图标钮都是框架 `au::Button`（`variant` 档位 + 前导/尾随图标槽），Button 自带 `AccessibilityRole::Button` 与 `activate()`——Enter/Space 由分发器直落 `activate()`，与指针点击走同一个 `on_click`；`EntryDragRow` 同为 ListItem，Enter/Space 按单选语义选中本行。实测首个 Tab 停点为工具栏 `Extract` 且焦点环可见（2dp `focus_ring`），同轮 Enter 激活「任务中心」图标钮并打开模态层，焦点进入 Dialog 作用域（Tab 不逃逸）。表头四列仍是自绘 `ClickSurface`（无底文字、悬停才叠色）：按列对齐与 `^`/`v` 方向标记需要任意内容，单一 label 表达不了；它进入 Tab 链、UIA 为 `button + invoke`，Enter/Space 切换排序列/方向。
  - UIA 语义：`NavItem` = ListItem + `selected`，`EntryList` = List，`EntryDragRow` = ListItem + 完整路径名 + `selected`。工具栏图标钮不走 `au::IconButton`（UIA 里是 pane、无 invoke，AI-023），改用 `au::Button` 的 `Text` 档 + 前导图标槽（空标签时图标独占整组、不再留文字间距）；框架 `Button::accessibility_label()` 只从 `label` 取名，空标签会掉名，故由 `IconOnlyButton` 覆盖该钩子供应读屏名，切语言后按当前区域即时换名。删除/任务中心/设置三枚在 UIA 树中为 `button ... actions:["invoke","set_focus"]`。
  - 模态层快捷键（框架 `Dialog` 内建）：Esc = 取消，经 `set_on_dismiss` 挂清理——向导清 `SecureBuffer` 密钥并回第一步、风险确认撤掉暂存 `JobSpec` 与清单、密码提示丢掉已敲入的口令；Enter = 默认动作（未挂时走焦点控件激活）。遮罩点击只吸收、不等于取消。
  - 对比度：色板映射抽到 `src/gui/theme_model.{h,cpp}`，`tests/utest_gui_theme.cpp` 对明/暗两档逐对断言：正文类与主按钮文字 ≥ 4.5:1（`on_surface`、`on_surface_variant`、`on_*_container`、`error`、`inverse_on_surface`、`on_primary`），焦点环/轮廓 ≥ 3:1；纳入 ctest（当前 63/63）。浅色主色为满足白字 4.5，取设计稿 blue-500 的同色相深一档 blue-600（`#2563EB`，白字 5.17:1）；`#3B82F6` 白字只有 3.68:1，不作为按钮底。
  - 窄视口（200% 缩放）：`Application::set_on_frame` 按窗口逻辑宽度推进断点，`au::Show` 折叠侧栏/详情：<760dp 收侧栏并隐藏 Test/Delete、搜索框 236→160dp，<1100dp 收详情；条目区始终优先吃剩余宽度。实测 620px 窗宽下侧栏与详情收起、工具栏四件（Extract/Add/搜索/任务中心/设置）完整可见，恢复宽窗后三栏与工具项自动回归。
  - 已知缺口：NVDA 实机走查与表头排序状态的读屏播报仍待补（排序可键盘操作，方向标记仅在视觉文本里）。
- 本地化（已落地）：词表在 `i18n/messages_en.json`（基准，`id_base 1024`）与 `i18n/messages_zh-Hans-CN.json`；构建期 `aurora_i18n_generate()` 调 `gen_i18n` 产出强类型构造头 `az::msg::ui::*` 与 AUM1 二进制（随 exe 落同目录），运行期 `src/gui/i18n.cpp` 读档、`MessageCatalog::load_binary()` 后按 `Locale` 解析；`Text`/`Button`/`TextInput` 等属性直接收 `LocalizedString`，自绘（`WizardStepRail`）、只收 `std::string` 的控件与瞬时状态文案在调用点 `tr_text()` 就地解析。区域判定：设置档（System/English/Chinese）→ `app_locale()` / `en` / `zh-Hans-CN`（`AURORAZIP_GUI_LOCALE` 可强制），启动期先定档再建窗。运行期热切换（T5.10，FR-GUI-09）：`apply_ui_locale` 更新 `g_ui_locale`、搜索框占位、空档状态行与 `Window::set_locale`，随后自增 `g_locale_revision` 触发表头/页脚/磁盘余量等 `computed` 重算；`SegmentedControl`/`Dropdown`/`TextInput` 等只收字符串的控件与已打开的设置/向导/密码/报告/任务中心 `Dialog`，在下一主线程 tick 用 `set_content(build_*)` 重建（不在事件派发栈内销毁控件）。中↔英双向实测即时换字、设置窗口保持打开；T9.5 已补繁中档（`messages_zh-Hant-TW.json` + `LocaleMode::Traditional` + TW/HK/MO/Hant 识别），ja/ko 译文仍为 P1。日期/数字的 `format_date/format_number` 尚未按 locale 化（当前 `format_modified` 固定 `YYYY-MM-DD HH:mm`）；工具栏图标按钮的读屏名已随 T5.11 改为动态词条，切档即时生效。
- 门禁：`check_no_cjk_literals` 扫 `src/**` 的字符串字面量（剥掉注释后），中文只允许出现在 `i18n/*.json` 与文档里（AGENTS.md 规则 11）。

## 8 其他

- 预览（FR-GUI-06，P1）：`ImageView`/`Text` 读条目解压到会话临时目录 `AuroraZip-preview-<stamp>/g<代际>/`，随切随删；不解压整档（reader 单条解压）。扩展名判定与文本裁剪在 `preview_model`（图片 ≤32 MiB、文本 ≤256 KiB；文本显示上限 8 KB/80 行、非法 UTF-8 替换、NUL 与 C0 控制符丢弃）。异步任务按「档案 + 源条目下标」去重，主线程用代际丢弃迟到结果；目录、未知类型、超限与解压/解码失败一律回落占位。退出 `app.run()` 后整树删除临时目录。当前缺口：错误态不区分超限/解码失败/加密，文本不可滚动复制，无缩略图缓存。
- 空态/错误态（FR-GUI-14）：无档案时显示「拖入文件压缩 / 拖入档案浏览」；打开失败按 `az::AzErrorCode` 分类为密码缺失/错误、结构损坏、不支持格式、缺分卷与通用失败，条目区中央给标题 + 修复建议（`warning` 图标），状态栏只留一句本地化失败提示，原始引擎文本不再透出。筛选无结果仍走 `empty_filter`。
- 属性面板（FR-GUI-13）：容器级事实与条目列表同批经 `azgui::list_archive` 取回（`az_archive_meta_read`），空选中时详情显示 Format（`ZIP/7z/TAR…`，未知回落 `--`）、Entries（索引条目数）、元数据 Size（未压缩合计，引擎未扫描时退文件大小）、Packed（存储字节）、Modified/Type/Encrypted 与有值时出现的 Comment 块；条目选中仍显示单条属性。`meta_version` 随打开自增驱动 `computed` 重算，失败时清空回退 `--`。
- 崩溃恢复（FR-GUI-11）：提交任务前把 JobSpec 以 `AZJ1\t<title>` + JSON 形式原子落盘到 `%LOCALAPPDATA%\AuroraZip\journal`（`journal.{h,cpp}`），终态、取消或正常关窗删除；启动首帧扫描残留记录并重新入队，状态栏与低优先级系统通知报「恢复了 N 个未完成任务」，任务中心按普通排队任务重跑（无字节断点续传，加密任务重新提问）。强杀演练：800 MiB 单条目解压中 120 ms 强杀，残留 564B 记录与 58 MiB 半成品；重启后任务恢复为 Working，冲突对话框选择替换后完成 `Done | 800.0 MiB`，journal 清空。
- 属性面板（FR-GUI-13）：`-i/--info` 同源数据（ArchiveMeta）。
