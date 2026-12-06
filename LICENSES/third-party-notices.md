# 第三方组件许可登记（AGENTS.md 规则 13 / SRS 表 3-4）

> 本表由 cmake/AddThirdParty.cmake 的实际接入内容生成，版本号随拉取配置更新。
> SBOM 由 CI 自动汇总（codespec/specification/04 §6.5）；此处登记人工审阅结论。

| 组件 | 版本 | 引入方式 | 许可 | 用途 | 边界结论 |
| --- | --- | --- | --- | --- | --- |
| zlib | 复用 aurora 树（1.3.x） | 目标 `zlibstatic` 直接链接 | Zlib | deflate 单流编解码（zip/gzip 内核） | 非 aurora 头文件，仅链接静态库；不违反引擎边界 I-1 |
| bzip2 | 1.0.8 | 官方源码包，自编译 7 个参考 .c | bzip2-1.0.6 风格（自由软件，含专利过期声明） | bz2 编解码 | 同上；`libbz2` 接口全部来自 `bzlib.h` |
| zstd | 1.5.6 | GitHub 源码，`build/cmake` 静态目标 | BSD-3（lib）+ GPLv2（extra）双许可，产品取 BSD | zst 编解码 | 仅链接 `lib` 目录产物，未使用 extra 下 GPLv2 代码（需法务复核） |
| lz4 | 1.10.0 | GitHub 源码，`build/cmake` 静态目标 | BSD-2 | lz4 frame 编解码 | 仅链接 `lib` 目录 |
| 7z SDK | 计划接入（T1.3） | — | LGPL-2.1 + unRAR 附加条款 | LZMA/LZMA2 容器级算法 | 未接入前不注册 backend；unRAR 只读约束在 format 注册表落实 |
| brotli | 计划接入（T1.4） | — | MIT | 单流 br 编解码 | 未接入前不注册 backend |

## 规则要点

- 需要给上述组件打补丁时，一律写入 `third_party/overlay/<pkg>/`，不直接改上游源码（AGENTS.md 规则 13）。
- 许可文本随包分发：安装目录 `legal/`，由 packaging 步骤从各组件 `LICENSE` / `LICENSE.txt` 拷入。
- 任何许可版本变更（尤其 zstd 双许可与 LGPL 边界）须法务复核通过后方可合入。
- `aurora_z.lib` 由 aurora 源码树生成，归属 aurora 的 SBOM，不在本表重复计数。
