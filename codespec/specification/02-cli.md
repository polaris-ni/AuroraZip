# 分册 02 · CLI 设计（aurorazip.exe）

> 覆盖需求：FR-CLI-01…10、SRS §6.1（六条语法规则均为 P0 验收项）、退出码表 6-3。
> 底座：aurora `au::cli` 声明表驱动解析器（aurora:specification/09-cli.md），纯逻辑零 I/O。

---

## 1 总体管道

```text
argv → [注入 AURORAZIP_OPTIONS] → au::cli::parse(CommandSpec) → 规则校验层
     → JobSpec 编译 → az_job_execute → 输出渲染(文本/JSON) + 退出码
```

`CommandSpec.name = "aurorazip"`，无子命令树（动作即选项，见 §2），`validate(spec)` 在 `main` 早期一次性执行；解析结果经**借用声明表**，故声明表为 `static` 全局或改用 `parse_owned`（aurora:specification/09-cli.md 生命周期陷阱）。

## 2 SRS 6.1 规则 → au::cli 能力映射（AZ-CLI-01）

| SRS 规则 | au::cli 原生支持 | 需自研的「规则校验层」 |
| --- | --- | --- |
| 一 · 短/长等价混用 | `OptionSchema{long_name, short_name}` 天然等价 | — |
| 二 · 短指令混合连写，**首位必须是动作** | 短名集群 `-vf` 原生支持 | 集群首位字母必须 ∈ 动作集 {-a,-u,-s,-d,-x,-e,-l,-t,-b,-c,-i,-?}；违例报 `cli-action-required`→退出码 7 |
| 三 · 取值选项位于连写串末尾并紧随其值 | 「集群首个取值短名吞掉余部作值」近似覆盖（`-z5` 可） | 规则要求的是**末位**取值；校验层拒绝 `-z5n` 这类值后跟字母（au::cli 会整段吞并，校验层对吞并余部做字符集复检）；`--level 5` 空格赋值原生支持 |
| 四 · 后出现者为准 + stderr 提示；`--no-` 取反 | 重复出现天然后者覆盖（last-wins）；`--force=false` 式取反原生 | last-wins 时补 stderr 重复告警；`--no-solid` 等布尔长指令在 schema 生成成对 `no_` 项（au::cli 无 `--no-` 前缀语法，需注册别名选项，互斥组 `conflicts_with`） |
| 五 · `--` 边界；位置参数序「档案→输入…」 | `--` 后原样进 `rest()`；`PositionalSchema` 序固定 | `rest()` 回接到输入路径列表 |
| 六 · 未定义指令退出码 7 + 最近似建议 | `unknown-option` 带 `Did you mean` | 把 `cli-*` 错误统一映射退出码 7 |

**动作建模**：动作建模为 `ValueKind::Bool` 的互斥选项组（`group="action"`, `required=true`, `conflicts_with=组内其余`），恰好一条命令一个动作；`matched_command()` 不适用（无子命令）。`-?` 的 `?` 短名与 `--usage` 别名按 schema 直接注册。

**已落地形态（TASK.md T4.1）**：`src/cli/spec.h` 的 `az::cli::command_spec()` 返回进程级静态 `CommandSpec`（解析器按地址借用），`src/cli/spec.cpp` 集中声明 11 个动作互斥组 + `-?/--help` early view（共 12 动作）与表 6-2 全量选项（另含 preset/codepage/progress/log/post-action/extract-mode 与 `--no-solid/--no-recursive`）；`main` 启动期先跑 `au::cli::validate(spec)`。`tests/utest_cli.cpp` 钉住 12 动作、互斥关系、长短名唯一性与 V1.4 冻结位、选项枚举、两个位置槽。

**已落地形态（TASK.md T4.2）**：`src/cli/rules.{h,cpp}` 在 `au::cli::parse` 前处理规则二/三/四——短组首位非动作且混写 → `cli-action-required`；取值短项吞入的余部按类型复检（`-z5n` → `cli-option-invalid`）；单值选项重复出现先归并为末次再解析（au::cli 对 arity=1 的重复在收尾期直接报 `cli-arity-violated`），同时按原始 argv 向 stderr 输出 last-wins 警告；`--no-solid/--no-recursive` 与正向项是声明表互斥对。`--` 之后不归一化，原样进入 `rest()`。

## 3 指令集（表 6-1/6-2 到 OptionSchema 的落地）

- 动作 14 枚与选项逐条对应 `OptionSchema`；取值类（`-f/-z/-j/-o/-p/--volume/…`）`Arity::value()`，`-p[<pwd>]` 建模为 `Arity::optional_value()`——缺值时置 `password_prompt=true` 走交互（不回显，`ReadConsoleW` 逐字符 `*`）。
- 短名冻结基线（SPEC.md V1.4）：`-l`/`-d` 归动作 `--list`/`--delete`（附录 B.2 迁移锚点）；压缩级别短名为 `-z`；字典大小仅长指令 `--dict`。全部占用位登记 `docs/cli-reserved.md`。
- 仅长指令：`--dict / --volume / --overwrite / --keep-old / --skip / --include / --exclude / --codepage / --preset / --extract-mode / --post-action / --stdin / --stdout / --json / --progress / --log / --algorithm / --password-file / --password-prompt / --sfx / --sfx-prompt / --sfx-icon / --scan / --scan-command`（短位保留，SRS 规则六）。
- `--sfx` 只允许 `-a/-u`：任务成功后把 `archive` 换成同名 `.exe`，可带 `--sfx-prompt TEXT` 与 `--sfx-icon PATH`；加密档案拒绝（`--sfx` 不能包装需要密码才能打开的档）。无参数启动且自身 footer 有效时进入自解压，不解析普通命令行。
- `--scan` 只允许 `-x/-e`：解压前调用 `--scan-command` 指定或自动探测的 Defender；非 Clean 结果打印 warning，任务仍继续，全部成功时进程最终退出码为 1（`Warning`）。`--scan-command` 单独出现不触发扫描。
- `--convert` 只允许 1 个位置输入：`azcli --convert out.7z src.zip`，`out.7z` 是 `archive` 输出、`src.zip` 是源；目标格式取 `--format`，缺省按输出扩展名推断，目标已存在或与源同路径直接报 7（`JobspecInvalid`）。`--merge` 接受 1 个首分卷或按序多个分卷：`azcli --merge joined.7z part.7z.001`；两者都可用 `--volume SIZE` 重分卷，源密码仍走 `-p/--password/--password-file`（转换目标恒为明文）。`--convert/--merge` 只有长指令，无短位，登记见 `docs/cli-reserved.md`。
- `docs/cli-reserved.md` 登记全部 23 个已占用短位（含内置 `-V/--version`）与仅长清单；`tools/check_cli_reserved.py` 在 ctest 中解析 `src/cli/spec.cpp` 的声明调用，逐字比对短位、类别与长名，新增/改义未同步文档即变红。
- `--include/--exclude` 可重复：`Arity::value()` + 重复计数 `count()` 收集为数组。

## 4 输入输出通道（FR-CLI-05）

| 能力 | 设计 |
| --- | --- |
| `@listfile` | 位置参数值以 `@` 开头 → 引擎 `fs::ListFile`（UTF-8/16 BOM 自动识别，FR-CMP-11） |
| `--stdin/--stdout` | `-x archive.zip --stdout` 走解压到 stdout（管道 tar/gz 组合）；`-a out.zip --stdin` 从 stdin 读流；与 `--json` 互斥 |
| `--json` | 仅 `-l/-t/-i` 允许（其余报 `cli-option-conflict` 7）；schema `az.list.v1 / az.test.v1 / az.info.v1`，随 FR-CLI-06 版本化 |
| `--progress none|bar` | 默认 tty 检测：非 tty 自动 none（CI 无污染，FR-CLI-07） |
| Unicode | Win 控制台 `SetConsoleOutputCP(CP_UTF8)` + UTF-8 argv 重取（`GetCommandLineW`→自转），中文文件名回显正确（FR-CLI-09） |

**落地形态（T4.5）**：`src/cli/listfiles.cpp` 在 `to_jobspec` 之后、JSON 序列化之前把以 `@` 开头的输入展开一层（列表文件内的 `@` 视为字面路径，避免递归）；`src/cli/stdin_stage.cpp` 把 `--stdin` 分块写入唯一临时文件，`runner` 的 `collect_inputs()` 将该条目重命名为档案主干（`out.zip` → `out`），仅 `-a` 接受且不得再给位置输入。`--stdout` 由 `runner` 的 `run_extract_stdout` 直接流式写标准输出，要求档案恰好一个普通文件条目（单流 gz/zst 或单文件 tar/zip），多条目返回 7；CLI 在任务前把 stdout 切到二进制并抑制 banner 与摘要。`--json` 仅 `-l/-t/-i`，由 `runner` 手写 `az.list.v1` / `az.test.v1` / `az.info.v1`，schema 存于 `codespec/schemas/`，`tools/check_cli_json.py` 逐动作 spawn 校验“stdout 仅一行合法 JSON”。`--progress` 的 `auto` 以 stderr 是否 tty 决定 none/bar；`bar` 是 24 列文本条（100 ms 节流）写 stderr；`--log` 与进度共用 `az_event_cb`，`az_task_start` 已把引擎 `EventStream` 桥接回 C 回调，事件逐条落 logger。

**落地形态（T4.6）**：Windows 入口先把控制台输入/输出代码页置为 65001，再由 `GetCommandLineW` + `CommandLineToArgvW` 重取命令行并逐参数转 UTF-8，CRT 给出的 ACP argv 只作为解析失败时的回退。引擎侧所有 `fopen` 统一走 `io::fopen_utf8`（UTF-8→宽字符、长路径前缀），覆盖 zip/7z/tar/单流读写器、更新探测与原子替换、日志追加和列表文件；7z SDK 读侧改用 `InFile_OpenW`；目录枚举的根、基准目录、链接判据与条目名也全部改走 `io::to_path`/`io::to_utf8`，条目名分隔符归一为 `/`。`tools/check_cli_unicode.py` 以 CP936 不可表示的 emoji+CJK 文件名对 zip/7z/tar 做建包、JSON 列名、文本回显和 `-e` 解包往返。

## 5 退出码与错误映射（FR-CLI-03 / 表 6-3）

| 退出码 | 触发源 |
| --- | --- |
| 0 | 成功（含非阻断提示） |
| 1 | 警告级完成：部分跳过/需交互而未得应答/恢复性解压产出部分结果 |
| 2 | 引擎致命错误（`format-corrupt-fatal`、`io-*`）|
| 7 | `cli-*` 全部、JobSpec 校验失败、动作冲突 |
| 8 | 预检/运行时 OOM（`az-oom`，字典×线程超配在预扫描即拒并建议 `-j/-d` 下调） |
| 255 | 用户取消（Ctrl+C / `NeedsOverwrite` 应答 abort） |

映射表单源 `include/az/exit_map.h`，CI 断言用例对每码构造触发场景（8.1 节 RTM）。

**已落地形态（TASK.md T4.3，T2.5 追加 `risky-entry`）**：表落在 `include/az/exit_map.h` + `src/core/exit_map.cpp`（`exit_for(AzErrorCode)` / `exit_name(AzExit)`），`src/core/task/runner.cpp` 不再自带映射。分类：CLI/JobSpec 四码 → 7；`FormatCorruptPartial`、`CryptoWeak` 与 `RiskyEntry` → 1；`OutOfMemory` → 8；`CancelledByUser` → 255；其余致命 → 2。`RiskyEntry` 追加在 `CancelledByUser` 之后（既有枚举值不移位），解压扫描命中只告警不拦截（05 §5）。`utest_exit` 遍历全部 20 个错误码，并以预取消任务（255）与缺失档案（2）做真实触发；0/1/7 由 CLI 冒烟实测，8 由映射单测固定。

## 6 密码传递（FR-CLI-04）

优先级 `--password-file` > `-p<pwd>` / `--password <pwd>`（进程列表与命令行历史泄露，文档+stderr 一次性 WARN 明示）> 交互提示（裸 `-p` 或 `--password-prompt`）。`--password-file` 读入即 `SecureBuffer` 装载（上限 64 KiB、只剥离一个末尾 CRLF/LF、临时字符串读完清零），三种途径最终都归一为 `shared_ptr<SecureBuffer>`（分册 05 §4），保证与 GUI 同一密码生命周期策略；密码不进入 JobSpec JSON，经 `az_job_set_password` 在 ready 句柄上附加，start 后拒绝。

**落地形态（T4.4）**：`src/cli/credentials.{h,cpp}` 负责文件读取与无回显提示（Windows `ReadConsoleW` + `ENABLE_ECHO_INPUT`，POSIX `termios` 关 `ECHO`，stdin 重定向回退 `getline`）；声明表 `--password/-p` 为 exactly_one，`--password-prompt` 仅长；规则层把裸 `-p`（独立 token 或短组末位、无 attached 值）改写为 `--password-prompt`，因此裸 `-p` 永不吞下一个 token。`src/cli/main.cpp` 的 `acquire_password` 按上述优先级取值，`real_main` 走 `az_job_from_json → az_job_set_password → az_task_start → az_task_wait`。

## 7 AURORAZIP_OPTIONS（FR-CLI-10，P2）

解析前置注入：环境值按 shell 式分词后**插入在 argv[0] 与真实用户参数之间**（用户显式参数始终靠后 → last-wins，满足「不与用户显式参数冲突」）；动作类、位置参数、`--`、`--help/--version` 在环境值中出现则拒绝（`cli-option-conflict`→7），取值须符合 §6.1 语法，引号未闭合或尾反斜杠同样报 7。

**落地形态（T4.8）**：`src/cli/env_options.{h,cpp}` 提供词法切分（空白分隔、单引号字面、双引号内 `\"`/`\\`、引号外反斜杠转义、保留空引号 token）与策略护栏（按 `src/cli/spec.cpp` 的 OptionSchema 识别动作短/长名并拒绝，按 arity 跳过选项值以免把值误判为位置参数）。`src/cli/main.cpp` 在规则二层之前读取 `AURORAZIP_OPTIONS`，把 token 插入 `argv[0]` 之后、用户参数之前；因此 `--level 1` 显式值压过策略 `--level 9`，而未显式给出的策略项（如 `--json`）生效。`tools/check_cli_env.py` 验证“策略默认生效 / 显式覆盖字节一致 / 动作/位置/`--`/坏引号一律 7”，并接入 ctest。

## 8 GUI 一致性（FR-CLI-08）

- CLI 不直接调引擎内部函数，唯一路径 `JobSpec → az_job_execute`（I-2）；GUI 向导「复制等价 CLI 命令」按钮由同一 JobSpec 反向渲染（JobSpec→argv 序列化器，也用于 `--log` 头部落档与任务详情展示）。
- 一致性回归：每条 CLI 用例跑两遍（CLI / 等价 JobSpec 经测试宿主模拟 GUI 提交），比对输出档案 SHA-256 与退出码；用例集即 RTM 中 FR-CLI-08 行。

**落地形态（T4.9）**：`tools/check_cli_consistency.py` 把同一输入跑两遍——第一遍 spawn `aurorazip -a cli.zip payload.txt`（格式按扩展名推断），第二遍用 `ctypes` 加载 `azapi.dll` 调 `az_job_execute`，传入 GUI 同款 `az.jobspec.v1`（`action=add`、`archive=gui.zip`、`inputs=[payload.txt]`、`format=zip`）；两次都成功后比对两个档案的 SHA-256。该门禁覆盖 JobSpec 默认值、格式推断与 writer 路径三处漂移，已接入 ctest `check_cli_consistency`；扩展为多动作矩阵属 T8。

## 9 帮助与补全

`--help` 由 `help_text(spec, {})` 派生（两列分块 + `[default:]`）；不内置 shell 补全（au::cli 非目标）；附录 B.2 迁移映射表以 `aurorazip --help migrate` 静态词条呈现。
