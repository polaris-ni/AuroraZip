# Aurora 框架 BUG / 缺口登记表

> 依据 AGENTS.md 硬规则 15：编写 AuroraZip 过程中发现 aurora 框架的缺陷或能力缺口时，在此逐条登记，**不得擅自修改 aurora 源码修复**。
> 代码中引用格式：`// aurora-issue: AI-<编号>`。
> 每条必填：发现日期、现象与复现要点、影响模块、临时绕行方案、状态（待定 / 已绕行 / 框架已修复）。

| 编号 | 发现日期 | 现象与复现要点 | 影响模块 | 临时绕行方案 | 状态 |
|:---|:---|:---|:---|:---|:---|
| AI-001 | 2026-12-07 | `tools/check/run_clang_tidy.py --jobs N`（N≥4）在同一输入上结果不稳定：实测同一 TU 清单连跑三次得到 3 / 3 / 12 条告警，且告警只来自最先完成的那个小 TU；`--jobs 1` 连跑稳定复现 12 条。并行跑法的墙上时间也异常（5 个 TU 含 `extract.cpp` 仅 3.3 s，单跑串行为 30 s），与「部分 clang-tidy 进程未产出任何诊断即结束」一致。runner 只在输出以 `__TIMEOUT__`/`__ERROR__` 开头或命中 `error:` 前端诊断时才记账，进程被 OOM 杀死或异常退出且 stderr 不含这两种形态时会**静默计入 0 findings**，从而造出假绿。本机同时段 `git fetch` 也报 `Out of memory, malloc failed`，指向内存压力而非脚本逻辑（但缺「结果缺失检测」是脚本侧的真实缺口） | 增量 lint 门禁（全部 `src/core/**` 改动） | 本地一律 `--jobs 1`（必要时 2）取权威结果；判定「0 findings」前先看该次 `elapsed` 是否与单跑量级相符，异常偏小时重跑。CI 侧建议框架给 runner 增加「每个 TU 必有一行完成记录且 stdout/stderr 非空」的完整性校验 | 待定 |
| AI-002 | 2026-12-08 | 高 DPI 下 `WindowOptions.size` 被按物理像素创建，但界面布局单位是逻辑 dp，框架未提供逻辑尺寸入口：本机 150% 缩放下请求 1180×760，实际客户区 1180×760 物理、仅约 787×507 逻辑；`au::app::primary_display().scale_factor` 返回 1.0，而窗口创建后 `GetDpiForWindow` 为 144，说明创建前取不到真实 DPI 比例。复现：`create_main_window(Win32Options{opts})` + `opts.size={1180,760}`，再查 `GetWindowRect` 与 `GetDpiForWindow` | GUI 主窗口尺寸、首帧布局、1180×760 基准设计 | 已移除业务侧 `GetDpiForWindow` 重算与 `set_size`：窗口按逻辑尺寸创建，由后端换算 | 框架已修复（aurora `d54ef4f1`）。2026-12-08 复验：150% 缩放下客户区 1770×1140 物理，逻辑 1180×760 |
| AI-003 | 2026-12-08 | `Row` 中固定宽度子项与带 `Modifier{}.expand()` 的兄弟共存时，固定宽度子项被压缩到 0：`Row{sidebar(width=220), entry(expand), details(width=320)}` 实测 sidebar 220 生效，details 完全不出现，entry 吃掉全部剩余宽度。同一组合放进 `Splitter` 时第二个 pane 也不可见。复现入口：`src/gui/main.cpp` 的 `build_root` / `build_details_pane` | GUI 详情面板、后续 Splitter 可伸缩分栏、任务中心布局 | 已移除业务侧固定高度/纯 Row 观察态，恢复按设计宽度布局 | 框架已修复（aurora `2b396c18`）。2026-12-08 复验：详情面板 288dp 完整可见，条目区占中间剩余宽度 |
| AI-004 | 2026-12-08 | 根 `Column` 设置 `MainAxisSize::Max`，内容区子项设 `Modifier{}.expand()` 后，仍不撑满窗口纵向：1785×1053 的窗口里内容只排到约 520px，TaskDock/StatusBar 落在视口中部以下空白区。只有给内容区写死 `height(viewport - 120)` 才把底部栏推到底。复现入口：`build_root` 中根 Column + `body` 的 `expand()` | GUI 根布局、窗口 resize、底部任务中心/状态栏 | 已删除写死的 body 高度，改由 `expand()` 填充剩余高度 | 框架已修复（aurora `2b396c18`）。2026-12-08 复验：任务条与状态栏贴窗口底部 |
| AI-005 | 2026-12-08 | `DataTable` 不按父约束收口，也不裁剪：放在 `Splitter` 第一栏（分配约 640dp）时实际绘制到约 990dp，覆盖到详情面板区域，把第二栏内容盖住。相同列宽在独立容器中也出现横向溢出。复现入口：T5.2 WIP 提交 `2c8dde8` 的 `build_entry_view` 早期版本 | GUI 条目表、详情面板遮挡、窗口 resize | 已改用 `LazyList` + 固定列宽行（T5.3 虚拟列表方向），当前界面不再依赖 DataTable 避让 | 框架已修复（aurora `1402e624`）：列宽按父宽收口、绘制裁剪；上游新增回归用例。本应用当前路径未使用 DataTable，未做现场复测 |

