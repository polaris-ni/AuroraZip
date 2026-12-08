# AuroraZip 开发任务清单（TASK.md）

> 依据：[SPEC.md](SPEC.md)（需求基线 V1.3）+ [codespec/](codespec/DESIGN.md)（软件设计）。
> 里程碑口径沿用 SRS §9：M0 设计验证 → M1 MVP（P0 全量）→ M2 完整版（P1）→ M3 扩展版（P2 + macOS/Linux）。
> 用法：勾选推进；每任务标注需求编号（验证见 [codespec/TRACEABILITY.md](codespec/TRACEABILITY.md)）与设计落点。

## T0 · 仓库与工程骨架（M0）

- [ ] T0.1 目录骨架：`include/az/`、`src/core/`、`src/api/`、`src/cli/`、`src/gui/`、`src/shell/`、`src/pa/`、`tests/`、`third_party/`、`cmake/`、`tools/`（落点：codespec/DESIGN.md §5）
- [ ] T0.2 CMake 工程：接入 aurora（`find_package(Aurora)` 安装态 + `add_subdirectory` 联调态双模式）、对象库分组（core/api/cli/gui/shell）、x64/ARM64 × MSVC/Clang 预设（落点：04 §6.1；FR-DEP-01）
- [ ] T0.3 CI 流水线：构建 + ctest + 分层门禁脚本（引擎禁 include aurora 头等，I-1/I-2）、覆盖率统计口径 `src/core/**`（FR-* / NFR-MNT）
- [ ] T0.4 合规骨架：`LICENSES/` 第三方许可文本、SBOM 生成（cyclonedx）、MIT 头（NFR-LEG / 04 §6.5）

## T1 · 核心引擎 zipcore（M0 PoC → M1 主体）

- [x] T1.1 基础件：`Result<T>`/错误码表/`EventStream`/日志通道（01 §1、ARCH §5/§6）
- [x] T1.2 格式注册表与 `IArchiveReader/IArchiveWriter`、`FormatCaps`、`probe()` 嗅探（01 §2 AZ-CORE-01/02；FR-FMT-01/04/05）
- [x] T1.3 7z 读写（LZMA/LZMA2/BCJ2/solid，集成 7z SDK 默认轨）（FR-FMT-01/03；01 §3.1 双轨）——读侧 `sevenz.cpp` 经 libarchive golden 语料验证；写侧 `sevenz_writer.cpp` 自持明文头 + 全 CRC，覆盖 Copy/LZMA/LZMA2/PPMD/BCJ2 × solid，`utest_7z` 自读回环 + `check_7z_libarchive` 反向互解全绿。AES（T2.1）、分卷（T1.13）、流式落盘（T1.8）不属本项，创建期如实拒绝
- [x] T1.4 zip 读写（Deflate/BZip2、UTF-8 标志、ZIP64）（FR-FMT-01/07；01 §8）——`zip.cpp`/`zip_writer.cpp` 容器自持，Store/Deflate/BZip2、UTF-8 旗标名、0x5455 扩展时间戳、按需 ZIP64；`utest_zip` 自读回环 + `check_zip_interop`（libarchive + Python zipfile 双解析器）反向互解全绿。加密条目（T2.1）、分卷（T1.13）、注释（P2）、修复（T1.15）如实拒绝或另立任务
- [x] T1.5 tar 族 + 单流 gz/xz/zst/bz2 读写（FR-FMT-01/08；01 §2）——tar 产品自持（ustar + PAX 0 写、ustar/PAX/GNU 'L' 读），`tar_la_*` 语料 + `check_tar_interop` 反向互解；单流容器接 zlib/bzip2/zstd/liblzma（新引入 5.8.3），`streams_*` 语料 + `check_streams_interop` 反向互解。br/lz4 单流（FR-FMT-08 余项）与流式落盘（T1.8）另批处理
- [ ] T1.6 解压宽格式集 reader（cab/iso/wim/chm/nsis/inno/dmg/rpm/deb/vhd… 按附录 A 分批）（FR-FMT-05，P1 项可滑入 M2）——**首批（cab/rpm/deb）已完成**：`src/core/format/{cab,rpm,deb}.cpp` 三个只读 reader。CAB：CFHEADER/CFFOLDER/CFFILE/CFDATA 产品自持，stored 与 MSZIP 可解（MSZIP 用 `codec::Decoder::set_dictionary` 接上一块 32 KiB 历史，语料专门构造了「离了字典解不出」的第二块并做变异验证），Quantum/LZX 在 `open_entry` 如实拒绝、cabinet 集按分卷拒绝；RPM：lead + 大端签名/主头 + `PAYLOADCOMPRESSOR`，payload 为 newc cpio，gzip（产品侧 RFC 1952 框架 + CRC/ISIZE 校验）/bzip2/zstd/xz（liblzma）四路解码，条目偏移记在明文坐标、`open_entry` 重解并跳过；DEB：ar 成员列表，GNU `//` 与 BSD `#1/` 长名都解，载荷原样交出，`.deb` 之外不把 `.a` 当包。**第二批（iso/cpio/ar）已完成**：`src/core/format/{iso,cpio,ar}.cpp`。ISO：PVD + Joliet 描述符（`%/@`/`%/C`/`%/E` 取最高级，Joliet 名优先于大写 ISO 别名）、目录记录递归、多段文件（flag 0x80）拼接为一条、Rock Ridge `NM`/`PX`/`SL`/`CE`（POSIX 名、权限位、符号链接目标）、7 字节记录日期按 GMT offset 归到 UTC；UDF-only 镜像如实 `format-unsupported`；探测按扩展名（CD001 在 32769 字节，超出 4 KiB 嗅探窗）。cpio：`newc`（070701）/`crc`（070702）/`odc`（070707）三路，记录语法抽到 `src/core/format/cpio_records.h` 由 RPM payload 与独立 `.cpio` 共用（模板化 pull source，两处不再各写一份）；`./` 前缀归一、根记录丢弃、符号链接目标解出；二进制 cpio（0x71C7）报 `format-unsupported`，crc 逐文件字节和未复验。ar：GNU `//` 名表与 BSD `#1/<len>` 长名、`/` 符号表与 `//` 表按框架跳过；`.deb` 经 `src/core/format/ar_records.h` 复用同一解析器但保持 deb 身份；探测上 `!<arch>\n` 按扩展名分流（`.deb`→deb，其余→ar），`.a`/`.ar` 扩展名落到 ar。语料 `tools/make_wide_corpus.py` 确定性生成，`utest_cab`/`utest_rpm`/`utest_deb`/`utest_iso`/`utest_cpio`/`utest_ar` 逐条比对并覆盖拒绝路径，`tools/check_wide_interop.py` 用 bsdtar/libarchive 反向互解同一批语料（ISO 覆盖 PVD/Joliet/多段/Rock Ridge，cpio 覆盖 newc/odc，ar 覆盖符号表与长名）。**待完成**：wim/chm/nsis/inno/dmg/vhd、MSI、CAB 的 LZX/Quantum、ISO 的 UDF
- [ ] T1.7 RAR4/RAR5 解压（unRAR 只读，无 writer 注册）（FR-FMT-04）
- [x] T1.8 压缩流水线：两级并行、solid 分组、有界队列背压、预扫描估算（FR-CMP-01…04/13；01 §3）——`az/pipeline.h` 有界任务池（窗口 = threads×2、顺序交付、错误传播）+ `estimate_size` 采样估算（FR-CMP-13）；7z writer 块间并行 + 单大文件 2 MiB LZMA2 分片并行（分片流 `0xE0` 自洽封装 + 终止标记，SDK/liblzma/libarchive 三方解码一致），zip writer 条目级并行按序写出；`utest_pipeline` 断言顺序/背压/错误传播/估算公式。8 核加速比基准固化（T8/T1.15）、有界落盘缓冲（T1.13）另批处理
- [x] T1.9 档案更新五模式（add/update/sync/delete/copy）（FR-CMP-09；01 §3.2）——`include/az/update.h` 公共接口 + `src/core/update/update.cpp`：五模式统一「同目录临时档 + 原子替换」写回（失败/取消不留半截档，原档字节不动），zip/7z/tar 共享一条路径；copy 走源档案 reader 合并重编码；条目名就地归一（T2.2 前护栏）。`utest_update` 覆盖 zip+7z 全模式、顺序保持、新旧判定、删空、copy、拒绝与原子性；`check_update_interop` 反向互解（含空 7z 必须省略 MainStreamsInfo 的结构修正）。通配/@listfile/链接策略属 T1.10
- [x] T1.10 输入侧：通配、列表文件 @listfile（10 万行 ≤2 s）、链接策略（FR-CMP-05/08/11）——`include/az/fs/{listfile,enumerate}.h` + `src/core/fs/`：7-Zip 双层通配（叶名任意深度 / 路径逐段、Windows 折叠大小写）、隐藏与系统独立排除、确定性遍历（目录先于内容、空目录保留）；`@listfile` BOM 优先、无 BOM UTF-8→ANSI 回退、10 万行远低于 2 s；链接策略默认跳过计数、`--follow-links` 仅文件链接且 `is_within` 限制 base 内、硬链接计数按普通文件存。`utest_fs` 覆盖通配/编码/过滤/链接/端到端建包；无特权 Windows 上符号链接用例 SKIP（T8 覆盖）
- [x] T1.11 解压侧：智能解压判据、覆盖策略机、暂停/取消状态机（≤1 s）、尽力恢复（FR-EXT-01…07；01 §4）——`include/az/extract.h` + `src/core/extract/extract.cpp`：四布局（smart 单根目录直落、多根/单文件套 `<stem>/`；here/named-dir/flat）；五策略 + 会话级 apply-to-all（rename 递增 `name (2).ext`、keep-newer 比对 mtime、ask 经回调、无回调 skip+单次 Warning）；`Control` 状态机在 64 KiB 块边界 checkpoint，取消同时唤醒暂停者、取消非错误（`Report::cancelled`）；失败按条目隔离进 `Report::failures` 并删半截文件。护栏：条目名就地归一 + 符号链接目标（zip 存在载荷里）同判据拒逃逸，UTF-8 名经 `u8string` 构造路径。`utest_extract` 覆盖布局/策略矩阵/取消暂停四路/损坏隔离/三类安全拒绝；`check_extract_interop` 用 Python zipfile+tarfile 独立重演布局规则逐字节比对。zip 索引重建（FR-TOOL-04）与代码页（T1.12）不在本项
- [x] T1.12 代码页处理：UTF-8 标志→启发式（置信度 0.85）→ANSI，`--codepage` 显式指定（FR-EXT-04；01 §7）——`include/az/codepage.h` + `src/core/codepage/codepage.cpp`：链路五步（显式 → 容器 UTF-8 声明 `EntryInfo.name_utf8` → 严格 UTF-8 → 四候选启发式 → ANSI）；双因子打分（结构合法率 + 每语言字频模型的一元/二元命中），档案级按字节加权，置信度 = 最高分、`<0.85` 报 ambiguous 交 T1.14 弹窗；转换走宿主表（Win `MultiByteToWideChar` / POSIX `iconv`），非法字节 → U+FFFD；解压侧在布局前解析名字并在 `Report` 回报代码页/置信度/歧义。`utest_codepage` 钉链路、四语言往返、端到端落地与显式旁路；800 档语料（200/语言，当场生成）经 `check_codepage_interop` 用 Python `metadata_encoding` 第二套表复核，乱码率 0
- [x] T1.13 I/O 层：缓冲/分卷 VolumeStream/临时目录与空间预检/UNC 与占位符（FR-FMT-02/06；01 §6/§8）——`include/az/io/{path,stream,volume,tempdir}.h` + `src/core/io/`：UTF-8↔原生路径与 `\\?\` 长路径、UNC 判定、云占位识别（`io-cloud-placeholder` 警告）与网络目标并发钳 1（接在 update 的 threads）；4 MB 缓冲 `FileReader`（update 磁盘输入已改走）与 `FileWriter`；分卷 `split/discover/join/VolumeReader`（`.001` 与主文件双入口、缺卷报 `io-volume-missing`、zip 字节切分与 `.z01` 如实拒绝），解压多卷走「合并到任务临时目录 + 现有 reader」；`TempDir` 独占锁 + 孤儿清扫 + `ensure_space` 预检 + 零覆写；`utest_io` 覆盖路径/流/分卷/临时空间/端到端双入口与缺卷，`check_volume_interop` 外部校验分片字节契约。7-Zip 原生 `.001` 互操作实测与 zip 多盘写侧留后续
- [x] T1.14 交互事件机制 AZ-CORE-05（NeedsPassword/NeedsOverwrite/NeedsCodepage）（01 §5、ARCH §3.1）——`include/az/interact.h` + `src/core/interact/interact.cpp`：一任务一 `Gate`，`ask` 先登记再发 `Needs*` 事件（带 `prompt` id）后挂起；宿主 `answer`/`answer(id)` 任意线程应答，三结局 Answered/TimedOut/Cancelled，超时由构造参数决定（0=无限等，正数=无人值守截止），机制不发明默认答案；`dismiss_all` 释放等待者、`cancel` 粘滞。事件枚举补 `NeedsCodepage`、`AzEvent` 补 `prompt`。解压侧：冲突策略机接 Gate（同步 Asker 仍保留），代码页歧义经 Gate 询问并把宿主选择落到磁盘，`Control::set_waker` 让停在提问上的任务也能 ≤1 s 取消；`Started` 先于首个提问。密码通道已就绪（事件不含密码），加密 reader 作为生产者属 T2.1。`utest_interact` 覆盖回调内/异线程/按 id 乱序应答、超时后可继续、dismiss、粘滞取消、错误 kind 拒绝、密码不泄入事件 + 解压端到端三例，并对三处接线做过变异验证（忽略应答/取消只丢弃/绕过 Gate 均转红）；全量 ctest 26/26
- [x] T1.15 工具集：benchmark/批量哈希/完整性测试/zip 修复/注释读写（FR-TOOL-01…07；01 §10）——**第一批已完成**：`include/az/tools/{hash,integrity,info}.h` + `src/core/tools/` 提供哈希注册表（crc32/crc64/md5/sha1/sha256/blake3，BLAKE3 产品自持）、完整性测试（与解压共用 `io::open_archive`，失败定位到条目索引）、信息与注释（zip EOCD 读/写/原地 patch，7z/tar 如实拒绝）；`include/az/io/archive.h` 抽出「分卷合并+嗅探+打开」供 `-x`/`-t` 共用。`utest_hash`/`utest_tools` + `check_tools_interop`（Python hashlib/zlib/zipfile 独立复核），并对「忽略 finish 校验」「注释写入空操作」两处变异做过先红后绿验证。**第二批已完成**：`include/az/tools/{benchmark,repair}.h` + `src/core/tools/` 提供基准（三块合成语料固定切 1 MiB 分片，经 codec 注册表 + `JobPipeline` 并行编解码，预热后三轮取中位数，报压缩/解压 MB/s 与压缩率，`to_json`/`to_csv` 导出；口径为内存编解码，对齐 7-Zip Benchmark）与 zip 修复（reader `supports_repair()`：`OpenOptions::recover_index` 下 EOCD/中央目录不可读时全文件扫 local header 重建索引，data descriptor 条目如实不可恢复；`tools::repair` 先验证后写，只把 CRC 与声明尺寸都对上的条目重压进新档，拒绝覆盖原件，报告逐条给索引/名字/错误码，`ok()` 仅在零丢失时为真）。`utest_benchmark`（块形状与比值序、任意线程数下 packed 字节数一致、JSON/CSV 导出、事件与取消、四类请求拒绝、第二 codec）、`utest_repair`（丢 EOCD、坏条目丢弃、完好档案重建、拒绝覆盖、7z 无修复路径、取消、载荷截断、流式条目拒读）为自读回环；`check_tools_interop` 扩展 Python `json`/`csv` 结构与比值复核、`zipfile` 证明坏档不可读而修复档 CRC 全过；全量 ctest 31/31

## T2 · 安全（与 T1 并行，M1 门槛）

- [x] T2.1 7z AES-256 + 头部加密；zip AE-1/AE-2 写入；ZipCrypto 仅读+告警（FR-SEC-01/02；05 §1）——按批次推进，**第一批（zip 侧）已完成**：`include/az/crypto/cipher.h` + `src/core/crypto/cipher.cpp` 提供 `fill_random`/`AesCtr`/`HmacSha1`/`SessionKey`/`pbkdf2_hmac_sha1`（AES 块借 SDK `Aes.c`/`AesOpt.c`，CTR 计数器小端 32 位从 1、HMAC 预置 ipad/opad、KDF 支持长口令与任意输出长度，密钥经 `secure_wipe` 归零）；`zip.cpp` 读侧 AE-1/AE-2（method 99 + `0x9901`，`PayloadStream` Plain/Aes/ZipCrypto 三态，AE-2 置 `has_crc=false`）与 ZipCrypto（PKZIP 流密码、bit3 用 DOS 时间高字节做 check byte，打开成功即 `crypto-weak-zipcrypto` 警告，无 writer 路径）；`zip_writer.cpp` 写侧 AE-1（`CreateOptions::password` 非空才加密，AES-256 + PBKDF2 1000 轮出 66 字节，帧为 `salt|pv|密文|HMAC10`，method 99 + `0x9901` version 1、`version_needed=51`、flag bit0、明文 CRC，目录与零字节成员保持明文，明文缓冲 `secure_wipe`）；7z/tar/单流的 `CreateOptions::password` 一律 `FormatUnsupported`，空密码 `CliOptionInvalid`，缺/错密码 `CryptoWrongPassword`、MAC 不符 `FormatCorrupt`。`tests/utest_zcrypto.cpp` 六组用例（往返、原始字节断言、错密码、AE-2 变异档、MAC 篡改、自建 ZipCrypto 档、空密码拒绝）全绿；`tools/check_zip_crypto.py` 用纯 Python AES/hashlib 独立解码，并与 libarchive `--passphrase` 交叉比对，已注册 `check_zip_crypto`（DEPENDS `utest_zcrypto`），全量 ctest 41/41。**第二批（7z 侧）已完成**：`crypto` 层新增 `AesCbc`（SDK `Aes.c`，16 字节块、CBC 加/解密分块流式）与 `sevenz_kdf_sha256`（按 `CKeyInfo::CalcKey` 单次 SHA-256 迭代，口令按 7-Zip 的 UTF-16LE 编码喂入，`cycles=0x3F` 走 raw key，>24 轮拒绝）；写侧 `sevenz_writer.cpp` 把每个 folder 追加 AES coder（`[AES, main]`、bond `{1,0}`、unpack `[压缩后, 明文]`、随机 IV、零填充到 16 字节、不写 pack CRC），`-mhe` 风格把明文头 LZMA1 压缩后再 AES 成 `kEncodedHeader`（pack 流随数据区落盘、PackPos 按字节计）；`CreateOptions::encrypt_header` 选择头部加密，空密码 `CliOptionInvalid`，BCJ2+密码 `FormatUnsupported`。读侧新增 `src/core/format/sevenz_crypto.cpp`：自持 7z 头解析（PackInfo/UnpackInfo/SubStreams/FilesInfo 原始段保留）、`kEncodedHeader` 先 AES 解密再解 LZMA1/LZMA2 出明文头、逐 AES folder 流式解密并重写为无 AES 的临时档，`sevenz.cpp` 接 `OpenOptions::password` 与懒解密（内容加密先列名、取条目时才解密；头部加密 open 即要求密码），缺密码报 `CryptoHeadEncrypted`、错密码/解出非头报 `CryptoWrongPassword`。`tests/utest_z7crypto.cpp` 覆盖 writer 往返（内容/头部）、缺/错密码与真实 7-Zip 26.01 双语料（`sevenz_7z_aes_content.7z`/`sevenz_7z_aes_header.7z`，口令 `aurora-7z-aes-test`）；`tools/check_7z_crypto.py`（ctest `check_7z_crypto`，DEPENDS `utest_z7crypto`）用真实 7-Zip 解我们的内容/头部加密产物并逐字节比对，全量 ctest 43/43。RAR5 加密读仍取决于 unRAR 源码/语料（T1.7）
- [x] T2.2 路径净化单点 `sanitize_path()` + 安全样本集 100% 拦截 CI 门禁（FR-SEC-03；05 §3）——`include/az/fs/sanitize.h` + `src/core/fs/sanitize.cpp`：`sanitize_path(root, name)` 返回 `SafePath{name, full}`，词法拒绝 NUL/空名/前导 `/`（含 UNC、`\\?\`、`\\.\`）/盘符/任意 `..`/ADS（仅 `::$DATA` 归一），再 `weakly_canonical` 复核目标在 root 内，既有符号链接目标与多硬链接普通文件直接拒绝；`link_target_escapes()` 集中链接目标判据。解压侧每个条目、重命名新名与符号链接目标，更新侧 update/add/delete 名称，以及 zip/7z/tar writer 的 `add()` 全部走同一函数（写档前拒绝非法名，解压违例逐条进 `Report::failures` 不中断）。样本：`tools/make_path_escape_corpus.py` 生成 `tests/corpus/path_escape_cases.tsv`（334 拒绝：traversal 70/absolute 53/UNC 51/drive 50/ADS 55/link-target 55，每类 ≥50；22 正样本），`utest_pathsafe` 逐条断言 100% 拒绝并实测 root 外符号链接/多硬链接目标，`check_path_security`（DEPENDS `utest_pathsafe`）复核分类计数/去重/正样本。全量 ctest 45/45（含 ACP=65001 下 code page 端到端与 `utest_interact`）。句柄级 TOCTOU 写入（`CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT)` / `O_NOFOLLOW`）列为后续加固
- [x] T2.3 `SecureBuffer` 密码生命周期 + 日志/转储/事件流排除审计（FR-SEC-05；05 §4、I-4）——`include/az/crypto/password.h` + `src/core/crypto/password.cpp`：唯一秘密载体，构造即拷入自有分配，`clear`/重赋值/析构先 `secure_wipe`（Win `SecureZeroMemory` / POSIX volatile 写循环，防优化）再释放，`clear` 保留分配以便测试观测归零并复用容量；`VirtualLock`/`mlock` 页锁定尽力而为，失败只降级为「可能入页文件」，不削弱清零。禁拷贝禁移动（`shared_ptr` 共享同一缓冲，不复制字节），无 `text()`/无 `operator<<`/无字符串转换；`az::log::Logger` 的 `SecureBuffer` 重载 `= delete`；`JobSpec::to_json()` 永不输出密码，`jobspec_from_json()` 见 `password` 键即拒（journal 快照同源，一并覆盖）；`interact::Answer` 的密码通道改为 `shared_ptr<SecureBuffer> secret`，Gate 只暂存指针，缺 secret 的 Password 应答按 `CliOptionInvalid` 拒绝。`utest_secure` 编译期钉死五类出口不可表达（流/事件字段/日志/字符串构造/拷贝移动），运行期验逐字节归零、assign 扩容、JSON 无秘密、Gate 同一指针；`utest_interact` 密码用例改缓冲通道并补「无缓冲拒绝」。转储内存区过滤（`MiniDumpWriter` 参数）属 T7.4、CLI `-p` 历史风险提示属 T4.4，本项只做类型强制面
- [x] T2.4 CSPRNG 接入 pa 层（SRS §3.4）——`crypto::fill_random` 在 az_core 直连 `BCryptGenRandom`（Win）/内核熵设备（POSIX），无熵源即报错不降级到用户态 PRNG；`pa::fill_random` 改为转发同一实现（不再返回 `EngineNotImplemented`），`bcrypt` 导入库只挂在 az_core（mprotect 与 `VirtualLock` 等仍归 az_pa）。T2.1 写侧的 salt 已消费该接口
- [ ] T2.5 P1/P2：密码强度指示、可执行告警清单、DPAPI 密码库、临时擦除（FR-SEC-04/06/07/08；05 §2/§5/§6/§7）

## T3 · azapi 适配层（M1）

- [x] T3.1 C ABI：`az_job_from_json/validate/execute/cancel/answer`、句柄与 UTF-8 约定（ARCH §3.2）
- [x] T3.2 JobSpec Schema `az.jobspec.v1` 评审冻结 + 双向序列化器（DESIGN AZ-DES-01）——`codespec/schemas/az.jobspec.v1.schema.json` + `codespec/specification/07-jobspec.md` 冻结 31 键；`JobSpec::to_json()` 规范形（固定顺序、全键默认值、密码永不出现），`jobspec_from_json()` 严格语法/类型/必填/未知键/重复键/尾随内容，`utest_jobspec` 覆盖默认与全字段往返、逐类拒绝、枚举与 validate 分层；`check_jobspec_schema` 门禁核对 schema/writer/reader 键序与 JSON 类型一致。后续新增字段/动作一律升级 schema id
- [x] T3.3 COM 薄封装（供 azshext）（ARCH §3.2）——`include/az/shell/host.h` 把菜单动作编译为 JobSpec（纯函数，500 项 O(n) 无阻塞）；`include/az/shell/api_host.h` + `src/shell/api_host.cpp` 以 `LoadLibraryW`/`dlopen` 动态解析 13 个 C ABI 导出（version/schema/validate/from_json/execute/start/wait/status/id/cancel/answer/free/last_error），`unload` 释放且不静态链接引擎；CMake 新增共享目标 `azapi`（`AZ_API_SHARED`/`AZ_API_BUILDING`），`az_shell` 不再链 `az_api`；`utest_shell` 覆盖菜单表与真实 DLL 加载/执行/卸载/重载，全量 48/48。COM 接口本体（IContextMenu3/IExplorerCommand/IDropTarget）仍属 T6.1/T6.2

## T4 · CLI（M1）

- [x] T4.1 au::cli 声明表（动作互斥组 + 12 动作 + 18 选项）+ `validate(spec)`（02 §2/§3；FR-CLI-01/02）——声明表移入 `src/cli/spec.{h,cpp}` 的 `az::cli::command_spec()` 静态对象（解析器按地址借用），11 个动作互斥组 + `-?/--help` early view 共 12 动作；V1.4 短名冻结（`-l/-d` 属动作、级别 `-z`、`--dict` 仅长）；选项覆盖表 6-2 全量并含 preset/codepage/progress/log/post-action/extract-mode/`--no-*` 扩展；`aurora::cli::validate(spec)` 启动期执行。`utest_cli` 钉住 validate、12 动作、互斥关系、长短名唯一性与冻结位、选项词汇/枚举、两个位置槽；CLI 冒烟 `-l/--help` 通过
- [x] T4.2 规则校验层：连写首位动作、末位取值复检、last-wins 告警、`--no-` 别名对（02 §2 表；SRS 6.1 规则二/三/四）——`src/cli/rules.{h,cpp}` 在 `parse` 前扫描原始 argv：混合短组首位必须是动作（单个/同字母重复/带值短项豁免→`cli-action-required` 7）；`-z5n` 这类取值吞噬余部按 `Int` 完整整数复检（→`cli-option-invalid` 7）；重复的单值选项先归并为最后一次（规避 au::cli 对 arity=1 重复直接报错）再解析，并对被覆盖项向 stderr 发 last-wins 警告，`-v/-include/-exclude` 计数/列表重复静默；`--solid` 与 `--no-solid` 由声明表互斥组拒绝；`--` 之后原样保留。`utest_cli` 覆盖短组、末位取值、归并与告警；CLI 冒烟 `--level 3 --level 9`、`-vf`、`-z5n`、`-az5`、`-vv` 均符合预期
- [x] T4.3 退出码映射表 + 全码触发用例（FR-CLI-03；02 §5）——新增 `include/az/exit_map.h` + `src/core/exit_map.cpp` 作为唯一映射表：CLI/JobSpec 四码→7、`FormatCorruptPartial`/`CryptoWeak`→1、`OutOfMemory`→8、`CancelledByUser`→255、其余致命→2，`exit_name()` 提供稳定标签；`src/core/task/runner.cpp` 删除本地 `exit_for` 改用共享表，`utest_exit` 遍历全部 19 个 `AzErrorCode` 逐码断言并检查 7/8/255 数值，另用预取消任务与缺失档案分别实际触发 255/2；CLI 冒烟实测 0（add）、1（损坏档恢复性解压）、2（缺失档 list）、7（无动作），8/255 由单测与 T3.1 取消用例覆盖
- [x] T4.4 密码三途径（交互回显禁用/--password-file/-p WARN）（FR-CLI-04；02 §6）——三途径全部经 `SecureBuffer`，密码永不进入 JobSpec JSON。API 新增 `az_job_set_password(task, utf8, length, err)`：仅 ready 句柄可附加（空句柄/长度非零但指针空/已 start → `AZ_COMMAND_LINE`），字节一次性拷入 `SecureBuffer`，`bad_alloc` → 8；`ApiHost` 增加同名绑定，动态表 14 个导出。CLI 新增 `src/cli/credentials.{h,cpp}`：`--password-file` 以 `file_size` 检查 ≤64 KiB、二进制读、剥离**一个**末尾 LF（及其前 CR）、临时 string 读完即 wipe；交互提示 Windows `ReadConsoleW` 逐字符并关闭 `ENABLE_ECHO_INPUT`（退格处理、宽字符转 UTF-8），POSIX 关 `ECHO`，stdin 重定向时回退 `getline`。声明表 `--password/-p<pwd>` 为 exactly_one，新增 long-only `--password-prompt`；规则层把裸 `-p`（独立 token 或短组末位，无 attached 值）改写为 `--password-prompt`，**绝不吞下一个 token**（避免把档案名当密码）。`acquire_password` 优先级 `--password-file` > 显式内联值（stderr 一次性告警「visible in the process list」）> 交互；`real_main` 改为 `az_job_from_json → az_job_set_password → az_task_start → az_task_wait`。`utest_api` 覆盖空句柄/空指针拒绝、ready 附加、start 后拒绝、错密码 `AZ_FATAL`、正确密码 `AZ_OK`；`utest_shell` 经 DLL 表复测 `set_password`；`utest_cli` 覆盖 LF/CRLF/嵌入换行剥离、64 KiB 上限、缺失文件，以及裸 `-p` 归一化。CLI 冒烟（`sevenz_7z_aes_header.7z`，口令 `aurora-7z-aes-test`）：无密码 2、内联 0+告警、密码文件 0、裸 `-p` 管道 0、`-p` 前置档案 0；全量 ctest 50/50。真实控制台无回显路径待手工终端复核
- [x] T4.5 @listfile、--stdin/--stdout、--json（schema 版本化）、--progress/--log（FR-CLI-05/06/07；02 §4）——`@listfile` 由 `src/cli/listfiles.{h,cpp}` 在 JobSpec 编译前展开（仅一层，文件内 `@` 按字面量；BOM/编码走 `fs::read_list_file`，缺失文件映射 I/O 退出码，裸 `@` 报 `cli-option-invalid`）。`--stdin` 由 `src/cli/stdin_stage.{h,cpp}` 以 64 KiB 块把 stdin 落到临时文件（Windows `_O_BINARY`、析构删除），runner 把单条目名改成档案主干；仅 `-a` 可用且不接受额外输入，空流也允许。`--stdout` 仅 `-x/-e`，runner 直接流式写 stdout，要求档案恰好一个普通文件条目（单流 gz/zst 或单文件 tar/zip），多条目报 `cli-option-conflict` 7；CLI 先切 stdout 二进制，banner/摘要全部抑制，失败写 stderr。`--json` 仅 `-l/-t/-i`：runner 手写 `az.list.v1`/`az.test.v1`/`az.info.v1`（不引 aurora），`codespec/schemas/` 三份 schema 固定键集/类型；`tools/check_cli_json.py` 用内置最小校验器逐个 spawn CLI 验证单行 JSON 与 schema。`--progress` 新增 `src/cli/progress.{h,cpp}`：`auto` 按 stderr tty 自动 none，`bar` 画 24 列文本条（100 ms 节流、写 stderr），`--log` 经同一回调逐事件写 logger（日志模式最低级别提升到 info）。顺带修复 `az_task_start` 未把引擎 `EventStream` 桥接到 C 回调的问题：现在 `utest_api` 断言 test 任务的 progress 到达回调且 terminal 事件只发一次。`tools/check_cli_streams.py` 覆盖 `--stdin`→`--stdout` 字节往返、条目命名与多条目冲突；全量 ctest 52/52
- [x] T4.6 UTF-8 控制台输出与 UTF-8 argv 重取（FR-CLI-09）——`src/cli/main.cpp` 在 Windows 入口先 `SetConsoleOutputCP(CP_UTF8)` + `SetConsoleCP(CP_UTF8)`，再用 `GetCommandLineW`/`CommandLineToArgvW` 重取命令行并逐参数转 UTF-8（CRT 的 ACP argv 不再参与解析；`shell32` 仅 CLI 链接）。同步修掉路径链路的 ANSI 泄漏：`include/az/io/path.h` 新增 `io::fopen_utf8`（Windows `_wfopen` + 长路径前缀，POSIX `fopen`），zip/7z/tar/单流 writer 与 reader、update 探测/替换、logger 追加、列表文件读取全部改走它，7z SDK 读侧改 `InFile_OpenW`；`fs::enumerate` 的根/base/链接判据改用 `io::to_path`，条目名与 `EnumEntry::path` 改用 `io::to_utf8` 并归一 `/`。`tools/check_cli_unicode.py` 用 emoji+CJK 文件名（CP936 不可表示）对 zip/7z/tar 三格式 spawn CLI：建包、`-l --json` 条目名逐字节相等、文本 listing 为 UTF-8、`-e` 解出同名同内容；同时修掉 `utest_interact` 双 worker 用例对注册顺序的竞态假设（先等第一个挂起再起第二个）。全量 ctest 53/53
- [x] T4.7 短指令保留字登记表 `docs/cli-reserved.md`（02 §3；SRS 规则六）——登记 23 个已占用短位（12 动作 + 10 选项 + 内置 `-V/--version`）、仅长清单与历史决议；`-?/--help` 按声明表类别记为选项（早期视图），`-p` 注明裸用时归一为 `--password-prompt`。新增 `tools/check_cli_reserved.py`：正则解析 `src/cli/spec.cpp` 的 `action_option/flag_option/value_option/enum_option/int_option` 调用，提取短位、类别、长名，与文档表逐项比对并检测声明重复；`-V` 作为框架内置特例补入。已接入 ctest `check_cli_reserved`
- [x] T4.8 AURORAZIP_OPTIONS 注入（P2）（FR-CLI-10；02 §7）——新增 `src/cli/env_options.{h,cpp}`：shell 式切分（空白、单引号字面、双引号内 `\"`/`\\`、引号外反斜杠、空引号 token），未闭合引号/尾反斜杠报 `cli-option-invalid` 7。策略护栏按声明表识别动作短/长名并拒绝 `-a/--add/-?/-V/--help/--version`，拒绝位置参数与 `--`；按 OptionSchema arity 跳过选项值（`--threads 2` 的 `2` 不会被当位置），负数值不误判。`main.cpp` 在规则层前读取环境值，把 token 插到 `argv[0]` 与用户参数之间，显式参数因 last-wins 覆盖策略默认。`utest_cli` 覆盖切分/拒绝矩阵；`tools/check_cli_env.py` spawn CLI 验证策略 `--json` 生效、策略 `--level 9` 被显式 `--level 1` 覆盖后档案 SHA-256 一致、四类违规均 7；接入 ctest `check_cli_env`
- [x] T4.9 GUI/CLI 一致性回归：双路径 SHA-256 对比进 CI（FR-CLI-08；02 §8）——新增 `tools/check_cli_consistency.py`：同一输入分别走 CLI（`aurorazip -a cli.zip payload.txt`，格式由扩展名推断）与 GUI 实际使用的共享路径（`azapi.dll` 的 `az_job_execute` + 同一 `az.jobspec.v1` 文档：`action=add/archive=gui.zip/inputs=[payload.txt]/format=zip`），两边完成后逐字节 SHA-256 比对，任何 JobSpec 编译默认值、格式推断或 writer 路径漂移都会使摘要分叉；门禁已接入 ctest `check_cli_consistency`

## T5 · GUI（M1）

- [ ] T5.1 应用骨架：App 启动、单实例、关窗闸门、主题钉档与跟随系统（03 §1；FR-GUI-08）
- [ ] T5.2 主窗口布局：侧栏 TreeView + 条目区 Splitter + 详情面板（03 §2；FR-GUI-01）
- [ ] T5.3 LazyList 虚拟列表 + 排序 permutation + 增量搜索（10 万条目验收）（03 §3 AZ-GUI-02；FR-GUI-02）
- [ ] T5.4 压缩向导（Stepper 分区 + CLI 命令反显 + 高级折叠）（03 §4；FR-GUI-04）
- [ ] T5.5 任务中心 TaskDock（进度/ETA/暂停/取消/并发队列）（03 §5；FR-GUI-05）
- [ ] T5.6 密码弹窗/覆盖对话框（交互事件对接，双错误码文案）（03 §4；FR-EXT-09/03）
- [ ] T5.7 拖出即解压/拖入即压缩（begin_system_drag + on_drop）（03 §4；FR-GUI-03）
- [ ] T5.8 错误汇总面板 + 通知（1000 文件零丢失聚合器）（03 §5；FR-EXT-10）
- [ ] T5.9 设置中心全页签（关联/右键/路径/线程/语言/主题）（03 §6；FR-GUI-07）
- [ ] T5.10 i18n：MessageId 词表（zh-CN/en），语言即改即生效（03 §7；FR-GUI-09、NFR-L10N）
- [ ] T5.11 无障碍：键盘链 + UIA 语义 + 对比度令牌（03 §7；FR-GUI-12、NFR-ACC）
- [ ] T5.12 P1：预览窗格、最近/收藏、崩溃恢复对账 UI、属性面板、空态文案（FR-GUI-06/10/11/13/14）

## T6 · Shell 集成与平台层（M1）

- [ ] T6.1 azshext.dll：COM 出口骨架、动态加载 azapi、explorer 内禁重活（04 §1、ARCH §1）
- [ ] T6.2 经典右键菜单全项（含多选/混合选择 500 项无超时）（04 §2；FR-SHL-01/03）
- [ ] T6.3 Win11 IExplorerCommand 二级 + 图标 + 回退（04 §3；FR-SHL-02）
- [ ] T6.4 文件关联声明候选（不抢默认）+ 拖程序图标（04 §4；FR-SHL-04/05、SRS §6.3）
- [ ] T6.5 pa 门面：时间戳/扩展属性/CSPRNG/DPAPI/通知/占位符（04 §5）
- [ ] T6.6 P2：IPreviewHandler、任务工作进程隔离（04 §4、ARCH §1）

## T7 · 部署与更新（M1 尾 → M2）

- [ ] T7.1 MSI（x64/ARM64、Per-user/machine、/S 静默）+ 便携版目录包（04 §6.4；FR-DEP-01/02/03）
- [ ] T7.2 卸载清理序（关联→COM→journal→配置询问保留）（04 §6.4；FR-DEP-05）
- [ ] T7.3 updater 进程 + 清单验签 + 企业策略键（04 §6.4；FR-DEP-04）
- [ ] T7.4 崩溃报告/匿名统计模块（默认关、可编译期移除）（ARCH §6；FR-DEP-06/08）
- [ ] T7.5 包体门禁：安装包 ≤ 20 MB 构建期断言（DESIGN §7.3）

## T8 · 质量与验收（贯穿）

- [ ] T8.1 引擎单测 ≥ 70%，golden 交叉互解语料对（01 §9；表 2-3/8.2）
- [ ] T8.2 互操作矩阵自动化（7-Zip/WinRAR/Bandizip/内置 zip × 格式）（SRS 8.2）
- [ ] T8.3 模糊测试：每格式 72 h 基线（azfuzz 接入 CI 夜间）（SRS 8.4）
- [ ] T8.4 性能基准：表 5-1 全部指标 + 三档机型 + Silesia/中文语料（01 §10、ARCH §9）
- [ ] T8.5 安全走查与代码页样本回归进发布门槛（SRS 8.5）

## T9 · M2/M3 追加项

- [ ] T9.1 SFX 创建（图标/提示注入）（FR-FMT-03；01 §8）
- [ ] T9.2 zip 分卷/恢复记录完善、格式转换、分卷合并（01 §10；FR-TOOL-05/06）
- [ ] T9.3 NTFS ACL、注释写入、完成后动作、病毒扫描钩子（FR-CMP-07/12/14、FR-EXT-08）
- [ ] T9.4 macOS/Linux pa 与 Shell 对应集成、同源构建矩阵扩展（04 §5/6.1；Q1 M3）
- [ ] T9.5 繁中/日/韩语料（FR-GUI-09 P1）

## 推荐推进顺序

T0 → T1.1–T1.4 + T2.1–T2.4 + T3（引擎+安全+ABI 是其余一切的依赖根）→ T4 与 T5 并行（一致性回归 T4.9 紧随其后）→ T6 → T7 → T8 持续。每里程碑出口标准按 SRS 表 9-1。
