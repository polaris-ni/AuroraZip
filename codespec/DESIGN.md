# AuroraZip 软件设计说明书

> **项目**：AuroraZip 文件压缩与解压缩软件
> **文档编号**：ZA-SDD-2026-001
> **版本**：V1.0（设计草案，待评审）
> **编制日期**：2026-12-06
> **输入基线**：《AuroraZip 压缩解压软件需求规格说明书》V1.3（ZA-SRS-2026-001，下称 SRS）
> **框架依据**：aurora 跨平台 C++20 UI 库设计文档（`D:\Projects\CLionProjects\aurora\codespec`，下称 aurora codespec）
> **密级**：内部公开 · 请勿外传

---

## 1 文档定位

本套文档将 SRS 的 80 余条功能需求（FR-*）与 8 类非功能需求（NFR-*）落实为可实施的软件设计：分层与模块划分、接口契约、数据结构、线程与进程模型、关键技术选型及其与 aurora 框架的对接方式。设计条目编号 `AZ-<模块>-<序号>`，供 `TRACEABILITY.md` 与需求条目建立追踪关系。

aurora 框架自身的设计与实现不在本文范围，本文只引用其公开契约（引用格式：`aurora:SPECIFICATIONS.md §N`、`aurora:specification/0X-*.md §N`）。框架与产品解耦（SRS 表 10-1 风险项），aurora 版本在 M0 集成 PoC 后锁定。

## 2 设计目标与驱动约束

| 约束来源 | 对设计的直接要求 |
| --- | --- |
| SRS §3.3 | 引擎与表现层严格分离：`zipcore` 纯逻辑库，零 UI 依赖；GUI / CLI / Shell 三形态经统一适配层调用同一引擎 |
| FR-CLI-08 | 三形态行为一致性必须有结构性保障，而非仅靠测试 → 设计采用「统一任务参数模型 JobSpec」（§4.1），GUI/CLI/Shell 均只产出 JobSpec |
| SRS §3.4 / 表 7-1 | 开源合规：产品自身 MIT；集成 7-Zip SDK（LGPL+unRAR 附加条款）、zstd/lz4（BSD）、brotli/zlib（MIT/Zlib）；SBOM 随版本发布 |
| SRS 表 3-4 / Q5 | 不支持 RAR 创建；unRAR 仅读 |
| NFR-PER | GUI 冷启动 ≤ 1.5 s、CLI 冷启动 ≤ 0.3 s、安装包 ≤ 20 MB → 限制链接与资源策略（§7.3、`specification/04-shell-platform.md` §6） |
| SRS §6.1 | CLI 指令体系为项目自定义规范，不内置 7-Zip 兼容别名；六条语法规则均为 P0 |
| Q4 已确认 | GUI 基于 aurora；aurora 交付形态为 C++20 静态库，消费者 `find_package(Aurora)` + `target_link_libraries(... Aurora::aurora)`（aurora:BUILD_OPTIONS.md） |
| Q1 已确认 | 三平台同源构建，Windows 优先；平台差异收敛到平台层（PA） |

## 3 系统总览

```text
┌────────────────────────────────────────────────────────────────┐
│ 表现层（三形态，均为引擎之上的薄壳）                                │
│  aurorazip-gui.exe      aurorazip.exe(CLI)     azshext.dll     │
│  aurora widget/state    au::cli + 规则校验层    COM/Shell 接口    │
│         └──────────────────┬──────────────────┘                │
│                            ▼                                    │
│  适配层  azapi：C ABI（句柄 + JSON JobSpec）· COM 封装             │
│                            ▼                                    │
│  核心引擎层 zipcore（纯 C++20 逻辑库，静态/动态两可）                │
│   format(容器编解码注册表) · codec(算法封装) · crypto(加解密)        │
│   task(任务调度/取消/进度) · io(缓冲/分卷/临时) · fs(路径/代码页/通配) │
│                            ▼                                    │
│  平台层 PA（隔离 Win/macOS/Linux 差异）                            │
│   文件系统扩展属性 · DPAPI/Keychain/libsecret · CSPRNG · 通知       │
├────────────────────────────────────────────────────────────────┤
│ 第三方引擎：7z SDK(LZMA/LZMA2/BCJ2) · zstd · lz4 · brotli ·       │
│            zlib · bzip2 · unRAR（仅解码，许可受限）                │
└────────────────────────────────────────────────────────────────┘
```

对应 SRS 表 3-3 四层。CLI 的 argv 解析复用 aurora `au::cli` 模块（纯逻辑、零 I/O，aurora:specification/09-cli.md），不引入渲染路径；GUI 全面基于 aurora 组件层/响应式核心。

## 4 核心设计决策（架构基线）

### AZ-DES-01 · 统一任务参数模型 JobSpec

所有三形态把用户意图编译为一个 **JobSpec**（可序列化为 JSON 的封闭结构）：动作（add/update/sync/delete/extract/extract-flat/list/test/benchmark/checksum/info）、目标档案、输入集合（路径/通配/列表文件/stdin）、压缩参数（格式/级别/字典/线程/固实/算法）、解压参数（输出目录/覆盖策略/代码页/智能解压模式）、安全参数（密码引用而非明文持有，见 `specification/05-security.md` §4）、输出控制（json/progress/log/quiet/verbose）。

- JobSpec 是引擎唯一入口参数；`azapi` 暴露 `az_job_from_json / az_job_validate / az_job_execute`。
- GUI 压缩向导、CLI 解析结果、Shell 菜单项，三方各自独立编译出 JobSpec，其后走同一条引擎代码路径 → FR-CLI-08「同参数产出内容哈希一致」由结构保证，测试仅作验证。
- JobSpec 的 JSON Schema 版本化（`az.jobspec.v1`），随引擎接口一起评审冻结；v1 键表、规范形与演进规则见 [specification/07-jobspec.md](specification/07-jobspec.md)，机器可读定义见 [schemas/az.jobspec.v1.schema.json](schemas/az.jobspec.v1.schema.json)。

### AZ-DES-02 · 引擎线程模型与回投

zipcore 自带工作线程池（不依赖 aurora 的线程池，保持零依赖）；GUI 进程内经 `au::async`/`MainQueue` 把进度事件回投主线程（aurora 单线程 UI 不变量，aurora:ARCHITECTURE.md §3.1）；CLI 无 UI 循环，用 `Task::blocking_wait` 或自驱排水；Shell 扩展进程内任务以回调线程直投。详见 `ARCHITECTURE.md` §4。

### AZ-DES-03 · 引擎与 aurora 的边界

aurora 的压缩编解码器注册表（aurora:specification/01-core.md §12）只提供 gzip/zlib/deflate 字节流**解码**能力（内置 wuffs 解码器，`can_compress()` 恒假，无 zip 容器语义）。结论：**容器语义与任务/加密/流水线由 zipcore 自研；单流压缩算法接入成熟第三方库**（zlib deflate、bzip2、zstd、lz4，经 `cmake/AddThirdParty.cmake` 引入，注册进产品自己的 `az::codec::Registry`；LZMA/LZMA2 走 7z SDK、br 走 brotli，接入时机见 TASK.md T1.3/T1.4）。zipcore 不耦合 aurora 的注册表；HTTP `Content-Encoding` 等 aurora 内消费方与本产品互不影响。第三方库均非 aurora 头文件，引擎边界（不变量 I-1）不受影响，由 `tools/check_core_layer_boundary.py` 静态门禁持续证明。aurora 在产品中只承担：GUI 全套、CLI 的 argv 解析（`au::cli`）、JSON 值容器（`au::json`，CLI `--json` 输出与 JobSpec 序列化）、i18n/theming/preferences/拖放/剪贴板/文件对话框/系统通知/最近文档等平台门面。许可登记见 `LICENSES/third-party-notices.md`（AGENTS.md 规则 13）。

### AZ-DES-04 · 交付物形态

| 二进制 | 说明 |
| --- | --- |
| `aurorazip-gui.exe` | GUI 主程序（链接 aurora + zipcore + azapi） |
| `aurorazip.exe` | CLI（链接 au::cli/au::json 子集 + zipcore + azapi；不链入窗口/渲染路径，见 §7.3） |
| `azshext.dll` | Shell 扩展（经典 IContextMenu + Win11 IExplorerCommand；仅经 azapi C ABI 调用引擎） |
| `zipcore.dll` / `azapi.dll` | 引擎与适配层动态形态（GUI/CLI/Shell 共享，控制包体与内存）；静态形态供 CI 单测 |
| `aurorazip-updater.exe` | 独立更新器进程（替换自身正在运行的文件需进程分离） |

## 5 模块地图

| 模块 | 目录 | 设计分册 |
| --- | --- | --- |
| zipcore 引擎 | `src/core/` | `specification/01-zipcore.md` |
| 适配层 azapi / COM | `src/api/` | `ARCHITECTURE.md` §5 |
| CLI | `src/cli/` | `specification/02-cli.md` |
| GUI | `src/gui/` | `specification/03-gui.md` |
| Shell 集成与平台层 | `src/shell/`、`src/pa/` | `specification/04-shell-platform.md` |
| 安全与加密 | `src/core/crypto/`、`src/core/fs/sanitize` | `specification/05-security.md` |
| 构建与部署 | `cmake/`、`packaging/` | `specification/04-shell-platform.md` §6 |
| 需求追踪 | — | `TRACEABILITY.md` |

## 6 文档导航

1. [ARCHITECTURE.md](ARCHITECTURE.md) — 进程/线程模型、层间契约、错误处理、日志、配置持久化、设计不变量
2. [specification/01-zipcore.md](specification/01-zipcore.md) — 核心引擎：格式注册表、压缩/解压流水线、任务调度、代码页、容量
3. [specification/02-cli.md](specification/02-cli.md) — CLI：SRS 6.1 六规则到 `au::cli` 的映射、退出码、结构化输出
4. [specification/03-gui.md](specification/03-gui.md) — GUI：界面结构、响应式状态、任务中心、大列表、拖放、主题与本地化
5. [specification/04-shell-platform.md](specification/04-shell-platform.md) — Shell 集成、平台层、安装部署与更新
6. [specification/05-security.md](specification/05-security.md) — 加密、路径安全、密码生命周期、隐私
7. [specification/06-visual.md](specification/06-visual.md) — 视觉规范：色板、字阶、间距圆角动效、组件细则、图标与无障碍红线
8. [TRACEABILITY.md](TRACEABILITY.md) — 需求追踪矩阵（FR/NFR → 设计条目）

## 7 横切设计决议

### 7.1 命名与代码规范

产品自有代码沿用 aurora codespec 的编码规范（aurora:CODING_STANDARDS.md）：类型 PascalCase、函数/变量 snake_case、私有成员尾下划线、事件回调 `on_` 前缀；一切可失败操作返回 `az::Result<T>`（结构与 aurora `Result/Error` 同构，但定义在 zipcore 内，引擎不 include 任何 aurora 头）；用户可见字面量默认 ASCII，中文一律走 i18n 词表。

### 7.2 版本与兼容

- 语义化版本；`azapi` C ABI 与 JobSpec Schema 二进/文本兼容演进（只增不删，结构体带 `struct_size` 版本字段）。
- CLI 短指令位一经发布不再变更语义（SRS 6.1 规则六）→ 保留字登记表 `docs/cli-reserved.md` 入库，新增能力优先长指令。

### 7.3 包体与启动预算

安装包 ≤ 20 MB / 单架构（SRS 表 5-1）：zipcore 静态编译进各宿主，LTO + 按平台剪裁未用 codec；CLI 通过目标级源文件选择只链 `core+api+cli` 相关对象（CMake 对象库分组，见 `specification/04-shell-platform.md` §6.3），启动路径禁用 i18n 词表全量加载与 GDI 字体枚举（GUI 才需要）。冷启动预算分解见 `ARCHITECTURE.md` §7。

## 8 风险承接（对齐 SRS 表 10-1）

| 风险 | 设计层缓解 |
| --- | --- |
| 压缩率追平 7-Zip | 直接集成 7z SDK 同源实现为默认路径，自研仅作优化分支（`01-zipcore.md` §3.2 双轨开关） |
| Win11 菜单适配 | IExplorerCommand 独立实现且与经典菜单双注册，注册失败自动回退（`04-shell-platform.md` §2.3） |
| aurora 成熟度 | 产品代码只在 GUI/CLI 前端触及框架；azapi 保证引擎可脱离框架独立发布与测试 |
| 代码页误判 | 置信度阈值 + GUI/CLI 双入口手动指定 + 样本回归库（`01-zipcore.md` §7） |
| 开源许可合规 | 第三方组件全量清单与许可文本随源码树 `LICENSES/` 归档；unRAR 只读约束在 format 层类型系统强制（无 `create_rar` 入口） |
