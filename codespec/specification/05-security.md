# 分册 05 · 安全设计

> 覆盖需求：FR-SEC-01…08、NFR-SEC、SRS §3.4 加密合规、8.4 安全测试。
> 原则：安全能力是引擎结构性约束，不是上层自觉（不变量 I-4/I-5）。

---

## 1 加密能力矩阵（FR-SEC-01/02）

| 场景 | 实现 | 要点 |
| --- | --- | --- |
| 7z AES-256-CBC + SHA-256 迭代 KDF | 集成 7z SDK 同源路径 | 与 7-Zip 双向互解；可选头部（文件名）加密 → reader 无密码时仅报 `crypto-head-encrypted`（区别于内容密码错误，FR-EXT-09 双文案数据源） |
| zip WinZip AE-1(AES128/192/256+HMAC) / AE-2 | 自实现于 crypto 层（依赖 OpenSSL 不提供——改自带 AES 原语 + HMAC-SHA1） | AE-2 校验 MAC；密钥派生 PBKDF2 1000 轮迭代（AppNote 口径） |
| ZipCrypto | **仅解压**，读到即 WARN `crypto-weak-zipcrypto` | 不提供写入路径（同 RAR 建模思路） |
| RAR5 加密 | unRAR 只读 | 授权边界 |
| 随机数 | `pa::random()` → `BCryptGenRandom`；自实现 CSPRNG 禁 | SRS §3.4 |

密码学原语全部走审计过的第三方实现（7z SDK crypto / OpenSSL-light 仅 AES/HMAC/SHA 单文件子集，BSD），不自研算法；国密等合规声明见法务清单（NFR-LEG）。

## 2 KDF 与内存参数

口令→密钥：7z SHA-256 迭代（默认轮数同 SDK），zip AE 系 PBKDF2；KDF 在工作线程执行避免 UI 卡顿（回投后写 `State`）。强度指示（FR-SEC-04，P1）：熵估算器（字符集广度×长度−字典词惩罚）五级显示，纯 UI 层，不入引擎。

## 3 路径穿越防护（FR-SEC-03 / I-5）

`fs::sanitize_path(dest_root, entry_name) -> Result<std::wstring>` 单点函数，规则：

1. 拒绝 `..` 段、绝对路径（`/`、`C:`、UNC `\\`）、盘符前缀、NTFS 备选数据流（`:` 分列名段，流名非 `::$DATA` 归一）、符号链接/硬链接逃逸（写盘前 `GetFinalPathNameByHandle` 复核目标仍在 root 内，TOCTOU 用句柄级写入：`CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT)`）。
2. 违例**逐条**产出 `path-escape-detected` 错误事件（含原始名+裁决），汇入错误清单面板（FR-EXT-10），不中断整任务。
3. 安全样本集（8.4 节：../、绝对、UNC、ADS、链接逃逸各 ≥ 50 例）100% 拦截为 CI 门禁。
4. 写侧同样过 sanitize（FR-CMP-10 存储相对路径 + 去盘符）。

## 4 密码生命周期（FR-SEC-05 / I-4）

```cpp
class SecureBuffer {            // 唯一密码载体类型
  std::vector<uint8_t> bytes_;  // VirtualLock 防换页；析构 explicit_bzero
  // 禁拷贝；禁 operator<<；非 friend 序列化直接 static_assert 拒绝
};
using PasswordRef = const SecureBuffer*;  // 引擎 API 只收引用，不复制存储
```

- 任务级作用域：`JobSpec` 持 `shared_ptr<SecureBuffer>`，任务终态（含失败/取消）析构即清零；GUI 会话记忆（FR-EXT-09）= `State<shared_ptr<SecureBuffer>>`，窗口关闭清零。
- 禁止面：不进日志（§../ARCHITECTURE.md 6 类型化剔除）、不进 journal/崩溃转储（转储过滤规则登记 `MiniDumpWriter` 参数排除该内存区）、不进事件流 payload、CLI `-p` 时 stderr WARN 命令行历史风险（FR-CLI-04）。
- 审计：内存转储 grep 口令样本用例（8.1 节 RTM，FR-SEC-05 验收「日志与内存转储审计通过」）。

## 5 内容风险提示（FR-SEC-08）

可执行/脚本扩展名清单（exe/dll/js/vbs/ps1/bat/cmd/msi/scf…）内置 + 用户可配；解压前扫描条目表产生 `Warning(risky-entry)` 列表，GUI 汇总对话框「继续/排除这些条目」。

## 6 密码管理器（FR-SEC-06，P2）

`vault.json` 经 DPAPI（`CryptProtectData`，用户域）加密存 `%APPDATA%\AuroraZip\vault`；仅档案名→密码映射，默认关闭；`az::pa` 抽象保证 macOS/Linux（Keychain/libsecret）M3 同接口。

## 7 临时文件擦除（FR-SEC-07，P2）

`pa::secure_erase(path)`：覆写随机模式 ×1（SSD 场景文档说明局限，不承诺物理擦除）后删除；加密任务默认开启（`01-zipcore.md` §6）。

## 8 供应链

SBOM 每版生成；第三方 CVE 扫描（8.4）接 CI（osv-scanner 白名单误报机制）；更新包验签链（§04 §6.4）。漏洞响应 72 h 定级（NFR-SEC）→ 安全公告目录 `SECURITY/`。
