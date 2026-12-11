# AGENTS.md — AuroraZip 协作单一入口（路由 + 硬约束）

> 目的：① 把开发者 / AI 引导至 `codespec/` 里的唯一权威设计与需求文档；② 列出不可违反的硬约束，**细则不在这里**，完整导航见 §4。

---

## 1 项目定位

AuroraZip：跨平台文件压缩与解压缩软件（Windows 优先，macOS/Linux 同源构建）。GUI / CLI / 资源管理器右键三形态由同一核心引擎 `zipcore` 驱动，行为一致。C++20；GUI 与 CLI 解析基于自研 aurora 框架（静态库外部依赖，位于 `D:\Projects\CLionProjects\aurora`，其内部规范**不约束本仓库结构**，只约束对接方式）。

- 命名空间 `az`（zipcore/azapi）、`azgui`（GUI 层）；引擎零 UI 依赖。
- 需求基线 = [SPEC.md](codespec/SPEC.md)（V1.3，勿改内容与编号）；设计基线 = `codespec/`；两者冲突时以 SPEC.md 需求为准、codespec 设计为准，并走变更流程回填。

## 2 目录布局

`include/az/`（引擎公共头）+ `src/core|api|cli|gui|shell|pa/`（实现）、`third_party/`（7z SDK、zstd、lz4、brotli、zlib、bzip2、unRAR——**不许修改**，补丁一律走 overlay 目录）、`tests/`（`utest_*`/`itest_*`/`fuzz_*`/`corpus/`）、`cmake/`、`tools/`（门禁脚本）、`packaging/`（MSI/便携/更新器）、`docs/`（CLI 保留字表等运行资料）、`codespec/`（设计文档全部在此）。根留 `AGENTS.md`、`SPEC.md`、`TASK.md`、`CMakePresets.json`；`build*/` 不入 Git、不可引用。

## 3 构建 · 测试 · 门禁

```powershell
cmake --preset vs-x64          # configure（MSVC x64；联调 aurora 用 add_subdirectory 模式，六个 AURORA_BUILD_*/ENABLE_* 开关须在 add_subdirectory 前关闭）
cmake --build build --config Release
ctest --test-dir build         # 全量测试 + check_* 门禁
```

- 预设矩阵：x64/ARM64 × {MSVC, Clang}；aurora 经 `find_package(Aurora REQUIRED)` 安装态引入，`target_link_libraries(<tgt> PRIVATE Aurora::aurora)`，Windows 消费者自行声明 `NOMINMAX`（aurora:BUILD_OPTIONS.md）。
- **测试写法**：一实现文件对应一 `utest_*.cpp`；golden 交叉语料（本实现 ⇄ 7-Zip 26.06 互解）从仓库根 `tests/corpus/` 直跑；CLI 退出码逐码触发用例；密码/路径安全样本集 100% 拦截为**一票否决门禁**。
- 覆盖率口径仅 `src/core/**`，目标 ≥ 70%（SRS 表 2-3）。

### 3.1 变更 → 必跑门禁

| 改了什么 | 必跑门禁 |
|:---|:---|
| `src/core/**`（引擎任何改动） | `utest_core` 全量 + `check_core_layer_boundary`（引擎禁含 aurora 头）+ 互解 golden |
| JobSpec / azapi C ABI / 错误码表 | `check_abi_compat`（struct_size 与只增不删）+ `az.jobspec.v1` schema 校验 + FR-CLI-08 一致性回归 |
| CLI 指令（新增/调整） | `check_cli_grammar`（SRS 6.1 六规则）+ 保留字冲突检查（禁改已发布短指令语义） |
| `codespec/` 文档 | `check_codespec_xref`（内部链接可达）+ TRACEABILITY 行同步 |
| `src/**` 里新增/改动上屏文案，或 `i18n/*.json` | `check_no_cjk_literals`（`src/**` 字符串里不许有 CJK，注释除外）+ `azgui_i18n` 能重建（`gen_i18n` 校验 key 形状、译文结构与基准一致） |
| Shell 扩展 / 安装器 | `check_no_hardcoded_paths` + explorer 注入稳定性冒烟（右键 500 项无超时用例） |

## 4 文档导航（codespec/ 及根文档）

标「权威」= 该领域唯一权威，冲突时以它为准。

| 你要解决的问题 | 读这个 |
|:---|:---|
| 需求原文、验收标准、格式矩阵、CLI 规范 | 权威 [SPEC.md](codespec/SPEC.md)（§6.1 CLI、§8 验收、附录 A/B） |
| 架构决策、分层、交付形态、核心不变量 | 权威 `codespec/DESIGN.md` |
| 进程/线程模型、层间契约、错误与日志、配置、启动预算 | 权威 `codespec/ARCHITECTURE.md` |
| 引擎内部：格式注册表、流水线、任务、代码页、工具集 | `codespec/specification/01-zipcore.md` |
| CLI：语法规则映射、退出码、JSON、密码途径 | `codespec/specification/02-cli.md` |
| GUI：界面结构、响应式状态、虚拟列表、任务中心 | `codespec/specification/03-gui.md` |
| Shell 集成、平台层、构建部署更新 | `codespec/specification/04-shell-platform.md` |
| 加密、路径安全、密码生命周期、供应链 | 权威 `codespec/specification/05-security.md` |
| 视觉规范：色板、字阶、间距圆角、动效、组件细则、图标、无障碍 | 权威 `codespec/specification/06-visual.md` |
| 需求 → 设计 → 验证对应关系 | `codespec/TRACEABILITY.md` |
| 推进顺序与任务拆分 | `TASK.md`（进度入口，里程碑出口标准以 SPEC.md 表 9-1 为准） |
| aurora 框架契约（对接时查） | `D:\Projects\CLionProjects\aurora\codespec\`（引用格式 `aurora:<文件> §N`；只读，勿在本仓库复制其内容） |

## 5 硬规则（编号对外有引用，勿改序）

1. **引擎与框架边界**：`src/core/**` 与 `src/api/**` 禁止 `#include "aurora/..."`（不变量 I-1）；GUI 之外使用 au::cli/au::json 等仅限声明的白名单模块。
2. **一切用户意图先编译为 JobSpec**：GUI/CLI/Shell 不得绕过 `az_job_execute` 直触引擎内部函数（不变量 I-2，FR-CLI-08 的结构保障）。
3. **UI 单线程纪律**：引擎事件回投 `MainQueue` 后才允许写 `State`；`on_click` 等回调内禁止阻塞等待任务（不变量 I-3）。
4. **密码只走 `SecureBuffer`**：日志、事件流、journal、序列化、转储五个出口按类型强制排除（不变量 I-4，05 §4）。
5. **写盘路径必过 `sanitize_path()` 单点**（不变量 I-5，05 §3）；不得新增旁路。
6. **CLI 短指令位一经发布永不变更语义**：新增能力优先长指令；改动前先查 `docs/cli-reserved.md` 并同步登记（SRS 6.1 规则六）。
7. **RAR 与 ZipCrypto 没有创建路径**：注册表类型系统上不存在 writer 条目，不得以"运行时拒绝"替代结构性约束（01 §2、05 §1）。
8. **代码与文档同批次同步**：改公共 API/JobSpec/错误码/指令集，同批更新对应 codespec 分册与 TRACEABILITY 行；文档不滞后于代码。
9. **不得凭记忆假设 aurora API 存在**：以 aurora 仓库头文件与 `aurora_api.json` 为唯一事实；本仓库不复制其文档正文，引用一律用 `aurora:` 锚点。
10. **命名与注释沿用 aurora 规范**：类型 PascalCase、函数/属性 snake_case、回调 `on_` 前缀、私有成员尾下划线；公共头 `///` Doxygen、`@param/@return` 写全（aurora:CODING_STANDARDS.md §11/§13）。
11. **面向用户字面量默认 ASCII**：中文一律进 i18n 词表（镜像 aurora `check_no_cjk_literals`；词条文件除外）。
12. **引用须可达且随仓库分发**：文档引用写仓库相对路径+章节锚点；禁引 `build*/`、`*.draft.md`、本机绝对路径（aurora 框架路径除外，须在 §4 表中登记）；未落地事项标「计划/待定」。
13. **third_party 不许修改**：需要补丁时写入 `third_party/overlay/<pkg>/` 并在 SBOM 登记；许可变更（unRAR 条款、LGPL 边界）必须法务复核后才可合入。
14. **触及设计基线的改动先写提案**：动 JobSpec Schema、分层边界、CLI 保留字或性能门槛前，在 `codespec/changes/<语义短名>/proposal.md` 写清动机、变更内容、验收判据与回写落点，评审通过后落码；日常小修不需要。
15. **Aurora 框架 BUG / 缺口只记录不擅修**：aurora 为外部依赖，可能存在缺陷或能力缺口。编写 AuroraZip 过程中一旦发现（API 行为与文档不符、崩溃、性能异常、缺失能力等），须**及时**登记到 `docs/aurora-issues.md`（逐条写：发现日期、现象与复现要点、影响的 AuroraZip 模块、临时绕行方案、「计划/待定」状态），并在对应代码处以注释引用条目编号；**不得擅自修改 aurora 仓库源码修复**，框架侧修复由 aurora 仓库自身流程处理。

> 进度与验收的事实来源：SPEC.md（需求）→ codespec/（设计）→ TRACEABILITY.md（对应）→ TASK.md（推进）。任何一处与代码冲突，先修文档再动工。
