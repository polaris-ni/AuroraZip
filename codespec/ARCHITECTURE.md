# AuroraZip 架构设计

> 上位文档：[DESIGN.md](DESIGN.md)；分册：`specification/01…05`。
> 本文定义进程与线程模型、层间契约、错误处理、日志与配置持久化、启动预算与设计不变量。

---

## 1 进程模型

| 进程 | 生命周期 | 与引擎的关系 |
| --- | --- | --- |
| `aurorazip-gui.exe` | 用户会话内常驻可选；多实例经 `SingleInstance` 归并（aurora:specification/06-app-platform.md §8.13） | 链接 `zipcore`（静态）+ `azapi` |
| `aurorazip.exe` | 单命令即走即退 | 同上；无窗口/Surface 后端 |
| `azshext.dll` | 注入资源管理器进程（`explorer.exe`） | **禁止**静态内嵌引擎；仅经 `azapi.dll` 动态调用，保证引擎单版本 |
| 任务工作进程（可选，P2） | GUI 崩溃隔离用；MVP 不启用 | — |

Shell 扩展运行在第三方进程内，约束其稳定性预算：`azshext.dll` 自身不做重活，右键菜单点击后通过 `azapi` 起任务，或由 Shell 直接 `CreateProcess` 拉起 `aurorazip-gui.exe --job <base64>` 把执行移交主程序（AZ-ARCH-11，MVP 采用后者，避免 explorer 内长任务）。

## 2 线程模型

### 2.1 GUI 进程

- **UI 主线程**：aurora 单线程 UI 不变量——widget 树、`State::set`、事件处理只在主线程（aurora:ARCHITECTURE.md §3.1）。
- **引擎工作线程**：zipcore 内部线程池（任务级 worker + I/O 线程），数量由 JobSpec `threads` 决定（默认物理核数，FR-CMP-04）。
- **回投**：进度/完成事件经 `au::async` 回投 `MainQueue`，由 `Application::run` 值班循环排水；订阅方在 `Subscription` 析构时自动解绑（aurora:specification/02-state.md）。
- **禁止事项**：`on_click` 等 UI 回调内不得阻塞等待任务结果；跨线程读写 `State` 是设计违例（评审门禁项，见 §8 不变量 I-3）。

### 2.2 CLI 进程

无主循环：解析 → 编译 JobSpec → `az_job_execute`（引擎线程内跑）→ 主线程 `blocking_wait` + 定期向 stdout 写进度。Ctrl+C 处理线程置取消标志，引擎在块边界检查（取消响应 ≤ 1 s，FR-EXT-05 / FR-CLI 退出码 255）。

### 2.3 Shell 扩展

`azshext.dll` 内仅做参数组装与进程拉起，无任务线程。

## 3 层间契约

### 3.1 zipcore → 上层：事件流

引擎向上以事件流上报（`az::EventStream`，与 aurora 事件流契约同构语义但独立定义，aurora:specification/01-core.md §7）：

```cpp
enum class AzEventKind { Started, Progress, ItemDone, Warning, Error, NeedsPassword, NeedsOverwrite, NeedsCodepage, Finished, Cancelled };
struct AzEvent { AzEventKind kind; uint64_t task_id; double done, total; // 字节进度
                 std::string item; AzErrorCode code; uint64_t prompt; /*…*/ };
using AzSubscriber = std::function<void(const AzEvent&)>;   // 线程：引擎侧线程，接收方自行回投
```

`NeedsPassword` / `NeedsOverwrite` / `NeedsCodepage` 为**反向交互事件**（`prompt` 是本次提问的 id，应答时原样带回）：任务挂起在该条目，上层应答（`az_task_answer`）后继续；GUI 弹密码框/覆盖对话框、CLI 走交互提示或按 `-n/--yes` 与 `--overwrite` 策略自动应答、非交互无应答即按退出码 1 跳过。这一机制同时服务 FR-EXT-03/09 与 FR-CLI 规则四。

### 3.2 azapi（C ABI）

```c
// 句柄单次使用：from_json(ready) -> start(running) -> events/wait -> free
AZ_API const char* az_version(void);                          // "zipcore/azapi" 双版本
AZ_API const char* az_jobspec_schema(void);                   // "az.jobspec.v1"
AZ_API az_status   az_job_validate(const char* json, az_error_info* err);
AZ_API az_task     az_job_from_json(const char* json, az_error_info* err);
AZ_API az_task     az_job_execute(const char* json, az_event_cb cb, void* ud, az_status* st);
AZ_API az_status   az_task_start(az_task, az_event_cb cb, void* ud, az_error_info* err);
AZ_API az_status   az_task_wait(az_task, uint32_t timeout_ms, az_error_info* err);
AZ_API az_status   az_task_status(az_task);                   // AZ_PENDING / 终态
AZ_API uint64_t    az_task_id(az_task);
AZ_API az_status   az_task_cancel(az_task);                   // ≤1s 生效；NULL no-op
AZ_API az_status   az_task_answer(az_task, int32_t kind, const char* payload, az_error_info* err);
AZ_API void        az_task_free(az_task);                     // 等待并释放，回调内禁调
// 只读便利入口（GUI 列表与拖出物化，TASK.md T5.7）：-l 仍走 JobSpec List
AZ_API az_status   az_archive_list(const char* archive, const char* pw, size_t len,
                                   az_entry_cb cb, void* ud, az_error_info* err);
// 容器级事实（详情面板属性，TASK.md T5.12）：格式/总大小/压缩后/条目数/标志/注释
AZ_API az_status   az_archive_meta_read(const char* archive, const char* pw, size_t len,
                                        az_archive_meta* out, az_error_info* err);
AZ_API az_status   az_archive_extract(const char* archive, const char* out_dir,
                                      const char** entries, size_t count,
                                      const char* pw, size_t len, az_error_info* err);
AZ_API az_status   az_last_error(az_error_info* out);
```

句柄不透明、跨 DLL 安全；字符串一律 UTF-8；结构体带 `struct_size` 首字段，只追加不删字段。事件记录 `az_event_info` 携带 `kind/code/task_id/prompt/done/total/item/message`，`Needs*` 的 `prompt` 仅用于关联，应答一律走 `az_task_answer(kind, payload)`；密码 payload 只在调用内复制进 `SecureBuffer`，事件与错误记录均不含秘密。`az_job_execute` 是 `from_json + start` 的便捷形态；无事件回调时 Gate 以 3 s 超时兜底，避免无人应答的密码/覆盖提问挂死任务。COM 封装（供 `azshext.dll`）只是本 ABI 的薄代理，无逻辑：`include/az/shell/api_host.h` 用 `LoadLibraryW`/`dlopen` 动态解析上表，`include/az/shell/host.h` 把菜单选择编译成 JobSpec（TASK.md T3.3），COM 接口本体属 T6.1/T6.2。设计变更记录见 `changes/t31-c-abi-async/proposal.md` 与 `changes/t33-com-api-host/proposal.md`。

`az_archive_list` / `az_archive_extract` 是 T5.7 追加的两个**只读便利入口**，不承载用户意图：GUI 打开档案后要先把条目列进虚拟列表、拖出时要把选中条目物化到暂存目录，两者都发生在用户点下「压缩/解压」之前，用 JobSpec 表达反而要为一次读操作建任务、带事件流与交互门。它们仍是 azapi 的薄桥：内部 `engine_init` → `io::open_archive` / `extract::run`，与 `-l` 和 `-x` 共用同一条引擎路径；`entry` 回调只在调用内有效、`struct_size` 版本化、名字与口令复制进 `SecureBuffer`，不引入第二套行为。接受正则 `az_entry_info`（`name/size/packed/modified/kind/encrypted`）逐个交付条目，`az_archive_extract` 的 `entries` 列表支持目录名选中整棵子树——与 `extract::Options::selection` 一一对应。`az_archive_meta_read`（T5.12）是同一路径上的第三个只读入口，把 `ArchiveMeta` 一次性复制进 `az_archive_meta`（`format/total_size/packed_size/entry_count/solid/encrypted_names/volumes/truncated/index_rebuilt/comment[256]`，未知量以 -1 表示），供详情面板显示格式、条目数与注释；它不建任务、不扫描条目内容，只读索引与尾部结构。

### 3.3 平台抽象（引擎侧）

zipcore 不直接调 Win32：文件、时间戳、重解析点、CSPRNG、DPAPI 经 `az::pa` 接口注入；macOS/Linux 实现在 M3 补齐，Windows 优先。这是 SRS 表 3-3「平台层」在引擎内部的投影。

## 4 任务调度

- 任务队列：全局单调度器（GUI 内对应「任务中心」数据源），并发上限可配（默认 3，FR-GUI-05 要求 10 并发无相互阻塞——以队列+独立线程组实现，10 个任务允许时分片轮转）。
- 每任务资源账本：预估内存（字典×线程，FR-CMP-02 内存提示）、临时空间预检（SRS §7.4，不足即 `az-space-insufficient` 中止）。
- 后台低优先级（FR-EXT-06）：Win 下任务线程组降 `BELOW_NORMAL`，I/O 走 IOPriorityHint。
- 崩溃恢复（FR-GUI-11）：每个活动任务的 JobSpec 快照在提交时原子写入 `%LOCALAPPDATA%\AuroraZip\journal\<epoch-ms>-<id>.azj`（首行 `AZJ1\t<title>`，随后序列化 JSON），终态或正常关窗即删除；启动首帧扫描残留记录、重建句柄并重新排队（从任务起点重跑，不做字节级断点续传），失败记录直接丢弃。快照不含密码（见 `05-security.md` §4），加密任务恢复后重新提问。

## 5 错误处理架构

- zipcore 内部错误码注册表单源 `az::ErrorCode`（slug 化，如 `format-corrupt`、`path-escape-detected`、`crypto-wrong-password`、`io-disk-full`、`cancel-by-user`），每条携带 `suggestion` 与文档锚点——沿用 aurora「AI 友好错误 + 降级而非中止」原则（aurora:SPECIFICATIONS.md §2）。
- 错误→退出码映射集中在 CLI 一处（表见 `02-cli.md` §5），GUI 错误→文案经 i18n 词条映射，Shell 错误→通知气泡；三处都从同一错误码表派生，禁止各自散落映射。
- 模糊测试基线（NFR-SEC/8.4）：解析器对损坏输入必须返回 `format-corrupt*` 系错误而非崩溃；`Result` 为唯一失败通道，禁用异常跨 ABI 边界。

## 6 日志与诊断

- 引擎日志：分级 + 通道（format/task/crypto），`--log=<file>` 由 CLI 注入文件 sink；GUI 写 `%LOCALAPPDATA%\AuroraZip\logs\`（滚动 5×2 MB）。
- **硬约束**：日志、错误消息、事件流中不得出现密码明文与解密后的敏感内容（FR-SEC-05）；日志器对秘密做**类型化排除**而非字符串打码——接受 `SecureBuffer` 的 `write` 重载 `= delete`（`include/az/logger.h`），`SecureBuffer` 无文本转换，`JobSpec::to_json()` 不输出密码，故"把密码写进日志/JSON"在编译期或序列化面即失败（05-security.md §4）。
- 匿名统计/崩溃上报默认关闭、明示同意（FR-DEP-06），实现为独立 `diagnostics` 模块，可编译期整体移除。

## 7 配置与持久化

| 存储 | 内容 | 载体 |
| --- | --- | --- |
| Preferences | 设置中心键值（主题、语言、默认解压路径、右键菜单定制、线程数、完成后动作） | aurora `Preferences`（JSON 原子写 + 响应式 `watch`，aurora:specification/06-app-platform.md）；便携模式经 `with_location` 指向程序目录（FR-DEP-02/07） |
| journal | 任务快照、崩溃恢复 | 自管 JSON |
| recent | 最近打开档案 | aurora `recent_documents`（应用内 store + OS 投影，FR-GUI-10 可清理） |
| vault(P2) | 密码库 | DPAPI 封装，见 `05-security.md` §6 |

企业策略注入点：`AURORAZIP_OPTIONS` 环境变量（FR-CLI-10）在 CLI 解析前追加注入且优先级低于显式参数；注册表策略键 `HKLM\SOFTWARE\Policies\AuroraZip`（禁用更新、禁用遥测）由 `pa` 读取。

## 8 设计不变量（评审与 CI 守护项）

- **I-1** `src/core/**` 不含任何 `#include "aurora/..."`；由脚本门禁（复用 aurora 分层门禁思路，aurora:ARCHITECTURE.md §2）。
- **I-2** GUI/CLI/Shell 不实现任何压缩逻辑；对 `zipcore` 的调用一律经 `azapi`/JobSpec。
- **I-3** 引擎回调触碰 UI 前必须经 `MainQueue` 回投；UI 线程禁止阻塞在 `az_task` 上（`blocking_wait` 仅限 CLI 入口一处）。
- **I-4** 密码明文只存在于 `SecureBuffer` 类型中（RAII 清零 + 禁拷贝日志，`05-security.md` §4），任何持久化结构序列化时按类型剔除。
- **I-5** 写盘路径必经 `sanitize_path()`（穿越防护单点，`05-security.md` §3）。
- **I-6** 面向用户字符串零 CJK 硬编码字面量（走 `LocalizedString`/词表），镜像 aurora `check_no_cjk_literals` 门禁。

## 9 启动预算分解（NFR-PER）

GUI ≤ 1.5 s：进程加载 ≤ 200 ms（延迟加载 shell32 等）→ aurora 首帧+主题解算 ≤ 400 ms（显式钉 `ThemeStyle::Windows`，避免风格探测；字体子集）→ 上会话状态恢复 ≤ 300 ms（异步）→ 首屏场景（无档案则空态）即可交互；档案列表数据 `Resource` 异步加载，不计入冷启动。CLI ≤ 0.3 s：解析+引擎单例初始化 ≤ 80 ms，其余留给 I/O。
