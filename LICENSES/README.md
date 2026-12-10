# LICENSES —— 第三方许可原文（AGENTS.md 规则 13 / 04 §6.5）

> 本目录存放构建期经 `cmake/AddThirdParty.cmake` FetchContent 接入的第三方
> 组件的许可**原文**。人工审阅结论与版本登记见
> [third-party-notices.md](third-party-notices.md)；SBOM 由
> `tools/gen-sbom.py` 自动生成（CycloneDX 1.5）。
> 文件名约定 `<pkg>-<version>-<LICENSE|COPYING>.txt`；版本升级时随
> `third-party-notices.md` 一并替换并复核。

| 文件 | 组件 / 版本 | 许可 | 来源 URL |
| --- | --- | --- | --- |
| `zlib-1.3.1-LICENSE.txt` | zlib 1.3.1 | Zlib | https://github.com/madler/zlib/blob/v1.3.1/LICENSE |
| `bzip2-1.0.8-LICENSE.txt` | bzip2 1.0.8 | bzip2-1.0.6 风格（自由软件声明） | https://gitlab.com/bzip2/bzip2/-/blob/bzip2-1.0.8/LICENSE |
| `zstd-1.5.6-LICENSE.txt` | zstd 1.5.6 | BSD-3 + GPLv2 双许可（产品取 BSD，仅链接 lib/，未使用 extra 下 GPLv2 代码） | https://github.com/facebook/zstd/blob/v1.5.6/LICENSE |
| `lz4-1.10.0-LICENSE.txt` | lz4 1.10.0 | BSD-2（lib/） | https://github.com/lz4/lz4/blob/v1.10.0/LICENSE |
| `liblzma-5.8.3-COPYING.txt` | xz-utils 5.8.3（liblzma 0BSD） | 0BSD 等多段 | https://github.com/tukaani-project/xz/blob/v5.8.3/COPYING |
| `7z-sdk-license.txt` | 7-Zip SDK 26.06 | LGPL-2.1 + unRAR 限制 + 部分 New BSD（编译文件逐头部标注 Public domain） | https://www.7-zip.org/license.txt |
| `LGPL-2.1.txt` | （7z SDK LGPL 部分引用） | LGPL-2.1 全文 | https://www.gnu.org/licenses/old-licenses/lgpl-2.1.txt |

## 分发规则

- 安装包 `legal/` 目录由此目录 + `third-party-notices.md` 汇出
  （packaging 步骤拷入，T7.1 的 MSI 集成随发布产物落地）。
- aurora 框架自身（MIT）与其树内 third_party 归 aurora 的 SBOM，
  不在本目录重复计数。
- 任何许可文本变更 / 版本升级（尤其 zstd 双许可、LGPL 边界、xz 安全通告）
  须法务复核通过后方可合入（AGENTS.md 规则 13）。
- 本仓自身许可见仓库根 [LICENSE](../LICENSE)（MIT）。
