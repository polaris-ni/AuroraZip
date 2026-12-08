# 提案：冻结 az.jobspec.v1

- 状态：已实施（待评审回填）
- 关联：`codespec/TASK.md` T3.2；`codespec/DESIGN.md` AZ-DES-01；`AGENTS.md` 规则 14
- 日期：2026-12-08

## 1 动机

T3.1 已把 C ABI 接到真实引擎，但 JobSpec 的 JSON 契约只存在于 C++ 结构体和一个手写扁平解析器：
键表没有机器可读定义，解析器对类型错误静默取值（`"level":"5"` 被读成 0、`"solid":1` 被读成 false），
重复键、尾随内容、代理转义也没有拒绝。三端（GUI/CLI/Shell）即将并行编译 JobSpec，若不先冻结契约，
各端会按各自的假设产出不兼容文档。

## 2 变更内容

1. 新增 `codespec/schemas/az.jobspec.v1.schema.json`（JSON Schema draft 2020-12，31 个属性，
   `additionalProperties:false`，必填 `schema`/`action`，明确排除 `password`）。
2. 新增 `codespec/specification/07-jobspec.md`：键表、规范形、四层校验、冻结与 v2 演进规则。
3. `jobspec_from_json()` 转为严格解析：
   - 保留值类型（string/integer/boolean/array/object），逐键 `expect_types` 拒绝隐式转换；
   - 拒绝重复键、顶层对象后的非空白内容、浮点/指数/`null` 等非整数 token；
   - 拒绝数组中的非字符串元素与尾逗号；
   - 字符串拒绝裸控制字符、非四位十六进制 `\u`、代理码位；
   - `schema` 与 `action` 必填；`password` 仍在未知键检查前显式拒绝。
4. `JobSpec::to_json()` 明确为规范形：固定声明顺序、总是输出全部键（含默认值）、永不输出密码；
   文档保证 `from_json(to_json(x)) == x`（密码字段除外）。
5. 新增 `utest_jobspec` 与 `check_jobspec_schema` 门禁：前者跑往返与逐类拒绝，后者核对
   schema / writer / reader 三处键集、顺序与 JSON 类型一致。

## 3 验收判据

- `utest_jobspec` 全绿：默认值规范形、全字段（含非 ASCII 路径与转义注释）往返、缺少/错误 schema、
  缺少 action、未知/重复键、尾随内容、密码键、逐键类型错误、数组元素/尾逗号、字符串转义/控制字符/代理、
  非法枚举、`validate()` 分层。
- `check_jobspec_schema` 输出 `31 keys agree across schema, writer and reader`。
- 全量 `ctest` 47/47 通过（新增 `utest_jobspec` 与 `check_jobspec_schema`）。
- 不改变 T3.1 C ABI 行为；CLI/GUI 现有 `to_json()` 产物继续通过。

## 4 回写落点

- `codespec/schemas/az.jobspec.v1.schema.json`、`codespec/specification/07-jobspec.md`
- `codespec/DESIGN.md` AZ-DES-01 末条、`codespec/TASK.md` T3.2、`codespec/TRACEABILITY.md` FR-CLI-08
- `include/az/jobspec.h`、`src/core/jobspec.cpp`、`tests/utest_jobspec.cpp`、
  `tools/check_jobspec_schema.py`、`CMakeLists.txt`

## 5 边界

- v1 不新增 `solid_block`/`store_mtime`/`follow_links`/`sfx`/`copy` 等尚在后续任务的字段或动作；
  它们进入 v2 时必须同步升级 schema id，旧引擎对未知 id 明确拒绝。
- v1 只做语法/类型/必填/语义四层校验，不校验文件系统存在性；路径解析与空间预检仍属任务执行阶段。
- 机器可读 schema 未接入第三方 `jsonschema` 库（CI 不新增依赖），由门禁做结构一致性检查，
  C++ 解析器承担行为验证。
