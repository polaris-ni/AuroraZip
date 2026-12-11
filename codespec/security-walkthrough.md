# 安全走查（SRS 8.5）

> 本文是发布门槛的可执行走查表：每一行都必须指向仓库内一个**可被脚本重新验证**的证据锚点。
> 门禁 `tools/check_release_security.py`（ctest `check_release_security`）逐行重放这些锚点，
> 任何控制点被重构掉、语料被裁剪或 SBOM 组件缺失，都会让发布门禁失败，而不是只让本文过期。
> 设计依据见 `codespec/specification/05-security.md`；条款编号沿用该分册。

| 行 | 控制点 | 证据锚点 | 判据 |
|:---|:---|:---|:---|
| S1 | 所有写盘路径经单一入口裁决（I-5） | `src/core/fs/sanitize.cpp` 的 `sanitize_path` | 符号存在，且解压侧不得新增绕过该函数的写盘调用（`check_path_security`） |
| S2 | 链接目标越界由同一谓词判定 | `src/core/fs/sanitize.cpp` 的 `link_target_escapes` | 符号存在；符号链接/硬链接目标按同一规则拒绝 |
| S3 | 口令只存 `SecureBuffer`（I-4） | `include/az/crypto/password.h` 的 `class SecureBuffer` | 类型存在；口令参数类型只能是它 |
| S4 | 日志按类型排除口令 | `include/az/logger.h` 的 `SecureBuffer` 重载 `= delete` | 编译期拒绝，不依赖运行时过滤 |
| S5 | 写入能力只在注册表登记 | `src/core/format/registry.cpp` 的 `register_writer` | 单一写入口；无旁路 writer |
| S6 | 无创建路径的格式在类型系统上不存在 writer | `src/core/format/registry.cpp` 的 `can_create` | RAR / ZipCrypto 不得以运行时拒绝替代结构性约束 |
| S7 | 临时明文在销毁时擦除 | `src/core/io/tempdir.cpp` 的 `wipe_file` / `wipe_on_destroy` | 析构路径必然擦除，不依赖正常退出 |
| S8 | 边解边校验 CRC | `src/core/codec/codec.cpp` 的 `crc32_continue` | 流式校验，不得先落盘再整包比对 |
| S9 | SBOM 在仓库内维护 | `tools/gen-sbom.py` 的 `COMPONENTS` | 组件表随代码评审，发布时导出机器可读 SBOM |
| S10 | 路径逃逸语料门禁 | `tools/check_path_security.py` 引用 `path_escape_cases` | 语料只增不减；`check_path_security` 在 ctest 中常跑 |
| S11 | 口令出口在编译期封闭 | `tests/utest_secure.cpp` 的 `static_assert` | 日志/事件/journal/序列化/转储五个出口逐一断言 |
| S12 | 设计文档仍描述该控制 | `codespec/specification/05-security.md` 含 `SecureBuffer` | 代码与文档同批次同步（AGENTS.md 规则 8） |
| S13 | 路径逃逸样本集规模与覆盖 | `tests/corpus/path_escape_cases.tsv` | reject ≥ 300 条，且 traversal/absolute/UNC/drive/ADS/link-target 每类 ≥ 50 |
| S14 | 供应链组件清单 | `tools/gen-sbom.py --out` 实际导出 | 组件 ≥ 7，且 7z-sdk/zlib/zstd/lz4/bzip2/unRAR 全部在列 |
| S15 | 本走查表自身可追溯 | 本文件 | S1–S14 行号齐全，且被 `check_release_security` 读取 |
| S16 | 代码页样本回归进门槛 | `tools/check_codepage_interop.py` | ctest `check_codepage_interop` 用独立实现（Python `metadata_encoding`）复核遗留代码页名称 |

## 运行方式

```powershell
python tools\check_release_security.py --root .
```

输出逐行 `PASS/FAIL <行号> <说明>`；任一 FAIL 即发布阻断。它同时被注册为 ctest 用例
`check_release_security`，与 `check_path_security`、`check_codepage_interop` 一起构成
SRS 8.5 的发布门槛。

## 待定

- 病毒扫描集成（FR-EXT-09）属 T9.3，尚未落地；落地后在本表新增一行指向扫描适配器。
- 企业策略键（T7.3）已有骨架，等策略下发通道定型后再补一行证据锚点。
