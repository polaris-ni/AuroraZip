# 提案：T3.1 C ABI 异步任务句柄

- 状态：已实施（待评审回填）
- 关联：`codespec/TASK.md` T3.1；`codespec/ARCHITECTURE.md` §3.2；`AGENTS.md` 规则 14
- 日期：2026-12-08

## 1 动机

原设计 §3.2 只给出 `az_job_execute` / `az_task_cancel` / `az_task_answer` 三个函数，没有「先编译、后启动」的句柄生命周期、等待/查询接口和可回答的 prompt id。CLI 与 GUI 若各自轮询或直接调用引擎内部函数，会破坏不变量 I-2（一切意图经 JobSpec 和 C ABI）。同时 `jobspec_run` 仍是 skeleton，`az_job_execute` 永远返回 `Fatal`，前端拿不到任何真实结果。

## 2 变更内容

1. 句柄为单次使用的不透明 `az_task`，生命周期固定为
   `az_job_from_json`（ready）→ `az_task_start`（running）→ 事件/`az_task_wait` → `az_task_free`；
   `az_job_execute` 保留为「编译 + 启动」一步式便捷入口。
2. 新增 `az_task_wait(timeout_ms)`、`az_task_status`、`az_task_id`、`az_task_start`、`az_task_free`；
   `AZ_PENDING=3`、`AZ_TIMEOUT=4`，取消仍为 `AZ_CANCELLED=255`。
3. 新增 `az_jobspec_schema()`；`az_job_validate` / `az_job_from_json` 复用同一解析与校验路径。
4. 事件记录扩展为 `az_event_info`（`struct_size` 首字段、`prompt` id、进度、UTF-8 item/message），
   `az_task_answer(kind, payload)` 按 `prompt` 无关的「当前挂起提问」应答；密码只经该 payload 复制进 `SecureBuffer`。
5. 实现层新增 `az::task::run(JobSpec, Hooks, Report)`（`include/az/task.h`），把 add/update/sync/delete、
   extract、list、test、info、checksum、benchmark 分发到既有引擎；`jobspec_run` 的 skeleton 定义删除。
6. `io::open_archive` 增加可选 `PasswordRef`，使 7z 头部加密/内容加密档可由统一入口打开；extract/integrity 透传密码。
7. CLI/GUI 改为 `az_job_execute` + `az_task_wait` + `az_task_free`，不再假设 `az_job_execute` 同步返回终态。

## 3 验收判据

- `utest_api` 覆盖：版本/schema、非法 JSON、句柄 ready/pending/id、start 前 wait 与 answer 拒绝、cancel 后
  `AZ_CANCELLED`、add→list 真实执行、Started/Finished 事件各一次、非法 execute 返回 NULL + `AZ_COMMAND_LINE`。
- 全量 `ctest` 45/45 通过；CLI 冒烟 `-a/-l/-t/-i/-c/-x` 全部退出 0。
- 无回调时 Gate 以 3 s 超时兜底，避免 CLI 因密码/覆盖提问永久挂起；有回调时由宿主 `az_task_answer` 应答。
- 公共头只暴露 C 类型与不透明句柄，无 C++ 类型、无异常跨边界。

## 4 回写落点

- `codespec/ARCHITECTURE.md` §3.2：替换为实际 ABI 声明与生命周期说明。
- `codespec/TASK.md` T3.1 勾选。
- `codespec/TRACEABILITY.md`：FR-CLI-08 与 FR-GUI-05 行补 C ABI 验证要点。
- `include/az/az_api.h`、`src/api/az_api.cpp`、`include/az/task.h`、`src/core/task/runner.cpp`。

## 5 边界与后续

- `update::Request` 尚无 password/control/events：加密源档的 add/update/sync/delete 与取消、进度暂不生效。
- `List/Info/Checksum` 无检查点，取消需在动作之间生效；`ExtractFlat` 由 action 强制 Flat。
- 句柄级 TOCTOU 加固（`O_NOFOLLOW`/`FILE_FLAG_OPEN_REPARSE_POINT`）仍在 `05-security.md` §3 后续项。
- 任务取消后句柄不自动释放，宿主必须 `az_task_free`；文档已写明「单次使用」。
