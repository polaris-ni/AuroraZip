# 07 JobSpec v1（冻结）

> 关联：DESIGN AZ-DES-01、ARCHITECTURE §3.2、TASK T3.2；机器可读定义见
> [`../schemas/az.jobspec.v1.schema.json`](../schemas/az.jobspec.v1.schema.json)。
> 状态：已冻结（2026-12-08）。本文与 schema 文件、`JobSpec::to_json()` 三者必须同步修改。

## 1 定位

`az.jobspec.v1` 是 GUI / CLI / Shell 交给引擎的唯一任务文档。三端各自把用户意图编译成同一结构，
再经 `az_job_from_json` / `az_job_validate` / `az_job_execute` 进入引擎；引擎不从命令行或 UI 直接取参数
（不变量 I-2）。JSON 只承载任务参数，不承载密码（05 §4，不变量 I-4）。

## 2 文档形状

- 顶层是一个对象；不允许嵌套对象、注释、尾逗号。
- 字符串一律 UTF-8。允许 `\" \\ \/ \b \f \n \r \t` 与 `\uXXXX`；`\u` 只接受 BMP 非代理码位。
  代理对不是本协议的必答能力，含代理转义的文档按 `jobspec-invalid` 拒绝。
- 整数仅接受可选负号加十进制数字；浮点、指数、`NaN`、`true/false` 以外的裸标识符一律拒绝。
- 数组只接受字符串元素，不接受嵌套数组或对象。
- `schema` 与 `action` 必填。其余键可省略，省略时取 `JobSpec` 的默认值（与 schema 的 `default` 一致）。
- 未知键拒绝；重复键拒绝；顶层对象结束后的非空白内容拒绝。
- 键 `password` 在通用未知键检查之前显式拒绝，错误信息说明秘密只能走 `SecureBuffer` / `azapi` 通道。
- `to_json()` 的输出是**规范形**：键顺序固定为声明顺序，总是输出全部键（含默认值），不输出密码。
  `jobspec_from_json(jobspec_to_json(spec)) == spec` 是冻结判据（密码字段除外）。

## 3 键表

| 键 | 类型 | 默认 | 语义 |
| --- | --- | --- | --- |
| `schema` | string const | 必填 | 固定 `az.jobspec.v1` |
| `action` | enum | 必填 | add/update/sync/delete/extract/extract-flat/list/test/benchmark/checksum/info |
| `archive` | string | `""` | 目标档案；仅 benchmark 允许空 |
| `inputs` | string[] | `[]` | 路径、通配或已展开的 `@listfile` 项 |
| `format` | string | `""` | 容器 slug；空=按扩展名推断 |
| `level` | integer 0..9 | `5` | 压缩级别 |
| `preset` | enum | `""` | `""/fast/normal/max`；非空时优先于 level 的命名档 |
| `threads` | integer ≥0 | `0` | 0=全部物理核 |
| `dict` | string | `""` | 字典尺寸，如 `16m`、`1g` |
| `out` | string | `""` | 解压输出目录 |
| `solid` | boolean | `false` | 容器支持时共用一个压缩块 |
| `recursive` | boolean | `false` | 递归目录输入 |
| `yes` | boolean | `false` | 交互提问取安全默认 |
| `quiet` | boolean | `false` | 抑制非错误输出 |
| `verbose` | integer ≥0 | `0` | `-v` 次数 |
| `overwrite` | enum | `ask` | ask/skip/overwrite/keep-old/keep-newer |
| `extract_mode` | enum | `smart` | smart/here/named-dir/flat |
| `include` | string[] | `[]` | 包含通配 |
| `exclude` | string[] | `[]` | 排除通配 |
| `volume` | string | `""` | 分卷尺寸；空=不分卷 |
| `algorithm` | enum | `sha256` | crc32/crc64/md5/sha1/sha256/blake2sp |
| `codepage` | string | `""` | 显式代码页，如 `936` |
| `password_prompt` | boolean | `false` | 交互取密码；秘密本身不入文档 |
| `password_file` | string | `""` | 密码文件路径 |
| `stdin` | boolean | `false` | 标准输入通道 |
| `stdout` | boolean | `false` | 标准输出通道 |
| `json` | boolean | `false` | list/test/info 的机器输出 |
| `progress` | enum | `auto` | auto/none/bar |
| `log` | string | `""` | 日志文件 |
| `comment` | string | `""` | 档案注释槽 |
| `post_action` | enum | `none` | none/shutdown/sleep/exit |

## 4 校验分层

1. **语法层**（`FlatObject`）：对象/字符串/数组/整数/布尔、转义、重复键、尾随内容。
2. **类型层**（`expect_types`）：每个出现的键必须是 schema 声明的 JSON 类型；不做隐式转换。
3. **必填层**：`schema` 与 `action` 必须存在；`schema` 值必须精确匹配。
4. **语义层**（`JobSpec::validate()`）：级别范围、档案/输入依赖、枚举值、格式 writer/reader 能力、
   stdin/stdout 互斥等。

任何一层失败都返回 `AzErrorCode::JobspecInvalid`，CLI 映到退出码 7；C ABI 映到 `AZ_COMMAND_LINE`。

## 5 冻结与演进

- v1 内**只允许**修正文档错误或补充测试，不允许增删键、改类型、改默认、改枚举值。
- 新字段（例如 `solid_block`、`store_mtime`、`follow_links`、`sfx`）一律进入 `az.jobspec.v2` 或
  `v1.n` 的新 schema id；旧引擎对未知 schema 明确拒绝，不做“猜一个子集继续跑”。
- 新增动作同样升级 schema id；`action` 枚举不向后追加。
- 变更流程：`codespec/changes/<name>/proposal.md` → 评审 → 更新本文件、schema、`to_json()`、
  `jobspec_from_json()`、`utest_jobspec` 与 TRACEABILITY 行同一批提交。

## 6 验证

- `tests/utest_jobspec.cpp`：默认值、全字段规范形、逐键类型错误、未知/重复键、缺少 schema/action、
  schema 不匹配、密码键、数组元素类型、转义/控制字符/代理、尾随内容、非法整数 token、
  枚举非法值、`from_json(to_json(x)) == x`（含非 ASCII 路径）。
- `tests/utest_api.cpp`：引擎产出的文档通过 `az_job_validate`，非法文档返回 `AZ_COMMAND_LINE`。
- 机器可读 schema 与本文键表逐项对齐；schema 文件本身作为契约随仓库分发。
