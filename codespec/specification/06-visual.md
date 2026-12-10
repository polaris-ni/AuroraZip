# 分册 06 · 视觉规范（简洁现代化）

> 上位：[../DESIGN.md](../DESIGN.md)、[03-gui.md](03-gui.md)。落点：aurora `Theme` 五组令牌（`ColorRoles` / `TypeScale` / `SpacingScale` / `ShapeScale` / `MotionScale`）+ `ControlMetrics`，全部有真实成员对应，禁止在控件代码里写死色值/尺寸。
> 需求承接：FR-GUI-08（主题）、FR-GUI-12 / NFR-ACC（无障碍）、NFR-L10N。

---

## 1 设计基调

一句话：**中性底色 + 单一强调色 + 4dp 网格 + 轻描边代替重投影**。对标 Windows 11 Fluent 的克制感，去掉 Material 的高饱和容器色与大圆角堆砌。

五条纪律：

1. **一屏一主角**：强调色只用于当前主操作与选中态，同屏强调色元素 ≤ 2 处。
2. **层级靠明度不靠投影**：面板/浮层用 `surface_container_*` 阶梯区分，阴影仅在对话框/菜单两级出现且透明度 ≤ 12%。
3. **4dp 网格**：一切间距、尺寸取 4 的倍数（4/8/12/16/24），行高允许 28 这类 4 的倍数特例。
4. **文字最多三级**：同一区域只允许 主文本(on_surface) / 次要文本(on_surface_variant) / 标签(label) 三种字色档位，杜绝灰阶乱用。
5. **状态可预期**：hover/pressed/focus 一律走令牌叠色，所有可交互控件四态齐全。

风格轴：默认 `ThemeStyle::Windows`（Win11 语言：小圆角、 Segoe 字族、克制叠色）；macOS/Linux 构建随本机风格档（aurora 运行期已按平台解算，AGENTS 无额外工作）。品牌差异只落在**配色与图标语义**，不发明第二套布局语言。

## 2 色板（ColorRoles 逐成员）

浅色档：

| 令牌 | 色值 | 用途 |
| --- | --- | --- |
| `primary` | `#4F46E5` | 主按钮、选中导航、进度条已填段 |
| `on_primary` | `#FFFFFF` | 主按钮文字 |
| `primary_container` | `#E0E7FF` | 选中行底、启用态徽标底 |
| `on_primary_container` | `#312E81` | 上述之上的文字 |
| `secondary` | `#64748B` | 次级按钮描边/图标 |
| `on_secondary` | `#FFFFFF` | 次级实心按钮文字 |
| `secondary_container` | `#E2E8F0` | 中性徽标、分组标签底 |
| `on_secondary_container` | `#334155` | 上述文字 |
| `tertiary` | `#0891B2` | 链接、信息型图标、「智能」类点缀 |
| `on_tertiary` | `#FFFFFF` | — |
| `tertiary_container` | `#CFFAFE` | 提示条底色 |
| `on_tertiary_container` | `#164E63` | 提示条文字 |
| `error` | `#DC2626` | 删除按钮、校验失败、危险条目 |
| `on_error` | `#FFFFFF` | — |
| `error_container` | `#FEE2E2` | 错误汇总面板行底 |
| `on_error_container` | `#7F1D1D` | 错误文字 |
| `surface` | `#FFFFFF` | 主画布（条目列表、向导内容区） |
| `surface_dim` | `#F1F3F6` | 窗口底板（画布之下） |
| `surface_bright` | `#FFFFFF` | — |
| `surface_container_lowest` | `#FFFFFF` | 弹出菜单、对话框（最高浮层） |
| `surface_container_low` | `#F8F9FC` | 状态栏、任务行 |
| `surface_container` | `#F3F4F8` | 侧栏、详情面板 |
| `surface_container_high` | `#ECEEF4` | 工具栏、分组头 |
| `surface_container_highest` | `#E6E8F0` | 表头、选中分组 |
| `on_surface` | `#17181C` | 主文本 |
| `on_surface_variant` | `#5B5F6B` | 次要文本、占位符、图标默认色 |
| `surface_variant` | `#E8E9EF` | 输入框底、勾选框描边底 |
| `outline` | `#7A7F8C` | 输入框激活描边、焦点兜底 |
| `outline_variant` | `#D6D8E0` | 分隔线、表格细线、默认描边 |
| `inverse_surface` | `#2B2D36` | 亮色档下的反色浮层（tooltip） |
| `inverse_on_surface` | `#F2F3F7` | tooltip 文字 |
| `inverse_primary` | `#C7D2FE` | 反色档内的强调 |
| `scrim` | `#000000` α 32% | 模态遮罩 |
| `shadow` | `#000000` α 10%（模糊 16、Y 4） | 对话框/菜单投影唯一档 |
| `surface_tint` | 取 `primary` | 状态层叠色基准 |
| `focus_ring` | `#2563EB` | 焦点环（2dp，见 §8） |
| `hover` | `#000000` α 4% | 列表行/按钮悬停叠色 |
| `pressed` | `#000000` α 8% | 按压叠色 |
| `scrollbar_thumb` | `#C6C8D0`（悬停加深至 `#9A9EAA`） | 滚动条滑块 |
| `scrollbar_track` | 透明（Overlay 档不占位） | 滚动条轨道 |

> 浅色主色实现取 `#2563EB`（blue-600，与焦点环同值）：UI_DESIGN.html 的 `#3B82F6` 配白字仅 3.68:1，低于 §12 的 4.5:1；blue-600 白字 5.17:1，色相不变。设计稿更新后同步回填本表。

深色档（同结构，仅列差异值；容器阶梯反向：越高越亮）：

| 令牌 | 色值 | 令牌 | 色值 |
| --- | --- | --- | --- |
| `primary` | `#818CF8` | `on_primary` | `#17193A` |
| `primary_container` | `#312E81` | `on_primary_container` | `#C7D2FE` |
| `secondary` | `#94A3B8` | `secondary_container` | `#334155` |
| `on_secondary_container` | `#E2E8F0` | `tertiary` | `#38BDF8` |
| `tertiary_container` | `#164E63` | `on_tertiary_container` | `#CFFAFE` |
| `error` | `#F87171` | `error_container` | `#451A1A` |
| `on_error_container` | `#FECACA` | `surface` | `#17181C` |
| `surface_dim` | `#101114` | `surface_container_lowest` | `#26282F` |
| `surface_container_low` | `#1C1E24` | `surface_container` | `#202229` |
| `surface_container_high` | `#262933` | `surface_container_highest` | `#2C3040` |
| `on_surface` | `#ECEDEF` | `on_surface_variant` | `#A6AAB8` |
| `surface_variant` | `#2A2D36` | `outline` | `#8A8F9D` |
| `outline_variant` | `#3A3D47` | `inverse_surface` | `#ECEDEF` |
| `inverse_on_surface` | `#1B1C22` | `inverse_primary` | `#4F46E5` |
| `focus_ring` | `#93C5FD` | `hover` | `#FFFFFF` α 6% |
| `pressed` | `#FFFFFF` α 10% | `scrollbar_thumb` | `#4A4E5A` |

深色档 `on_primary` 用深墨蓝而非白，保证 `#818CF8` 底上小字号对比 ≥ 4.5:1。

## 3 扩展语义色（AzPalette，ThemeExtension）

`ColorRoles` 没有 success/warning 位，品牌扩展令牌走框架的 `ThemeExtension<T>` 机制（不参与 JSON 序列化，读取 `theme.extension<AzPalette>()`）：

| 令牌 | 浅 | 深 | 用途 |
| --- | --- | --- | --- |
| `success` | `#16A34A` | `#4ADE80` | 校验通过、解压成功通知 |
| `on_success` | `#FFFFFF` | `#052E16` | — |
| `warning` | `#D97706` | `#FBBF24` | ZipCrypto 弱加密、可执行条目告警 |
| `danger_outline` | `#DC2626` | `#F87171` | 路径穿越违例行的左侧 3dp 色条 |

规则：语义色**永不作大面积底色**，仅用于图标、徽标、色条与文字；大面积反馈一律用对应 `*_container`。

## 4 字阶（TypeScale 档位 → 界面元素）

族名：Windows `Segoe UI Variable Text`（标题/数字用 `Segoe UI Variable Display`），macOS `SF Pro`，Linux 随系统；框架按风格档解算，本节只钉档位。

| 档位（pt/字重） | 用在 |
| --- | --- |
| `title_large` 22/400 | 空态大标题、关于页 |
| `title_medium` 16/500 | 窗口标题栏、对话框标题、向导步骤名 |
| `title_small` 14/500 | 面板小节标题（设置分组、详情面板字段组） |
| `body_large` 16/400 | 向导正文、错误汇总面板说明 |
| `body_medium` 14/400 | **默认档**：条目列表、表单、菜单、树节点 |
| `body_small` 12/400 | 状态栏、副文本（大小/压缩率）、tooltip 正文 |
| `label_large` 14/500 | 按钮文字、页签、工具栏文字钮 |
| `label_medium` 12/500 | 徽标、表头、任务行元信息 |
| `label_small` 11/500 | 角标计数（任务中心 Badge）、单位后缀 |
| `display_*` / `headline_*` | **不使用**——工具类应用出现 24pt 以上即破坏「简洁」基调 |

数字列（大小/速度）启用 `Font` 的等宽数字特性（tabular），保证列表纵向对齐。

## 5 间距与尺寸（SpacingScale / ControlMetrics）

| 场景 | 令牌/数值 |
| --- | --- |
| 面板内边距 | `large` 12（侧栏/详情），对话框 `extra_large` 16 |
| 控件间水平间距 | `medium` 8；按钮组内 `extra_small` 4 |
| 分组纵向间距 | `huge` 24；组标题与内容 `small` 6 |
| 控件基准高 | `control_height` 30（按钮/输入框/下拉） |
| 紧凑档 | `control_height_small` 24（工具栏内联控件、徽标） |
| 菜单/列表行高 | `menu_item_height` 26；**条目列表行 28**（GUI 分册 item_extent） |
| 命中下限 | `min_touch_target` 40（图标按钮 24 字形 + 8 内边距自然达标） |
| 工具栏高 | 44（含 8 上下留白）；状态栏 28；标题栏(CSD) 36 |
| 对话框宽 | 常规 480 / 向导 720 / 错误汇总 640；高随内容，最大 80% 窗口高 |
| 侧栏宽 | 220（可折叠 48 图标条），Splitter 下限 160 |

## 6 圆角与描边（ShapeScale）

| 元素 | 档 | 值 |
| --- | --- | --- |
| 按钮/输入框/下拉/徽标方档 | `extra_small` | 4 |
| 卡片、任务行、对话框内分组 | `medium` | 8 |
| 对话框、弹出菜单、tooltip | `large` | 12 |
| 徽标圆点、开关 | 全圆（高度/2） | — |
| 窗口本体 | 随系统圆角（Win11 8），不自绘 | — |

描边：输入框默认 `outline_variant` 1dp、聚焦 `outline`；分隔线统一 `outline_variant` 1dp；**禁止 2dp 以上装饰性描边**。

## 7 层级与投影

| 层 | 底 | 投影 |
| --- | --- | --- |
| 窗口底板 | `surface_dim` | 无 |
| 侧栏/详情/工具栏 | `surface_container*` 阶梯（§2） | 无，靠色阶差 |
| 主画布/列表 | `surface` | 无 |
| 下拉、菜单 | `surface_container_lowest` | 一档阴影（§2 `shadow`）+ 1dp `outline_variant` |
| 对话框、抽屉 | `surface_container_lowest` | 一档阴影，遮罩 `scrim` |
| Toast | `inverse_surface` | 一档阴影 |

## 8 交互状态

- hover / pressed：§2 叠色令牌，`surface_tint` 混合，过渡 `motion.small` 100ms。
- **focus_ring 2dp、inset 2dp、`motion.extra_small` 淡入**；键盘到达任何控件必须可见（NFR-ACC），焦点顺序 = 视觉顺序：工具栏 → 侧栏 → 列表 → 详情 → 任务条 → 状态栏。
- 选中态：列表行 `primary_container` 底 + 左侧 3dp `primary` 色条；树节点仅色条不加底（减噪）。
- 禁用态：文字与图标降至 `on_surface` α 38%，描边 `outline_variant`，不再加灰底。
- 拖放目标：2dp `primary` 虚线描边 + `tertiary_container` α 40% 浮底。

## 9 动效（MotionScale）

| 场景 | 档 |
| --- | --- |
| 状态层（hover/focus 色变） | `extra_small` 50ms / `small` 100ms |
| 列表滚动滑行、页签指示条移动 | `medium` 150ms |
| 详情面板展开/折叠、向导步骤切换 | `large` 250ms |
| 对话框/菜单进出（缩放 0.98→1 + 淡入） | `extra_large` 400ms 上限，实际 250 优先 |

缓动统一「标准减速」；**系统减弱动效开关联动 `motion.none`**（框架 reduce-motion 短路，动画一步落端点）。任务进度条数字刷新不用动画（防抖闪烁），仅条形填充走 `medium`。

## 10 关键组件细则

- **按钮三级**：主操作实心 `primary`（每屏至多一个）；次操作 1dp `outline_variant` 描边透明底；危险操作文字档 `error`、确认对话框内才允许实心 error。图标钮 24 字形/40 命中。
- **条目列表**：行高 32（`UI_DESIGN.html` v2），斑马纹禁用（悬停 `hover` 叠色、选中铺 `primary_container` 且行底左右内缩 8dp、圆角 8），列对齐：名称左、大小/压缩后右（等宽数字），加密条目行尾 12dp `warning` 锁形图标；表头 32 高、`on_surface_variant`、12pt 中等字重、排序箭头 12dp。
- **任务中心行**：图标 16 + 名称 body_medium + 进度条 4dp 高（圆角 2）+ `label_medium` 速度/ETA；完成态图标换 `success` 勾，失败 `error`。
- **徽标（类型/状态 chip）**：高 20、`label_medium`、全圆角、底色取对应 `*_container`，同屏徽标色种 ≤ 3。
- **输入框**：高 30、底 `surface_variant`、聚焦描边 `outline` 且**不放大**；密码框眼睛图标右侧 24 档。
- **对话框**：标题 title_medium + 16 下间距 + 内容 + 右下按钮组（次左主右，间距 8）；错误文案必须含处理建议（NFR-ACC）。
- **Toast/通知**：`inverse_surface` 底、最多两行、4s 停留、可堆叠 3 条。
- **空态**：48dp `on_surface_variant` 单色线性图标（不插图）+ title_large 一句 + body_large 建议 + 主按钮。
- **文件关联/设置开关**：`Switch` 轨 40×24 全圆，开 = `primary`。

## 11 图标规范

注册表语义名（IconRegistry，ASCII snake_case，随 `FontEngine::register_font*` 注入 Segoe Fluent Icons 子集；macOS/Linux 换 SF Symbols / Adwaita 同名映射）：

| 语义名 | 含义 | 建议 Segoe Fluent 字形 |
| --- | --- | --- |
| `archive_add` | 压缩/新建 | 组合：文档+E710 加号 |
| `archive_extract` | 解压 | 文档+向外箭头 |
| `archive_folder` | 档案入口 | E8B7 Folder |
| `file` | 普通条目 | 单页文档 |
| `folder` | 目录条目 | E8D7 开口文件夹 |
| `search` | 增量搜索 | E721 |
| `settings` | 设置 | E713 |
| `task_center` | 任务 | E9D2 队列 |
| `check` | 成功/校验通过 | E73E |
| `warning` | 告警 | E7BA |
| `error` | 失败 | E783 |
| `info` | 属性/说明 | E946 |
| `lock` | 加密档案 | E72E |
| `volume_split` | 分卷 | 切片文档 |
| `theme_toggle` | 明暗切换 | E793 |
| `close` | 关窗/取消 | E711 |
| `chevron_down` / `chevron_right` | 折叠指示 | E70D / E76C |

尺寸档：导航/工具栏 20，列表行内 16，空态 48；线宽 1dp；默认色 `on_surface_variant`、激活 `primary`、语义状态用 §3 色。字形与按钮盒解耦（框架不变量，盒大不放大字形）。具体码位以接入时构建的字体子集实测校准，映射清单计划落在 assets/icons/registry.md（尚未落地）。

当前实现（2026-12-09，`src/gui/icons.{h,cpp}`）：图标走**应用注册的 SVG 资产**而不是字体字形——`register_app_icons()` 在 `main()` 建窗前把 23 个语义名（`app / archive / archive_add / archive_extract / archive_test / search / trash / task_center / settings / chevron_right / chevron_down / chevron_up / folder / folder_open / file / lock / image / check / warning / error / info / recent / play`）注册进 `au::icon::IconRegistry`。因内置光栅器只认基本图元、不继承 `<g>` 样式、着色靠 tint 相乘（`docs/aurora-issues.md` AI-013），资产一律用 `rect/circle/line/polyline/polygon` 拼、逐元素注入 `stroke`、源色纯白。字体子集方案（Segoe Fluent）作为后续替换路径保留。

## 12 无障碍红线（与 NFR-ACC 对齐）

- 全部前景/背景组合对比 ≥ 4.5:1（`on_surface_variant` 于 `surface_container` = 5.1:1，为最浅合法档；再浅禁止）；大字号（≥18pt）允许 3:1。
- 高对比模式：`Theme::from_style(..., AccessibilitySettings)` 解算，描边升 2dp、focus_ring 升 3dp、去投影。
- 任何不只靠颜色的状态区分：锁形/箭头/徽标必须同时有文字或 UIA 名称（FR-GUI-12）。
- 200% 缩放下：侧栏自动收为 48 图标条（BreakpointBuilder），对话框宽度不超视口 90%。

## 13 落地接线

1. 色板与令牌写成 aurora 风格：`Theme::from_style(ThemeStyle::Windows, <ColorScheme 钉值>, <Accessibility>)` 产出基线，再按本册逐成员覆写（`theme_presets.cpp` 的标定表是缺省，本册是产品钉值）；`AzPalette` 以 `ThemeExtension<AzPalette>` 注册。
2. 明档/暗档两份标定 + 「跟随系统」经 `os_color_scheme_state()` 热切（03 §1 已有链路）。
3. 验收基线：golden 快照按本册色值出图（HeadlessSurface 像素判据），色板回归用例遍历 §2 表逐成员断言；图标语义名表进 `check_no_cjk_literals` 豁免外的 ASCII 白名单检查。
4. i18n：本册所有文案示例仅为说明，上屏文字一律走 `i18n/*.json` 词表（`az::msg::ui::*`，AGENTS.md 规则 11）。落地现状：本册表格里的英文即词表基准值（`messages_en.json`），中文见 `messages_zh-Hans-CN.json`；视觉验收若要看中文，置 `AURORAZIP_GUI_LOCALE=zh-Hans-CN` 后截图（两档共用同一套尺寸/颜色令牌，文案长度差异不影响栅格）。
