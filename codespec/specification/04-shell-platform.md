# 分册 04 · Shell 集成、平台层与部署

> 覆盖需求：FR-SHL-01…06、FR-DEP-01…08、SRS §6.2/6.3/6.4、NFR-COM 平台侧。

---

## 1 azshext.dll 总则

- 单 DLL 承载全部 COM 出口（IContextMenu3 / IExplorerCommand / IDropTarget / IPreviewHandler P2），注册表按能力分键指向同一模块，减少安装项。
- 进程内**禁止**静态链引擎（../ARCHITECTURE.md §1）；仅 `LoadLibrary("azapi.dll")` 动态获取 C ABI；`DllRegisterServer` 由安装器调用。
- 任何异常不得越过 COM 边界；菜单查询回调 O(选中数) 内返回（≤ 500 项多选无超时，FR-SHL-03：仅缓存路径指针数组，延迟到 Invoke 才物化 JobSpec）。
- **动态 ABI 已落地形态（TASK.md T3.3）**：`include/az/shell/api_host.h` + `src/shell/api_host.cpp` 的 `ApiHost` 用 `LoadLibraryW`/`dlopen` 显式加载 `azapi.dll`/`libazapi.so`，逐个解析 13 个导出并保存函数指针；`ApiHost` 不复制引擎对象、不静态链接 `az_core`，析构/`unload()` 释放模块。CMake 共享目标 `azapi` 以 `AZ_API_SHARED`/`AZ_API_BUILDING` 导出 C ABI，`az_shell` 只含菜单 JobSpec 编译与加载器。`include/az/shell/host.h` 的 `build_job` 是经典菜单与 Win11 菜单共用的纯函数。COM 接口本体与注册表（T6.1/T6.2）在此之上拼接，不新增引擎路径。
- **T6.1 骨架已落（2026-12-10）**：`src/shell/azshext.cpp` + `azshext.def` 产出 35 KB `azshext.dll`，导出 `DllGetClassObject` / `DllCanUnloadNow` / `DllRegisterServer` / `DllUnregisterServer`；`ContextMenu` 实现 `IShellExtInit` + `IContextMenu3` + `IObjectWithSite`（Apartment），`IShellExtInit::Initialize` 只把 CF_HDROP 路径复制成 UTF-8 数组，`QueryContextMenu` 用静态标签插一个 `AuroraZip` 子菜单七项（Extract here / Smart extract / Extract to "<name>\" / Compress to ZIP / Compress to 7z / Add to archive... / Test integrity），`GetCommandString` 给稳定 verb 与帮助文本；`InvokeCommand` 暂返回 `E_NOTIMPL`，把实际轻任务直执行与 GUI 移交留给 T6.2，保证 explorer 内不启长任务。首次 `QueryContextMenu` 仅尝试 `ApiHost::load` 自检，不执行任务；`dumpbin /dependents` 无 `azapi/az_core`，DLL 不含引擎。注册写 `HKLM\Software\Classes\CLSID\{D1F7B1A4-…}\InprocServer32`（Apartment）与 `*\shellex`、`Directory\shellex` 两个 ContextMenuHandlers 键，卸载对称删除。`utest_shell_com` 直接 `LoadLibrary` 该 DLL，经类工厂取 `IContextMenu3`、插七项、校验首个 verb 与卸载计数。

## 2 经典右键菜单（FR-SHL-01）

`IContextMenu::QueryContextMenu` 插入顶级分组项 **AuroraZip ▸**：`解压到当前位置 / 智能解压 / 解压到 "<档案名>\" / 列出并预览 / 压缩为 ZIP / 压缩为 7z / 添加到压缩包…(向导) / 测试完整性`。多选与混合选择（文件夹+文件）统一编译 JobSpec 输入集合（FR-SHL-03）。`Invoke` 执行策略（AZ-SHL-01）：轻任务（解压到指定目录、非加密）直接 `az_job_execute` 并 `SystemTray` 进度气泡；向导类与重任务 `CreateProcess` 移交 GUI（`--job <base64-jobspec>`）——explorer 进程内不长任务。

- **T6.2 经典菜单已落（2026-12-10）**：八项顺序按上表，`InvokeCommand` 拒绝字符串 verb/越界命令号后，用 `az::shell::build_job` 生成 JobSpec，再以最小 `az.jobspec.v1` 文本（action/archive/inputs/format/extract_mode/overwrite/yes，**不含密码**）写入 `%TEMP%\AuroraZip-job-<pid>-<tick>.azjob`，`CreateProcessW` 启动同目录 `aurorazip-gui.exe --job-file <file>` 移交；GUI 在单实例取得后读入、剥 UTF-8 BOM、关闭句柄并删除文件，首帧 `jobspec_from_json` 成功后 `submit`，失败在状态栏报 “cannot start the shell task”。“列出并预览”走 `--open <archive>`，直接进档案列表而非任务队列。explorer 侧仍不加载引擎、不跑任务；`Invoke` 的路径数组来自 `Initialize` 时缓存的 CF_HDROP（O(n) 复制），菜单查询 O(1)。500 项选择由 `utest_shell_com` 的 `FakeDrop` 注入并在 250 ms 内完成查询。**本轮统一走 GUI 移交**：轻任务直执行与 `SystemTray` 气泡尚未接入，待后续在 azapi 回调 + 驻留托盘进程可用后补；当前“不重活”优先。

## 3 Windows 11 新式菜单（FR-SHL-02）

`IExplorerCommand` 双级结构：根命令 `AuroraZip`，`IEnumExplorerCommand` 下挂 8 个子命令（解压到此处/智能解压/解压到命名目录/列表预览/压缩为 ZIP/压缩为 7z/添加到压缩包…/测试完整性），完整覆盖经典菜单动作；`GetFlags` 根 `ECF_HASSUBCOMMANDS`，`GetState` 依选中项扩展名与目录属性动态显隐（解压/列表/测试只对档案生效，多选按 `MultiSelectModel=Player` 一次调用）。注册：`HKLM\SOFTWARE\Classes\CLSID\{...}\InprocServer32`（ThreadingModel=Apartment）+ `HKLM\SOFTWARE\Classes\{*,Directory,Directory\Background}\shell\AuroraZip` 的 `ExplorerCommandHandler`/`MUIVerb`/`Icon`/`MultiSelectModel`，与经典 `ContextMenuHandlers` 双注册；注册失败或 OS < Win11 自动回退经典路径（SRS §6.2 回退要求）。Windows 11 24H2 菜单视觉抽样在发布前执行；Shift 调传统菜单为 OS 内建行为（「其他选项」），文案引导。

## 4 文件关联与拖放（FR-SHL-04/05 / SRS §6.3）

- 关联：设置中心调 aurora 的文件关联接口（aurora:specification/06-app-platform.md §8.14；HKCU ProgID 声明候选，**不抢默认**，符合 6.3「遵循 UserChoice 不劫持」）；双击经 URL 方案/`-k` 打开参数进入 GUI 主窗口。卸载清理见 §6.4。
- 拖到程序图标（FR-SHL-04，P1）：`IDropTarget`（快捷方式目标）与 GUI 窗口共用「拖入即按默认设置压缩/解压」逻辑，默认值读 Preferences。
- 预览处理器（FR-SHL-06，P2）：`IPreviewHandler` zip/7z 清单页；冲突检测：仅注册自己 ProgID 下。
- **T6.4 关联声明已落（2026-12-10）**：GUI 启动按 `shell.assoc_mask`（持久化位掩码，ZIP/7Z/TAR/GZ 各一位）对 aurora `register_file_association` / `unregister_file_association` 做幂等同步（声明=替换、撤销无登记=成功）；设置页开关切换即时声明/撤销并以状态栏反馈（`ui.settings.assoc_applied/removed/failed`）。zip/7z/tar/gz 不在 aurora MIME 词汇表，声明显式携带 MIME（application/zip、x-7z-compressed、x-tar、gzip）；Windows 后端只写 `HKCU\Software\Classes\Aurora.<stem>.<ext>`（open command 为 `"exe" "%1"`、DefaultIcon）+ `Software\AuroraApplications\<stem>\Capabilities\FileAssociations` + `RegisteredApplications`，默认处理程序由用户决定。双击链路：ProgID command 的 `%1` 作为裸路径参数进 GUI（`--open` 的无标志回退），已实机验证打开档案列表；拖到程序图标同此 argv 路径（快捷方式 `IDropTarget` 属安装器阶段）。实机验证：mask=63 全注册（4 ProgID + Capabilities + RegisteredApplications）、mask=0 全撤销；`AssociatedQueryString` 归属查询不受本应用声明干扰（当前归属 Bandizip，符合"不抢默认"）。
- 经验教训：设置值全部按**字符串**持久化（`prefs.get<std::string>`）；手改 `aurorazip.json` 时数字类型会导致读取回退默认值——排查 T6.4"撤销未生效"实为测试方法假象，代码无缺陷。

## 5 平台层（pa）

`src/pa/` 接口 + win32/darwin/linux 实现，为 zipcore `az::pa` 注入点与 GUI/Shell 系统能力提供统一门面：文件系统扩展属性/时间戳精度、CSPRNG（`BCryptGenRandom`）、DPAPI、通知、注册表/HKCU 策略键、Defender 调用（P2）、OneDrive 占位符检测（`io-cloud-placeholder`）。macOS/Linux 在 M3 交付同源构建（Q1）：Linux 侧对应 `.desktop` + `mimeapps.list`（aurora file_association 已覆盖）、Wayland/X11 集成由 aurora Surface 承担；SFX 仅 Windows，扩展平台降级为自解压脚本模板（P2 评估）。

- **T6.5 门面已落（2026-12-10）**：`include/az/pa/platform.h` 成为 `az::pa` 唯一公共入口。实际归属：**CSPRNG** 转发 `crypto::fill_random`（T2.4 已落）；**DPAPI** `dpapi_protect/unprotect`（`Crypt[Un]ProtectData` 用户域 + 可选附加熵，空输入对称短路，坏密文/异熵/异机报错）作为密码库（T2.5 P2，05 §6）的存储原语，POSIX 占位 `EngineNotImplemented`（M3 换 Keychain/libsecret）；**物理内存探针** `physical_memory_bytes`（`GlobalMemoryStatusEx`，FR-CMP-02 字典提示）。**不在本层**：时间戳/权限走引擎内 `std::filesystem`（`apply_mtime`/`apply_mode`，跨平台）；云占位符已在 io 层（T1.13 `io-cloud-placeholder`）；通知走 aurora `NotificationCenter`；Defender/注册表策略键随 P2 任务按需上收。`utest_pa` 覆盖 OS 探测、CSPRNG 转发、内存探针、DPAPI 往返/异熵拒绝/坏密文拒绝/空输入对称（66→67 项测试）。

## 6 构建与部署（FR-DEP）

### 6.1 引入 aurora

方式 A（发布构建）：`find_package(Aurora REQUIRED)` + `target_link_libraries(aurorazip-gui PRIVATE Aurora::aurora)`，feature 宏经 INTERFACE 自动传播；消费者自行声明 `NOMINMAX`。方式 B（联调）：`add_subdirectory` + `aurora_setup_consumer_target`，六项构建开关前置关闭（aurora:BUILD_OPTIONS.md）。CI 双矩阵：x64/ARM64（Q6 待定项以 x64 基线先行）× {MSVC, Clang}。

**CI 实现落地（T0.3，`.github/workflows/ci.yml`）**：aurora 经 FetchContent 公开仓库拉取（`cmake/AddAurora.cmake` 默认模式，无需凭据）；MSVC x64 全量构建 + ctest（全部 `check_*` 门禁随测试集执行），MSVC ARM64 与 clang-cl x64 构建冒烟（runner 无法执行 ARM64 二进制，测试集中在 x64 job）；覆盖率口径 `src/core/**` 以 OpenCppCoverage（Cobertura 报告 artifact）落进流水线，≥70% 门槛断言属 T8.1。runner 无本地 VS18 生成器，CI 统一走 Ninja Multi-Config 预设 + msvc-dev-cmd（`ninja-x64` / `ninja-arm64` / `ninja-clang-x64`）。

### 6.2 引擎构建开关

zipcore 每算法独立 CMake option（`AZ_CODEC_*`），安装包按平台剪裁（≤ 20 MB，NFR-PER）；压缩能力恒编入不受 aurora 开关影响。

### 6.3 CLI 体积与冷启动

CLI 目标只链 `core/api/cli` 对象库分组（DESIGN §7.3）：排除窗口/渲染/i18n 词表全量/图像解码，链接 `/PROFILE` 后实测 ≤ 0.3 s 预算（§../ARCHITECTURE.md 9）。

### 6.4 安装包

- WiX MSI（Per-machine/Per-user 双模式，FR-DEP-01；ARM64 单独 MSI）+ 静默 `/S` 与 MSI 属性面（FR-DEP-03，SCCM/Intune 抽样）。
- 便携版（FR-DEP-02）：目录包，`portable.flag` 触发 `Preferences::with_location(exe_dir)`，配置就地、数据隔离，与安装版并存（HKCU 键位带 `Portable` 后缀实例区分）。
- 卸载（FR-DEP-05）：卸载序：停任务→清关联（仅摘本应用声明）→反注册 COM→删 journal/临时→询问保留配置。
- 更新（FR-DEP-04）：独立 `aurorazip-updater.exe`；清单 HTTPS+验签（SRS §6.4，端点待定）；双重校验（Authenticode+摘要）失败即中止；企业策略键可整体禁用；EV 签名纳入发布门槛（表 8-2）。骨架范围见 §6.4.4。

#### 6.4.1 实现落地（T7.1）

组件清单（Release 分发集，五件）：`aurorazip-gui.exe`、`aurorazip.exe`（进 PATH）、`azapi.dll`、`azshext.dll`、`messages_en.bin`。

- **MSI**（`packaging/msi/`，WiX 5 `wix build`，构建入口 `tools/build-msi.ps1`）：
  - `product.wxs`（per-machine，ProgramFiles64Folder\AuroraZip，HKLM COM 注册 + 系统 PATH）；`product-user.wxs`（per-user，`%LOCALAPPDATA%\Programs\AuroraZip`，HKCU COM 注册 + 用户 PATH，独立 UpgradeCode）。ARM64 产物待 CI 矩阵出包。
  - azshext COM 注册写 MSI Registry 表（非 SelfReg）：CLSID InprocServer32（ThreadingModel=Apartment）+ `*\shellex` 与 `Directory\shellex` 两个 ContextMenuHandlers 键；MSI 卸载/回滚自动清理（实测卸载后三键、目录、PATH 全清，T7.2 的 COM/文件清理由 MSI 承担）。
  - 静默：`msiexec /i <msi> /qn`（MSI 属性面承接 FR-DEP-03，`/S` 是 NSIS 语义，此处以 msiexec 标准属性为准）。
  - 包体门禁（T7.5 前置断言在 `build-msi.ps1`）：MSI ≤ 20 MB（x64 实测 ~4.6 MB）。
  - 经验：per-machine MSI 在非提升 shell 静默安装报 1925（需管理员），per-user 变体免提权可全程脚本化验收。
- **便携版**（`packaging/portable/build-portable.ps1`）：收集五件产物 + 空 `portable.flag`；GUI 启动检测 exe 同目录 `portable.flag` → `Preferences::instance_at("aurorazip", exe_dir/aurorazip.json)`（src/gui/main.cpp），配置就地、与安装版（LOCALAPPDATA）读写双向隔离（实测：预置 mask 0/本机 63，互不串写）；设置页底栏显示"便携模式：配置存于程序目录"。

#### 6.4.2 卸载清理序实现（T7.2）

per-user MSI 结构性承担（`product-user.wxs`，卸载/回滚自动执行，实测全部清零）：

- **关联清理**（FR-DEP-05）：`AssocRegistration` 组件组写 GUI 幂等同步所用的同一批 HKCU 键——4 个 ProgID（`Aurora.aurorazip-gui.<ext>`，含 `shell\open\command` 与 `DefaultIcon`）、`AuroraApplications\aurorazip-gui\Capabilities`（含 FileAssociations 映射）、`RegisteredApplications\aurorazip-gui`；组件随包卸载，被移除的安装不残留"打开方式"候选。GUI 运行时重写同键后，卸载对已删值是 no-op。GUI `mask=0` 幂等撤销与 MSI 预写键兼容。
- **journal/任务临时**：`RemoveFile`/`RemoveFolder` 卸载时清 `%LOCALAPPDATA%\AuroraZip\journal` 及其父目录。
- **配置保留**：`%LOCALAPPDATA%\aurorazip.json` 不在 MSI 管理范围，卸载保留——"询问保留配置"的保守默认（保留），询问式 UI 留安装器 UI 阶段。
- **已知限制**：per-machine MSI 不清 HKCU（多用户上下文），其关联残留由 per-user 口径覆盖或用户手动撤销；运行中的 GUI 由 Windows 重启管理器在卸载时处理（静默模式下按 MSI 默认关闭/计划重启删除）。

GUI 启动期 journal 恢复/清理逻辑不变（FR-GUI-11）。

#### 6.4.3 崩溃报告与匿名统计实现（T7.4）

独立模块 `az::diagnostics`（`include/az/diagnostics/diagnostics.h` + `src/diagnostics/`），CMake 选项 `AZ_ENABLE_DIAGNOSTICS`（默认 ON）编译期整体移除——OFF 时全部入口为 no-op 且零 dbghelp 引用（ARCH §6，FR-DEP-06/08）。

- **崩溃转储（本地）**：`install_crash_handler` 注册 `SetUnhandledExceptionFilter`，未处理异常写 `aurorazip-<UTC 时间戳>.dmp` 到 `%LOCALAPPDATA%\AuroraZip\crash`（CLI 同根；便携随程序目录），只保留最新 5 份；filter 写完即终止，`EXCEPTION_EXECUTE_HANDLER`。无任何上传行为（端点未定，隐私声明法务未过）。
- **匿名统计（明示开启）**：`record_usage` 只接受 `[A-Za-z0-9._-]` 事件标识（>64 字符/含分隔符/引号一律拒绝），写 `usage.jsonl` 单行 `{"ts":"<UTC>","event":"<tag>"}`；`set_usage_enabled` 实时跟随设置页 `advanced.telemetry`（默认关），关闭时事件不落盘。当前埋点：`archive.open`。不收集路径/文件内容；模块零网络调用（FR-DEP-08）。
- **测试**（`utest_diagnostics`）：开关门禁/匿名内容断言（无 `:\`、`/`、`Users`）/标签拒绝/dump 发现；转储路径以合成 `EXCEPTION_POINTERS` 真调 MiniDumpWriteDump 验证（`detail::force_crash_dump`）；子进程真崩测试在注册了 JIT 调试器的机器上自动跳过——**本机 `AeDebug\Debugger=vsjitdebugger` 会接管 second-chance 异常，`SetUnhandledExceptionFilter` 的用户 filter 不被调用**（最小 repro 复现确认，属开发机环境现象而非产品缺陷），无 JIT 的 CI 环境跑真链路。

#### 6.4.4 updater 骨架与企业策略键实现（T7.3）

`az_updater` 静态库（`include/az/updater/updater.h` + `src/updater/`，链 az_core/az_pa）+ 薄壳 `aurorazip-updater.exe`。骨架边界：清单来自本地路径；HTTPS 拉取、Authenticode 验签与更新端点随真实更新服务落地（SRS §6.4 端点待定），落点已在 `src/updater/main.cpp` 注明。

- **清单解析**（`parse_manifest`）：窄 JSON 解析器，仅接受 `version` 与 `files[{name,sha256,source,url}]`（`url` 骨架忽略、`source` 驱动本地 staging）；未知键、非法转义、路径分隔符（`name` 只允许裸文件名）、非 64 hex 摘要一律拒绝。字符串转义只支持 `\\` 与 `\"`（清单值为路径与 hex 摘要）；清单文件含 CRLF 尾随空白可正常解析。
- **企业策略键**（FR-DEP-04，ARCH §7）：`az::pa::policy_disables_updates()` / `policy_disables_telemetry()` 读 `HKLM\SOFTWARE\Policies\AuroraZip\DisableUpdates|DisableTelemetry`（DWORD≠0 为真，缺省视为未托管=false），restrict-only；updater 命中即拒（退出码 6），GUI 遥测开关被 `policy_disables_telemetry()` 二次门禁（src/gui/main.cpp persist_settings）。缺省路径实机验证；键翻转需 HKLM 写权限（admin/CI）。
- **事务换装**（`run_update`）：策略拒绝 → 解析 → 版本相同即 Current（幂等退出 0）→ 全部 payload 先 stage（复制为 `<name>.new` 并对源文件与落盘文件各做一次 SHA-256 校验，任一失败清 staging 后按 MissingPayload/BadDigest 拒绝，已装文件不动）→ `swap_in`（rename 舞步 target→`.old`、staged→target，失败按逆序回滚为 ApplyFailed）。
- **退出码**：0 updated/current、1 参数、2 清单、3 摘要、4 payload 缺失、5 应用失败（已回滚）、6 策略禁用。
- **测试**（`utest_updater`）：解析正/负例（缺 version、file 缺字段、`../x`、非 hex、未知键）、策略缺省断言、端到端（equal→Current、成功替换且 staging 清理、digest 失败原文件不动、payload 缺失拒绝）；`aurorazip-updater.exe` 实机端到端（替换/幂等重跑/digest=3/missing=4）。

### 6.5 合规产物

SBOM（cyclonedx 自动生成）+ `LICENSES/` 第三方许可文本（LGPL/unRAR/BSD/MIT 原文）随安装包 `legal/` 目录分发（NFR-LEG / SRS 表 3-4）。

**实现落地（T0.4）**：根 `LICENSE`（MIT）；`LICENSES/` 存放 zlib/bzip2/zstd/lz4/liblzma/7z SDK/LGPL-2.1 七份上游许可原文（索引与来源 URL 见 `LICENSES/README.md`），人工审阅结论在 `LICENSES/third-party-notices.md`（brotli 待 T1.4 接入时补文本）；`tools/gen-sbom.py` 生成 CycloneDX 1.5 SBOM（组件版本与登记表交叉校验，不一致即失败），CI 每次运行产出 `sbom-cdx` artifact；安装包 `legal/` 汇出随发布产物集成落地。
