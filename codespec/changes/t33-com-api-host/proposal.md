# 提案：T3.3 COM 侧动态 ABI 薄封装

- 状态：已实施（待评审回填）
- 关联：`codespec/TASK.md` T3.3；`codespec/specification/04-shell-platform.md` §1；`AGENTS.md` 规则 14
- 日期：2026-12-08

## 1 动机

04 §1 要求 `azshext.dll` 进程内**不静态链引擎**，只用 `LoadLibrary("azapi.dll")` 取 C ABI；
但仓库里的 `az_shell` 仍是静态库并直接 `target_link_libraries(az_shell PUBLIC az_api)`，没有任何
动态解析器，T6.1/T6.2 的 COM 类一旦接线就会把 `az_core` 拖进 explorer.exe。另外菜单动作编译逻辑
只有 `.cpp` 内定义，没有头文件，无法被 COM 类和单测共用。

同时 C ABI 只有静态库 `az_api`，没有可加载的 `azapi.dll` 目标，04 的加载契约无法演练。

## 2 变更内容

1. 新增 `include/az/shell/host.h`：`MenuCommand`、`build_job`、`hands_off_to_gui` 的公共声明；
   `src/shell/shell_host.cpp` 只保留纯函数实现。
2. 新增 `include/az/shell/api_host.h` + `src/shell/api_host.cpp`：`ApiHost` 用
   `LoadLibraryW`（UTF-8 路径转宽字符）/`dlopen` 显式加载模块，逐个 `GetProcAddress`/`dlsym`
   解析 13 个导出：version、jobspec_schema、validate、from_json、execute、start、wait、status、
   id、cancel、answer、free、last_error；`unload()`/析构释放，未加载时安全返回默认状态。
3. CMake 新增共享目标 `azapi`（同一 `src/api/az_api.cpp`，`AZ_API_SHARED`/`AZ_API_BUILDING`
   触发 `__declspec(dllexport)`）；保留静态 `az_api` 给 CLI/GUI/单测。`az_shell` 改为只含
   `shell_host.cpp` + `api_host.cpp`，不再链 `az_api`（只传播 `${CMAKE_DL_LIBS}`）。
4. 新增 `tests/utest_shell.cpp`：菜单表（7 动作、提取取首路径、500 项）、真实加载
   `azapi.dll`、校验/执行/等待/释放、卸载后重载。

## 3 验收判据

- `utest_shell` 全绿：`build_job` 对 7 个菜单项的动作/模式/输入集合正确；`ApiHost` 能加载
  同目录 `azapi.dll`，`version` 含 `zipcore`，`jobspec_schema` 等于 `az.jobspec.v1`，
  有效 add JobSpec 经 DLL 执行并写出档案，无效文档返回 `AZ_COMMAND_LINE`，卸载后重载成功。
- 全量 `ctest` 48/48 通过。
- `az_shell` 链接闭包不含 `az_core`/`az_api`（目标只传播 `${CMAKE_DL_LIBS}`）；COM 接口本体
  仍不在本项范围。

## 4 回写落点

- `codespec/specification/04-shell-platform.md` §1、`codespec/ARCHITECTURE.md` §3.2
- `codespec/TASK.md` T3.3、`codespec/TRACEABILITY.md` FR-SHL-03
- `include/az/shell/host.h`、`include/az/shell/api_host.h`、`src/shell/shell_host.cpp`、
  `src/shell/api_host.cpp`、`tests/utest_shell.cpp`、`CMakeLists.txt`

## 5 边界

- 本项不做 COM 接口（IContextMenu3 / IExplorerCommand / IDropTarget / IPreviewHandler）、
  不做 CLSID/注册表、不做托盘进度；这些属 T6.1/T6.2/T6.3。
- `ApiHost` 的模块路径不搜索 PATH；COM 注册后由 DLL 所在目录/安装器决定，测试直接给绝对路径。
- 非 Windows 用 `dlopen` 编译路径，但本期只在 Windows 实机验证；macOS/Linux 打包属 M3。
