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
辅助窗口/浮层: CompressWizard(Dialog 多页 Stepper) · PasswordDialog ·
OverwriteDialog · SettingsWindow(独立窗口, TabBar) · ErrorReportPanel · ToastHost
```

主界面按 `codespec/UI_DESIGN.html` v2 的零分隔固定三栏落地：侧栏 224dp、详情 288dp、条目区吃剩余宽度，不设 `Splitter`（2026-12-08 用户决策）；窗口基准 1180×760 逻辑 dp，色板取设计稿明暗两列令牌。

## 3 状态层设计

应用级 store 均为 `au::State`，视图用 `computed` 派生，**没有命令式刷新**：

| State | 内容 | 关键需求 |
| --- | --- | --- |
| `archive_repo` : `Resource<ArchiveView>` | 当前档案加载三态（Loading/Ready/Failed→空态/骨架/错误引导文案） | FR-GUI-14 |
| `entries` : `ReadOnlyState<vector<EntryInfo>>` + `filter/computed`(排序/搜索/路径过滤派生) | 条目源数据 | FR-GUI-01/02 |
| `selection` : `State<SelectionSet>` | 单选/ctrl/shift/框选 | — |
| `tasks` : `State<std::vector<TaskInfo>>` | 任务中心（引擎事件回投后更新） | FR-GUI-05 |
| `prefs` : `Preferences::watch<T>(key)` 族 | 即改即生效 | FR-GUI-07 |

### AZ-GUI-02 · 大档案虚拟列表（P0 性能项）

条目视图**必须**用 `LazyList`（`item_extent=32`，对齐 `UI_DESIGN.html` v2 的 32dp 行高；`cache_extent≈2 屏`）或 `GridView`；`ListView/DataTable/TreeView` 是全量实例化，仅用于侧栏树与小面板（千级以内）——aurora 明确契约：数据变更 `invalidate_items()`、总数变化 `set_count()`、搜索后重挂 `ItemBuilder`（aurora:specification/04-widget.md）。10 万条目验收（FR-GUI-02）路径：`entries` 源 vector 一次装填并由 `shared_ptr<const>` 共享 → LazyList 只物化可见行 → 增量搜索用后台 `au::async` 算命中集（`build_entry_order` 只产出 `uint32_t` permutation，不复制条目），回主线程后换 `ItemBuilder` 索引表并丢弃过期世代结果，≤ 1 s。列头排序只改 permutation；同键按源序稳定。外部异步结果换表后的重排依赖场景根显式 `invalidate_subtree_caches()` + `mark_needs_layout()`（aurora-issue AI-007，框架入口待补）。当前实现见 `src/gui/entry_index.{h,cpp}` 与 `src/gui/main.cpp`；10 万条目模型验收为 `utest_gui_entries`（过滤 8.7 ms、按大小排序 4.7 ms、按名称排序 143.6 ms），界面侧可用 `AURORAZIP_GUI_STRESS=100000` 复现真实 LazyList 滚动/搜索。

## 4 交互流

- **压缩向导**（FR-GUI-04）：Stepper 分区（目标/格式→级别预设→密码→分卷→高级折叠）；每步表单用 `Form/FormField` + `validate`；「高级」面板逐项映射 JobSpec 字段，页尾实时渲染等价 CLI 命令（CLI 分册 §8 复用反序列化器）；`Resource` 驱动的体积估算(P1)显示于底栏。
- **拖放**（FR-GUI-03 / FR-SHL-04）：拖出=选中条目 `begin_system_drag()`（MIME `Files`，drop 时引擎直写目标目录）；拖入=空态/目录树节点 `on_drop` 即开向导预填；aurora 跨进程拖放六后端均已接线（aurora:specification/06-app-platform.md §8.9）。
- **右键**：条目/空白区 `Modifier::context_menu(vector<MenuItem>)`（框架自绘浮层，与原生菜单栏共享 MenuModel 数据源）。
- **解压入口**：工具栏「解压▾」四项 = smart/here/named/flat 直接编译 JobSpec（FR-EXT-02）。
- **密码弹窗**（FR-EXT-09）：`NeedsPassword` 事件→Dialog（区分内容加密/文件名加密两种文案，来自错误码表；会话内记忆经 `State<PasswordCache>`，仅内存）。
- **覆盖对话框**（FR-EXT-03）：ask 策略的 `NeedsOverwrite` 应答，含「应用到全部」复选。

## 5 任务中心（FR-GUI-05）

`TaskDock` 行：图标+名称+`ProgressIndicator`(确定/不确定-1)+速度/剩余 ETA(滑动平均)+暂停/取消按钮（取消即 `az_task_cancel`，UI 100 ms 内置 `Cancelling` 态避免等待感）。`ProgressDialog` 用于模态小任务；批量 1000 文件错误零丢失（FR-EXT-10）：错误事件先入引擎侧聚合器（按码分组计数+明细 ring buffer 上限可导出），UI 只订阅聚合快照，避免万级事件打爆主循环。完成后系统通知经 aurora 的 NotificationCenter 接口（aurora:specification/06-app-platform.md §8.7；FR-DEP 联动）。

## 6 设置中心（FR-GUI-07，独立窗口）

TabBar：常规 / 关联与右键（文件关联候选声明见分册 04 §4；右键菜单项排序开关）/ 解压 / 压缩 / 主题与语言 / 高级（线程、临时目录、完成后动作、遥测）。全部落 `Preferences`，`watch` 驱动即改即生效；需重启项（Shell 注册）显式提示。便携模式 `with_location("aurorazip", exe_dir)`。

## 7 无障碍与本地化

- NFR-ACC/FR-GUI-12：全键盘可达（Tab 链+快捷键 `CommandRegistry` 统一注册，`CommandPalette` 可选）；`a11y` 语义经控件 `accessibility` 属性声明名称/角色/状态（aurora 语义树 + UIA 桥）；对比度令牌在 theme roles 层钉 ≥ 4.5:1；200% 缩放走 MediaQuery + 弹性布局（`BreakpointBuilder` 窄档折叠侧栏）。
- 本地化：文案全部 `MessageId` + `MessageCatalog`（构建期 gen_i18n 编 AUM1 词表，zh-CN/en 随版，zh-TW/ja/ko P1）；语言切换 `LocaleProvider` 重注入即生效（FR-GUI-09）；日期/数字 `format_date/format_number` 按 locale。

## 8 其他

- 预览（FR-GUI-06，P1）：`ImageView`/`Text` 读条目解压到临时目录 `preview/`，随切随删；不解压整档（reader 单流读取）。
- 崩溃恢复（FR-GUI-11）：启动读 journal 对账，Toast + 任务中心恢复队列（不含密码，重启需重输）。
- 属性面板（FR-GUI-13）：`-i/--info` 同源数据（ArchiveMeta）。
