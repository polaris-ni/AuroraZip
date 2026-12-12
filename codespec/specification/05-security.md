# 分册 05 · 安全设计

> 覆盖需求：FR-SEC-01…08、NFR-SEC、SRS §3.4 加密合规、8.4 安全测试。
> 原则：安全能力是引擎结构性约束，不是上层自觉（不变量 I-4/I-5）。

---

## 1 加密能力矩阵（FR-SEC-01/02）

| 场景 | 实现 | 要点 |
| --- | --- | --- |
| 7z AES-256-CBC + SHA-256 迭代 KDF | 产品侧自持（`crypto::AesCbc` + `sevenz_kdf_sha256`，AES 块借 SDK `Aes.c`；头部解析/解密/临时档重写在 `sevenz_crypto.cpp`） | **读写双向已落地**（T2.1 第二批）：每 folder `[AES, main]`，`-mhe` 风格头部 `AES+LZMA1`；口令按 UTF-16LE 入 KDF；缺密码 `CryptoHeadEncrypted`、错密码 `CryptoWrongPassword`；BCJ2+密码 `FormatUnsupported` |
| zip WinZip AE-1(AES128/192/256+HMAC) / AE-2 | 自实现于 crypto 层（`az/crypto/cipher.h`；AES 块借 7z SDK `Aes.c`/`AesOpt.c`，模式/KDF/帧格式产品自持） | **AE-1 读写、AE-2 只读已落地**；写侧固定 AES-256，读侧 128/192/256 全支持；密钥派生 PBKDF2-HMAC-SHA1 1000 轮（AppNote 口径），MAC 覆盖密文、截断 10 字节 |
| ZipCrypto | **仅解压**，读到即 WARN `crypto-weak-zipcrypto` | 不提供写入路径（同 RAR 建模思路）；已落地读侧（PKZIP 流密码 + check byte，bit3 时用 DOS 时间高字节） |
| RAR5 加密 | unRAR 只读（`RARSetPassword` + `UCM_NEEDPASSWORDW` 以 UTF-16 传口令） | **读侧已落地**（T1.7）：缺口令 `CryptoHeadEncrypted`、错口令 `CryptoWrongPassword`；解压只写任务 `TempDir` 的固定名 `payload.bin`（条目名不参与路径），`TempDir` 析构零覆写并删除明文（05 §7） |
| 随机数 | `crypto::fill_random`（az_core：Win `BCryptGenRandom` / POSIX 熵设备），`pa::fill_random` 只转发 | 禁自实现 CSPRNG；无熵源即硬失败，不降级到用户态 PRNG（SRS §3.4、TASK.md T2.4） |

密码学原语全部走审计过的第三方实现（7z SDK crypto / OpenSSL-light 仅 AES/HMAC/SHA 单文件子集，BSD），不自研算法；国密等合规声明见法务清单（NFR-LEG）。AES 分组密码取 SDK 的 `Aes.c`（文件头 Public domain），HMAC-SHA1 的 SHA-1 核取 `Sha1.c`/`Sha1Opt.c`；CTR 计数器约定、HMAC 预置态、PBKDF2 迭代与 AE 帧布局都是产品代码，便于两个容器共用同一套模式。

**已落地形态（TASK.md T2.1 第一批，zip 侧）**

- 帧格式（写）：`salt(16) | password-verifier(2) | AES-256-CTR 密文 | HMAC-SHA1 前 10 字节`；PBKDF2 一次导出 66 字节（2×32 + 2），前 32 字节为 AES 密钥、后 32 字节为 MAC 密钥、末 2 字节为校验值。
- 头字段：method 99 + `0x9901` 扩展（vendor `AE`，version 1 = AE-1，strength 3 = AES-256，真实方法 0/8），`version_needed=51`，通用标志 bit0；AE-1 的本地头与中央目录保留明文 CRC，AE-2 写零并由 reader 置 `has_crc=false`。
- 读取侧：AE-1/AE-2 与 ZipCrypto 统一走 `PayloadStream`（Plain/Aes/ZipCrypto 三态），`finish()` 在交付完明文后校验 HMAC，失败报 `FormatCorrupt`；缺密码与错密码都报 `CryptoWrongPassword`，AE 版本/强度非法或构建缺 AES 后端报 `FormatUnsupported`。
- 写入侧：`CreateOptions::password`（`PasswordRef`）非空即加密，空串报 `CliOptionInvalid`；目录与零字节成员保持明文（WinZip 惯例）；明文缓冲加密后 `secure_wipe`。不支持加密的容器（7z/tar/单流）显式返回 `FormatUnsupported`，不写明文冒充加密。
- 验证：`utest_zcrypto`（往返、原始字节断言、错密码、MAC 篡改、AE-2 变异档、自建 ZipCrypto 档、空密码拒绝）+ `check_zip_crypto`（纯 Python AES/hashlib 独立实现 + libarchive `--passphrase` 第三方交叉，ctest 门禁）；RAR5 加密读属后续批次（T1.7）。

**已落地形态（T2.1 第二批，7z 侧）**

- 写：每个 folder 在压缩 coder 前追加 AES coder（`[AES, main]`、bond `{1,0}`、unpack `[压缩后字节数, 明文]`），随机 16 字节 IV 写入 coder props（`0x53 0x0F + IV`，cycles=19、salt 为空），CBC 加密后零填充到 16 字节，pack CRC 整段省略（密文与明文 CRC 不对应）；`CreateOptions::encrypt_header` 为真时明文头先 LZMA1 压缩再 AES，包成 `kEncodedHeader`（pack 流落在数据区、PackPos 按字节计）。空密码 `CliOptionInvalid`，BCJ2+密码、多 pack-stream folder `FormatUnsupported`。
- 读：`sevenz_crypto.cpp` 自持 7z StreamsInfo/FilesInfo 解析，`kEncodedHeader` 先 AES 解密再 LZMA1/LZMA2 解码出明文头；内容加密时逐 folder 流式解密并重写成去掉 AES 的临时档（PackPos 归零、pack 尺寸重排、SubStreams/FilesInfo 原字节保留），再交 SDK 解码。`sevenz.cpp` 的 `OpenOptions::password` 走懒解密：内容加密先列名、`open_entry` 才解密；头部加密 `open` 即要求密码，缺密码报 `CryptoHeadEncrypted`。
- 验证：`utest_z7crypto`（writer 内容/头部往返、缺/错密码、真实 7-Zip 26.01 双语料逐字节）+ `check_7z_crypto`（真实 7-Zip 反向解自研双档并逐字节比对，覆盖「无名密码不能列头部加密档」）；全量 ctest 43/43。

## 2 KDF 与内存参数

口令→密钥：7z SHA-256 迭代（默认轮数同 SDK），zip AE 系 PBKDF2；KDF 在工作线程执行避免 UI 卡顿（回投后写 `State`）。zip 侧已落地：PBKDF2-HMAC-SHA1 固定 1000 轮、输出 2×key + 2 字节（AES-256 即 66），长口令先按 RFC 2104 哈希再入 KDF；7z 侧已落地：SHA-256 单次迭代（默认 cycles=19，`0x3F` 为 raw key，>24 轮拒绝），口令按 7-Zip 口径转 UTF-16LE 后入摘要，不额外拷贝明文口令。

**密码强度指示（FR-SEC-04，P1，已落地）**：`include/az/security/strength.h` + `src/core/security/strength.cpp` 提供 `assess(std::string_view) -> StrengthReport{level, score, length}`，纯计算、无状态，GUI 每帧按输入现值调用（不入 JobSpec，不进引擎任务）。

- 计分（0..100，clamp）：`min(56, 码点数×4) + min(30, (字符类数−1)×10) + 字符离散度×14 − 8×同字符≥3 连串 − 10×顺序≥4 串 − 35×内置弱口令命中`；字符类 = 小写/大写/数字/符号四类。
- 分档：`Empty`（空串）/ `VeryWeak`（<28）/ `Weak`（≥28）/ `Fair`（≥54）/ `Strong`（≥74）/ `VeryStrong`（≥90 且码点数 ≥12 且非内置弱口令）；码点数 <8 时最高只判 `Weak`。
- 内置弱口令 18 条（password、passwd、123456、qwerty、admin、letmein、welcome 等常见基线），命中即扣 35 分并封顶 `Weak`。
- 显示：向导加密页与反向密码提示框各一条 4 段强度条（3 dp 高、`expand` 均分），VeryWeak/Weak 用 `danger`、Fair 用 `warn`、Strong/VeryStrong 用 `good`；档位文案走 i18n（`ui.security.level_*` + `ui.security.strength`），未输入时显示 `ui.security.strength_empty`。

## 3 路径穿越防护（FR-SEC-03 / I-5）

`fs::sanitize_path(dest_root, entry_name) -> Result<fs::SafePath>` 单点函数（`SafePath{name, full}`，全程 UTF-8 名 + 原生完整路径），规则：

1. 拒绝 `..` 段、绝对路径（`/`、`C:`、UNC `\\`）、盘符前缀、NTFS 备选数据流（`:` 分列名段，仅未命名 `::$DATA` 归一，其余拒绝）、符号链接/硬链接逃逸（`weakly_canonical` 解析完整目标并与解析后的 root 比较；既有符号链接目标与多硬链接普通文件直接拒绝；句柄级 TOCTOU 开口（`CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT)` / POSIX `O_NOFOLLOW`）列入 T2.2 后续加固）。
2. 违例**逐条**产出 `path-escape-detected` 错误事件（含原始名+裁决），汇入错误清单面板（FR-EXT-10），不中断整任务。
3. 安全样本集（8.4 节：../、绝对、UNC、ADS、链接逃逸各 ≥ 50 例）100% 拦截为 CI 门禁。
4. 写侧同样过 sanitize（FR-CMP-10 存储相对路径 + 去盘符）。

**已落地形态（TASK.md T2.2）**：`include/az/fs/sanitize.h` + `src/core/fs/sanitize.cpp`。

- 规则：先做词法判定（NUL、空名、前导 `/`（含 `//server`/`\\?\`/`\\.\`）、盘符 `X:`、任何 `..` 段、ADS 仅接受 `::$DATA` 归一），再构造 `root / name` 并用 `weakly_canonical` 复核在 root 内；目标已存在且为符号链接、或多硬链接普通文件时拒绝。`link_target_escapes()` 同时集中符号链接目标的绝对/上跳判定。返回 `SafePath{name, full}`，调用方直接消费完整路径，避免各自拼路径。
- 调用点：读侧 `src/core/extract/extract.cpp`（每个条目、重命名后的新名、符号链接目标同判据）；写侧 `src/core/update/update.cpp`（update/add/delete 的名称归一）与 `zip_writer.cpp`/`sevenz_writer.cpp`/`tar_writer.cpp` 的 `add()`，统一在写档前拒绝非法名。
- 样本与门禁：`tests/corpus/path_escape_cases.tsv` 由 `tools/make_path_escape_corpus.py` 生成，现有 334 条拒绝样本（traversal 70 / absolute 53 / UNC 51 / drive 50 / ADS 55 / link-target 55，每类 ≥50）+ 22 条正样本；`utest_pathsafe` 逐条断言 100% 拒绝，并实测指向 root 外的既有符号链接与多硬链接目标；`tools/check_path_security.py`（ctest `check_path_security`，DEPENDS `utest_pathsafe`）复核分类计数、去重与正样本存在。违例在解压侧逐条进 `Report::failures`（`PathEscapeDetected`），不中断整任务。

## 3.1 NTFS 属性与 ACL 恢复（FR-CMP-07，P2）

ACL 是压缩包携带的**不可信元数据**，按以下边界处理：

- 只保存/恢复 `OWNER`、`GROUP`、`DACL`，**从不保存或设置 SACL**（审计策略）；descriptor 必须是合法的自相对 `SECURITY_DESCRIPTOR`，非法即按无 ACL 处理，不让损坏字节进入 `SetFileSecurityW`。
- 恢复是 best-effort：`SetFileSecurityW(OWNER|GROUP|DACL)` 因权限不足失败时回退为 DACL-only，再失败静默跳过（不把条目判失败、不阻断解压）；目标文件内容与路径安全判定（§3）先于 ACL 应用。
- 属性只恢复 `READONLY/HIDDEN/SYSTEM/ARCHIVE/NOT_CONTENT_INDEXED/TEMPORARY`，不恢复 `REPARSE_POINT/DEVICE` 等可改变解析目标或设备语义的位；目录位保留。
- 目录 ACL 在子项全部落盘后逆序应用，避免只读/拒绝写入的 ACL 先挡住子项创建；文件 ACL 在 mtime 之后应用。
- 归档方可以携带宽松或收紧的 DACL，这是「保留 ACL」功能的固有语义；解压到共享/敏感目录前的风险提示属产品提示面（P2 后续），若需收敛为显式开关，走 JobSpec v2 而不是默认改写。
- 承载范围：zip 用 Info-ZIP `0x4453` extra 全链路保留；7z 只保留 `WIN_ATTRIBUTES`（SDK C API 不暴露 `kNtSecure`）；POSIX ACL 归 T9.4。验证见 `utest_acl` 与 01 §3 的「NTFS 属性/ACL 已落地形态」。

## 4 密码生命周期（FR-SEC-05 / I-4）

```cpp
class SecureBuffer {                     // 唯一密码载体类型
  std::unique_ptr<std::byte[]> data_;    // 一次分配，容量只增；VirtualLock/mlock 防换页
  std::size_t capacity_, size_;          // clear 后保留分配但内容清零
  bool locked_;
  // 禁拷贝；禁移动；无 text()/无 operator<<；无到 string/string_view 的转换
};
using PasswordRef = const SecureBuffer*; // 引擎 API 只收引用，不复制存储
```

- 任务级作用域：`JobSpec` 持 `shared_ptr<SecureBuffer>`，任务终态（含失败/取消）析构即清零；GUI 会话记忆（FR-EXT-09）= `State<shared_ptr<SecureBuffer>>`，窗口关闭清零。`shared_ptr` 共享**同一块**缓冲，引用计数归零时才抹掉字节，不存在"复制密码"的中间态。
- 禁止面：不进日志（`az::log::Logger` 收 `SecureBuffer` 的重载 `= delete`，见 ../ARCHITECTURE.md §6 类型化剔除）、不进 journal/崩溃转储（journal 快照即 `JobSpec::to_json()`，密码字段不在 schema 内；`jobspec_from_json()` 对 `password` 键显式拒绝。转储内存区排除登记于 `MiniDumpWriter` 参数，随 T7.4 落地）、不进事件流 payload（`AzEvent` 只有文本字段，`SecureBuffer` 不可赋值进去；密码只经 `interact::Answer::secret` 这一条通道，Gate 只暂存指针）、CLI `-p` 时 stderr WARN 命令行历史风险（FR-CLI-04）。
- 审计：内存转储 grep 口令样本用例（8.1 节 RTM，FR-SEC-05 验收「日志与内存转储审计通过」）。转储侧过滤未落地前，本项的审计判据是**类型强制 + 可见出口的可编译性断言**：流、事件字段、日志器、字符串构造、拷贝/移动五类出口在 `utest_secure` 中以 `static_assert` 钉死不可表达，运行期再验清零、共享与序列化排除。

**已落地形态（TASK.md T2.3）**：`include/az/crypto/password.h` + `src/core/crypto/password.cpp`。

- 存储与清零：构造时把调用方字节拷入自有分配（`make_unique<std::byte[]>`，容量只增、永不复用旧内容的指针）；`clear()` 先 `secure_wipe` 全部容量再把 `size` 置 0 并**保留分配**（这样"清零零化"可被测试观测，且重输密码不必再分配），析构/重赋值同样先抹后释。清零走 Win `SecureZeroMemory` / POSIX volatile 写循环——普通 `memset` 对即将释放的内存可能被优化器删掉。
- 页锁定：`VirtualLock`（Win）/`mlock`（POSIX）尽力而为；失败只意味着字节可能入页文件，不削弱清零，`page_locked()` 仅供诊断，调用方不得据其判断"密码是否可用"。
- 类型面：无拷贝/移动构造与赋值（移动会让旧对象留下未抹副本）；`bytes()` 返回 `span<const std::byte>`，没有 `text()`；`az::crypto::secure_wipe()` 公开给 T2.1 的密钥材料复用。
- 通道：`interact::Answer` 的密码字段是 `std::shared_ptr<SecureBuffer> secret`；`Gate::fits` 要求 Password 应答必须带非空指针，缺缓冲的应答按 `CliOptionInvalid` 拒绝（机制层不发明空密码）。`JobSpec::password` 为同类型 `shared_ptr`，`to_json()` 不输出、`jobspec_from_json()` 见键即拒。
- 验证：`utest_secure` 覆盖构造/长度/4096 字节整存、`clear` 逐字节归零（读取保留的旧区间）、`assign` 替换与扩容、`secure_wipe` 作用于裸区间、JobSpec 序列化无秘密且副本共享指针、Gate 回传同一缓冲；`utest_interact` 的密码用例改为缓冲通道并补"无缓冲拒绝"断言。转储过滤与 `MiniDumpWriter` 参数属 T7.4，命令行 `-p` 风险提示属 T4.4，本项不越界声明。
- 转换/合并（T9.2）：`convert` 的 `job.password` 只用于打开源档案；`CreateOptions.password` 显式置空，产物恒为明文，避免把用户未明确要求的加密目标造出来。`merge` 的密码只用于拼接后 `io::open_archive` 验证，不写入任何中间文件；两者都不把密码放进 `archive`/`inputs`/`format`/`volume` 等可序列化字段，GUI 只在 `submit()` 瞬间装 `SecureBuffer`，随后清空输入状态。

## 5 内容风险提示（FR-SEC-08）

可执行/脚本扩展名清单（exe/dll/js/vbs/ps1/bat/cmd/msi/scf…）内置 + 用户可配；解压前扫描条目表产生 `Warning(risky-entry)` 列表，GUI 汇总对话框「继续/排除这些条目」。

**已落地形态（TASK.md T2.5 P1）**：`include/az/security/risky.h` + `src/core/security/risky.cpp`。

- 内置清单 `builtin_risky_extensions()`：可执行体（exe/com/scr/pif/dll/ocx/cpl/drv/sys/efi/xll）、安装包（msi/msp/mst/msu/appx/msix/appxbundle/msixbundle）、脚本（bat/cmd/ps1/psm1/psd1/vbs/vbe/js/jse/wsf/wsh/hta/htc/sh/bash/zsh/py/pyw/pl/rb/jar/class）、快捷方式与注册表（lnk/url/reg/scf/inf/application/appref-ms/gadget）、宏文档（docm/xlsm/pptm/xlam/dotm/xltm/potm）。
- 判定：`extension_of()` 按 Windows 语义剥离目录、ADS 冒号后缀与尾部点/空格后取扩展名并小写（`evil.exe.`、`evil.exe   `、`evil.exe:hidden` 均判 exe，`.gitignore` 不算扩展名）；`is_risky(path, policy)` / `flagged(paths, policy)`。`RiskyPolicy{warn, skip, extra, allowed}`：`warn=false` 整体关闭扫描，`extra` 追加自定义扩展名，`allowed` 覆盖内置项（豁免优先）；`parse_extension_list()` 吃逗号/分号/空白分隔的 `exe`、`.exe`、`*.EXE` 形式并去重。
- 引擎：`extract::Options::risky`（空则只告警不筛）；扫描在 `select_positions` 之后、`Extractor` 构造之前，命中条目逐条发 `Warning`（code `RiskyEntry`，slug `risky-entry`，退出码 1），`policy.skip` 时把这些 position 剔除并累计 `Report::risky_skipped`；`Report::risky` 回填命中名。**内核从不自行拦截**——是否跳过由调用方通过 `skip` 决定。
- CLI：`run_extract` 内建默认策略（`warn=true`、`skip=false`），逐条 `warning: risky entry ...` 到 stderr，脚本态要排除请用已存在的 `--exclude`（不新增选项，避免 CLI 语法与 JobSpec 变更）。
- GUI：工具栏 Extract 走 `request_extract()`，先按设置扫描条目表，命中则弹「Executable content」确认层（标题 + 压缩包名 + 命中条数说明 + 最多 6 行命中清单 + 其余折「还有 N 个」+ Cancel / Exclude these entries / Continue）。`Exclude these entries` 把命中名写进 `JobSpec::exclude_patterns` 后提交（条目名不含通配符时即精确匹配；含 `* ? [` 的条目名语义不等价，属已知边界），`Continue` 原样提交。
- 设置：Advanced 页三行——`security.risk_warn`（开关，默认开）、`security.risk_extra`、`security.risk_allowed`（逗号分隔文本，即改即存）。
- 验证：`utest_security` 覆盖强度分档单调性/弱口令封顶、`extension_of` 边界形态、`RiskyPolicy` 的 extra/allowed/warn 关闭与去重、解压告警两条事件 + `Report::risky.size()==2` 且仍解压 3 条、`skip=true` 时 `extracted==1`/`risky_skipped==2` 且 exe 未落盘；CLI 实测含 `setup.exe`/`tool/run.bat` 的 zip 出两行 warning 且 exit 0；GUI 实机截图验收向导强度条与风险确认层。

## 6 密码管理器（FR-SEC-06，P2）

`vault.json` 经 DPAPI（`CryptProtectData`，用户域）加密存 `%APPDATA%\AuroraZip\vault`；仅档案名→密码映射，默认关闭；`az::pa` 抽象保证 macOS/Linux（Keychain/libsecret）M3 同接口。

**已落地形态（T2.5 P2，存储层）**：`include/az/pa/vault.h` + `src/pa/vault.cpp`。

- 文件：`default_vault_path()` 返回 `%APPDATA%\AuroraZip\vault.json`（POSIX 回落 `~/.config/aurorazip`，但 `dpapi_protect` 在非 Windows 上仍返回 `EngineNotImplemented`，调用方据此把「记住密码」置灰而不是静默失效）。
- 外壳：`{"v":1,"data":"<base64>"}`，`data` 是 `dpapi_protect(内层, "AuroraZip.vault.v1")` 的密文——附加熵既做域隔离，也等于库版本：换熵即旧库不可解。
- 内层：逐行 `base64(档案名) 空格 base64(密码)`；解析时跳过空行与半截记录（前向兼容），非法 base64 或 DPAPI 失败直接报错，不静默清库。
- 写入：先写 `vault.json.tmp` 再 `rename` 替换（失败时先删旧文件再试一次），避免半截文件把整库读废；目录不存在时创建。
- API：`set/find/erase/clear/size/path`，同名写入即覆盖；`load()` 在文件缺失时返回成功 + `false`（空库）。
- 验证：`utest_vault` 覆盖缺失文件、同名覆盖、保存后密文不含明文、重开读回、删除持久化、垃圾文件被拒；全量 ctest 74/74。
- GUI 接线（P2）：设置 Advanced 新增 `security.remember_passwords`（默认关，键写进 `settings_model`）；开启后密码弹窗多一行「Remember on this device (encrypted)」，`submit_prompt_password` 命中勾选即 `vault.set(<档案全路径>, 密码)` + `save()`，落库失败只在状态栏提示、不阻塞应答；弹层打开时若开启且库里有该路径则预填密码（用户仍按 OK 才提交）。CLI 不写库（`-p`/`--password-file` 已足够，避免脚本环境静默持久化密码）。
- 解除记忆（T2.5 收尾）：`load_settings` 在开关为开时把库读进内存（读失败只回落输入框，不阻塞启动）；设置页开关从关到开补读、从开到关清内存并重写空库；Advanced 新增「已记住的密码 / 全部删除」一行，点按即 `vault.clear()` + `save()`，成功/失败各进状态栏。重开进程后仍能命中上次保存的密码，这条闭环此前缺失（库只在保存时进内存，冷启动从未 `load()`）。

> 说明：文档此处按实现口径把存储路径写成 `vault.json`（早期写的是无扩展名的 `vault`），二者同一个文件。

## 7 临时文件擦除（FR-SEC-07，P2）

`pa::secure_erase(path)`：覆写随机模式 ×1（SSD 场景文档说明局限，不承诺物理擦除）后删除；加密任务默认开启（`01-zipcore.md` §6）。

**已落地形态（T2.5 P2，原语层）**：`src/pa/secure_erase.cpp`（声明在 `include/az/pa/platform.h`）。

- 流程：`fill_random` 逐 64 KiB 块随机覆写（随机源失败即报错，不降级为零填充）→ `flush` → 截断到 0 → 删除；文件不存在视为成功（目的已达成）。跨 64 KiB 边界的 150 KiB 文件在 `utest_pa` 中验证。
- 局限写进函数注释：SSD/CoW/快照/日志文件系统上覆写落点由闪存转换层决定，强度等同普通删除，**不承诺物理擦除**。
- **core 侧接线**：`az_core` 不能依赖 `az_pa`（依赖方向相反），所以 7z 内容加密解密出的临时档改由 core 自带的 `az::io::wipe_file()` 清理（零字节覆写 64 KiB 块 + `fflush` + 删除，`src/core/io/tempdir.cpp`，原本已被 `TempDir` 析构使用），`sevenz_crypto.cpp` 三处临时档删除全部改走它——加密解压默认即擦除，无需上层选择。强度差异：core 侧是零填充（不依赖熵源），`pa::secure_erase` 是随机填充，供 core 之外的平台侧路径使用。

## 8 供应链

SBOM 每版生成；第三方 CVE 扫描（8.4）接 CI（osv-scanner 白名单误报机制）；更新包验签链（§04 §6.4）。漏洞响应 72 h 定级（NFR-SEC）→ 安全公告目录 `SECURITY/`。
