# 第三方组件许可登记（AGENTS.md 规则 13 / SRS 表 3-4）

> 本表由 cmake/AddThirdParty.cmake 的实际接入内容生成，版本号随拉取配置更新。
> SBOM 由 CI 自动汇总（codespec/specification/04 §6.5）；此处登记人工审阅结论。

| 组件 | 版本 | 引入方式 | 许可 | 用途 | 边界结论 |
| --- | --- | --- | --- | --- | --- |
| zlib | 复用 aurora 树（1.3.x） | 目标 `zlibstatic` 直接链接 | Zlib | deflate 单流编解码与 zip 容器 Deflate 条目（method 8） | 非 aurora 头文件，仅链接静态库；不违反引擎边界 I-1 |
| bzip2 | 1.0.8 | 官方源码包，自编译 7 个参考 .c | bzip2-1.0.6 风格（自由软件，含专利过期声明） | bz2 单流编解码与 zip 容器 BZip2 条目（method 12） | 同上；`libbz2` 接口全部来自 `bzlib.h` |
| zstd | 1.5.6 | GitHub 源码，`build/cmake` 静态目标 | BSD-3（lib）+ GPLv2（extra）双许可，产品取 BSD | zst 编解码 | 仅链接 `lib` 目录产物，未使用 extra 下 GPLv2 代码（需法务复核） |
| lz4 | 1.10.0 | GitHub 源码，`build/cmake` 静态目标 | BSD-2 | lz4 frame 编解码 | 仅链接 `lib` 目录 |
| liblzma (xz-utils) | 5.8.3 | GitHub 源码，上游 CMake 静态目标（禁工具/测试/文档） | liblzma 0BSD（公共域授予）；CLI 工具为 GPL 且未编译 | xz 容器编解码（T1.5） | 仅链接 `liblzma` 目标；版本下限 5.4.7（规避 5.6.0/5.6.1 后门事件），随 xz-utils 安全通告升级需复核 |
| 7z SDK | 26.06 | GitHub 源码（ip7z/7zip），自编译 34 个 `C/*.c`（7 编解码 + 容器解析/解码 + 工业原语） | 编译文件逐头部标注 **Public domain**（Igor Pavlov）；其余文件为 GNU LGPL | LZMA1 单流（`.lzma` / FORMAT_ALONE）、7z 容器读写与 Copy/LZMA/LZMA2/PPMD/BCJ2 codec、zip AE 的 AES/SHA-1 分组原语（`Aes.c`/`AesOpt.c`，2024-03-01 版头部标注 Public domain） | Z7_ST=1 单线程编译，未纳入 Rar* 解码等 LGPL 文件；unRAR 只读约束在 format 注册表落实。7z 容器头由本项目自持，SDK 仅提供 codec 原语。`Z7_PPMD_SUPPORT=1` 仅打开已有 public-domain PPMD 解码路径。AES 文件已随 T2.1 第一批接入并逐文件复核头部许可（AGENTS.md 规则 13）；模式/KDF/AE 帧格式为产品代码，不依赖 SDK 的容器层 |
| unRAR | 7.1.6 | rarlab 官方源码包（SHA-256 固定），自编译解码对象集 + `dll.cpp`（`RARDLL/SILENT/RAR_SMP`，Windows 加 `_WIN_ALL`） | unRAR 自由许可（仅解压用途；禁止用其源码构建 RAR 压缩器；二进制须随附许可文本） | RAR4/RAR5 只读解压（T1.7） | 法务已复核（2026-12）后启用；只编译解码半部，注册表无 RAR writer（规则 7）；抽取只落任务临时目录并强制 `payload.bin` 名，条目名不经 unRAR 拼路径（I-5） |
| brotli | 计划接入（T1.4） | — | MIT | 单流 br 编解码 | 未接入前不注册 backend |

## 规则要点

- 需要给上述组件打补丁时，一律写入 `third_party/overlay/<pkg>/`，不直接改上游源码（AGENTS.md 规则 13）。
- 许可文本随包分发：安装目录 `legal/`，由 packaging 步骤从各组件 `LICENSE` / `LICENSE.txt` 拷入。
- 任何许可版本变更（尤其 zstd 双许可与 LGPL 边界）须法务复核通过后方可合入。
- `aurora_z.lib` 由 aurora 源码树生成，归属 aurora 的 SBOM，不在本表重复计数。
