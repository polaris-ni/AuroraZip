# 提案：格式转换与分卷合并（JobSpec v2）

- 状态：提案（未实施，待评审）
- 关联：`codespec/TASK.md` T9.2；`SPEC.md` FR-TOOL-05 / FR-TOOL-06；`codespec/specification/01-zipcore.md` §10；`AGENTS.md` 规则 14
- 日期：2026-12-12

## 1 动机

FR-TOOL-05（格式转换）与 FR-TOOL-06（分卷合并）目前只有底层素材：reader/writer 注册表、`io::VolumeReader`/`join()`/`split()` 都已落地，但没有一个用户意图的编译目标。若 GUI 与 CLI 各自拼「先解压再压缩」或「先 join 再 open」，就会出现绕过 `az_job_execute` 的第二条执行路径（违反 I-2），也拿不到统一的取消、临时空间、原子写回和错误码。

本提案只定义入口与语义，不在本轮改代码；评审通过后按 §6 的顺序落地。

## 2 变更内容

### 2.1 JobSpec v2：只加动作，不加键

`convert` 与 `merge` 复用 v1 已有字段，**不新增 JSON 键**，因此 C ABI 的 `struct_size` 不变，只需在 `AzAction` 枚举尾部追加两个值（`AZ_ACTION_CONVERT`、`AZ_ACTION_MERGE`），既有枚举值与错误码不动。

| 动作 | `archive` | `inputs` | `format` | `volume` | 其它 |
|:---|:---|:---|:---|:---|:---|
| `convert` | 目标档案（输出） | 恰好 1 个源档案 | 目标格式；空则按目标扩展名推断 | 忽略 | `level/preset/threads/dict/solid/comment` 作用于 writer |
| `merge` | 目标档案（输出） | ≥ 2 个分卷，或首卷 `.001` 一个入口 | 忽略（保持源格式） | 空 = 合并为单档；非空 = 合并后按该大小重切分 | `level` 等重压参数忽略（不重压） |

- `convert` 的 `archive` 与 `Add` 一样是输出，`inputs[0]` 是唯一源；CLI 形态为 `aurorazip --convert out.7z in.zip`，与 `-a out.zip in/` 的位置语义一致。
- `merge` 的 `archive` 是输出，`inputs` 是按卷序排列的输入；允许只给首卷让 `io::discover()` 补全，也允许显式列全（用于校验调用方顺序）。
- `volume` 字段在 v1 已存在（`--volume`），本提案只把它接到 merge 的重切分与 convert 的可选分卷输出；不改变它在 Add 时的含义。
- `to_json()`：v1 动作继续输出 `az.jobspec.v1`；`convert`/`merge` 输出 `az.jobspec.v2`，两版键集完全相同、仅 `action` 枚举扩展。`jobspec_from_json()` 同时接受 `v1` 与 `v2`，对未知 `schema` 继续拒绝。
- 新增 `codespec/schemas/az.jobspec.v2.schema.json`；`check_jobspec_schema` 同时校验两版的键集、顺序与枚举。

### 2.2 引擎语义

**convert**

1. `open_reader()` 打开源档（分卷先 `discover`+`join` 到任务临时目录，与解压同一条路径），`create_writer()` 建目标 writer；两者都只经注册表，RAR/ZipCrypto 等无 writer 的目标在创建期如实 `format-unsupported`。
2. 逐条目 `open_entry()` → `ByteReader` 适配 → `writer.add()`，保留名字、目录类型、mtime 与条目顺序；不展开目录、不重命名、不应用解压路径布局（转换不是解压）。
3. 单条目流式搬运，内存上界为一个读块；solid 源按索引顺序读，随机访问仍是 O(N)，文档如实标注，不在 P2 引入索引缓存。
4. 目标先写同目录临时档，全部条目 `finish()` 且 writer 关闭成功后再原子替换；失败/取消删除临时档，源档字节不动。目标已存在时返回 `JobspecInvalid`，不静默覆盖（GUI 负责让用户换名）。
5. 密码：`password_prompt`/`password_file` 只作为**源档解密**通道（与 `-x` 同义）；P2 目标是明文档，不提供目标加密。目标为需要密码的格式时按 `option-unsupported-for-format` 拒绝，不把源密码误用到目标上。加密源→加密目标留到 v2.1，届时新增独立的 `target_password_*` 键。

**merge**

1. `inputs` 为空或只有一卷时 `JobspecInvalid`；显式多卷必须连续且首卷可识别，缺卷报 `io-volume-missing`（沿用 T1.13 错误）。
2. 无 `volume`：按卷序把字节流原样写入临时目标，校验总长度与 `discover()` 的预期一致，再做一次容器可打开性检查（`open_reader()` 成功即可，不逐条解码），通过后原子替换。此路径不重压，输出与源逻辑流逐字节相同。
3. 有 `volume`：先得到单逻辑流，再用 `io::split()` 按新大小重切；输出命名沿用 `name.001…`，旧尾片先清理（`split()` 现有行为）。重切只改变外层切分，不改变容器字节。
4. 输出不得等于任一输入；同目录临时文件 + 原子替换，取消/失败不留半成品。

### 2.3 CLI

- 新增长动作 `--convert`、`--merge`，短字母位一律不占（SRS 6.1 规则六：已发布短指令永不变更语义）。
- `--convert` 只允许 `-a` 位置的输出档 + 一个输入档；`--format` 可显式指定目标格式，缺省按输出扩展名推断；`-p/--password*` 只解源档。
- `--merge` 接受 `-o/--out` 之外的现有输出位置语义：第一个位置参数是输出档，其余是卷；`--volume` 触发重切分。
- 两者都禁止 `--sfx`、`--scan`、`-e/-x` 等互斥动作；`--json` 输出沿用现有事件/结果 schema。

### 2.4 GUI

- 工具菜单新增「转换格式…」「合并分卷…」两个入口；对话框只收集源、目标、格式/卷大小，编译成 JobSpec 后走 `request_task`，不直接触碰 `az::format`。
- 转换对话框在目标已存在时要求改名；合并对话框接受首卷或卷列表，缺卷在提交前用 `io::discover()` 预检并就地提示。
- 进度/取消/错误汇总复用任务中心，不新增并行状态机。

## 3 验收判据

- `utest_jobspec`：v1 规范形逐字节不变；v2 的 `convert`/`merge` 往返；`v1` 引擎拒绝 v2 schema；未知 schema/动作仍拒绝；`merge` 少于两卷、`convert` 输入数不为 1 在 `validate()` 层拒绝。
- `check_jobspec_schema`：v1/v2 两份 schema 与 writer/reader 的键集、顺序、枚举一致；v2 仅多两个 action 值。
- `utest_convert`：zip→7z、7z→zip、tar→zip 三组往返，名字/目录/mtime/载荷逐字节一致；目标已存在、RAR 目标、加密源无密码、取消四类拒绝路径；失败后源档与目标目录无半成品。
- `utest_merge`：`.001` 单入口与显式多卷两种输入；缺中间卷、卷序颠倒、输出等于输入三类拒绝；无 `volume` 时输出与源逻辑流逐字节一致；有 `volume` 时重切后 `VolumeReader` 可还原同一逻辑流。
- CLI：`--convert`/`--merge` 的退出码、`--json` 输出与 JobSpec 反显各一组；`check_cli_json`/`check_cli_consistency` 扩展覆盖。
- 全量 `ctest` 全绿；`check_abi_compat` 证明 `AzAction` 追加不改变既有值、`struct_size` 不变。

## 4 回写落点

- `codespec/schemas/az.jobspec.v2.schema.json`、`codespec/specification/07-jobspec.md`（v2 动作表与迁移规则）
- `codespec/specification/01-zipcore.md` §10（FR-TOOL-05/06 落地形态）、`02-cli.md`（长动作与互斥）、`03-gui.md`（工具菜单入口）
- `codespec/TRACEABILITY.md` FR-TOOL-05/FR-TOOL-06 行、`codespec/TASK.md` T9.2
- `include/az/jobspec.h`、`src/core/jobspec.cpp`、`src/core/task/{convert,merge}.cpp`、`src/cli/spec.cpp`、`src/cli/main.cpp`、`src/gui/main.cpp`、`tests/utest_{jobspec,convert,merge}.cpp`、`tools/check_jobspec_schema.py`

## 5 边界与风险

- P2 只保名字、目录、mtime；ACL、xattr、符号链接、硬链接不跨格式搬运（与当前 writer 能力一致），文档明确写「不承诺元数据全保真」。
- 不实现 RAR/ZipCrypto 创建；不实现加密源→加密目标；不实现跨格式的 solid 保真（目标 writer 按自己的 solid 策略重排）。
- 临时空间约为「源逻辑流 + 目标档」；`ensure_space()` 需按两者之和预检，失败在任务开始前报，不写到一半才失败。
- 分卷重切只支持现有 `VolumeReader` 认得的命名模板；`.z01` 多盘 zip 仍按 T1.13 的 `format-unsupported` 拒绝，不冒充支持。
- 转换是重压，CPU/时间与直接解压再压缩相同；不承诺加速，只承诺单入口、可取消、原子写回。

## 6 实施顺序（评审通过后）

1. v2 schema + `AzAction` 追加 + 严格 reader/writer + `utest_jobspec`/schema 门禁。
2. `convert` 引擎与 `utest_convert`（先 zip↔7z，再 tar）。
3. `merge` 引擎与 `utest_merge`（先无重切，再有 `volume`）。
4. CLI 长动作 + JSON/一致性门禁；GUI 两个对话框。
5. 文档回填、全量 ctest、提交。
