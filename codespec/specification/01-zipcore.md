# 分册 01 · 核心引擎 zipcore 设计

> 上位：[../DESIGN.md](../DESIGN.md)、[../ARCHITECTURE.md](../ARCHITECTURE.md)。
> 覆盖需求：FR-FMT-*、FR-CMP-*、FR-EXT-*（引擎侧）、SRS §7。
> 不变量：零 UI 依赖（I-1）；一切失败经 `Result<T>`（无异常跨 ABI）。

---

## 1 内部结构

```text
src/core/
  include/az/
    jobspec.h  task.h  events.h  error.h  result.h
    format/    # 容器抽象与注册表
    codec/     # 算法封装
    crypto/    # 加解密（分册 05）
    fs/        # 路径净化、通配、代码页、长路径、链接策略
    io/        # 缓冲流、分卷流、临时空间、进度计量
  format/  codec/  fs/  io/  task/   # 实现
```

目录布局镜像 aurora 的「公共头只放声明、实现下沉 src/」约束（aurora:SPECIFICATIONS.md §4.3）。

## 2 容器抽象与格式注册表（FR-FMT）

### AZ-CORE-01 · 双向抽象

```cpp
// 读侧
class IArchiveReader {
public:
  virtual Result<std::vector<EntryInfo>> list() = 0;          // 条目元信息
  virtual Result<DecompressSink> open_entry(size_t idx, const PasswordRef&) = 0;
  virtual Result<ArchiveMeta> meta() const = 0;               // -i/--info 数据源
  virtual bool supports_repair() const;
};
// 写侧
class IArchiveWriter {
public:
  virtual Result<void> add(const EntryInfo&, ByteReader&) = 0;
  virtual Result<void> finish() = 0;                          // 中央目录/收尾
};
```

`FormatRegistry` 以字符串格式 ID 注册（`7z/zip/tar/gz/…`），嗅探入口 `probe(header_bytes, path_hint)` 按魔数→扩展名次序。设计与 aurora 的压缩编解码器注册表同构但相互独立（aurora:specification/01-core.md §12；DESIGN.md AZ-DES-03 结论）。

**落地形态**（TASK.md T1.2，`include/az/format/archive.h` + `registry.h`）：`open_entry` 返回 `Result<unique_ptr<DecompressSink>>`，`DecompressSink` 为 pull 式（`read(out, want, got)` → `finish()` 内校验条目 CRC），使 io 层掌握缓冲与取消检查节奏；`add` 收 `ByteReader&` 与伪代码一致。注册表把 `can_create/can_extract` 作为**注册期校验**：给 RAR 等 caps 禁创建的格式注册 writer 会被拒绝，返回 `format-unsupported`（能力表仍是唯一事实源，绕过需同时改动冻结表与 SPEC 行，属评审可见变更）。`register_builtin_containers()` 按落地进度逐个注册：T1.3 起 7z、T1.4 起 zip、T1.5 起 tar 与 gz/bz2/xz/zst 单流的 reader 与 writer 均已注册，宽解压集按批次注册（T1.6 首批 cab/rpm/deb、第二批 iso/cpio/ar、第三批 msi、第五批 chm 与第六批 wim 已注册，T1.7 起 RAR4/RAR5 经 unRAR 只读注册，nsis/inno/dmg/vhd 仍不注册），未注册者使流水线如实报「该方向未落地」而非写出半成品档案。writer 同样只经 `FormatRegistry::create_writer()` 到达，密码/AES 与分卷等未落地能力在创建期如实拒绝。reader 只经 `FormatRegistry::open_reader()` 到达（I-2），加密档与无 AES 路径的密码请求回报 `crypto-head-encrypted`，不静默降级。

- **RAR 只有 reader 实现**（T1.7，`src/core/format/rar.cpp`）：注册表类型系统上不存在 `rar` 的 writer 条目——「不支持创建 RAR」（SRS 表 3-4/Q5）在结构上不可表达，而非运行时拒绝。适配器对 unRAR 7.1.6 的推式 DLL 面（`RAROpenArchiveEx`/`RARReadHeaderEx`/`RARProcessFile`）包成拉式 reader：`list()` 以 LIST 模式走头链；`open_entry(idx)` 以 EXTRACT 模式重开、顺序 `RAR_SKIP` 到目标（solid 档因此仍正确，代价是 O(N)）；抽取只落任务 `TempDir` 且强制目标名 `payload.bin`，条目名不参与路径构造（I-5）；`FileNameW` 统一转 UTF-8，RAR4 OEM/ANSI 与 RAR5 UTF-8 走同一路径；多卷集合与链接条目如实报 `format-unsupported`。
- 解压宽格式集（FR-FMT-05 附录 A 的 40 余种）多数只注册 reader。

### AZ-CORE-02 · 能力矩阵

每个格式以 `FormatCaps` 声明能力：`can_encrypt_content / can_encrypt_names / solid / volumes / metadata_acl / max_entry / streaming`。上层（向导、CLI 参数校验）据此做参数合法性预检——如 `-p` 对 tar 报 `option-unsupported-for-format`（退出码 7）。

## 3 压缩流水线（FR-CMP）

### 3.1 数据流

```text
枚举(通配/列表文件/链接策略) → 过滤(排除/隐藏/系统) → 预扫描(估算/内存配比)
  → 输入调度(solid 分组 / 单文件分块) → 过滤器链(BCJ2 等按格式) → codec 并行压缩
  → 加密层(AES-256) → 容器封装 → 输出(分卷切割/临时目录/直接目标)
```

- **两级并行**（FR-CMP-04）：多文件按 solid 块粒度并行（worker=file×chunk）；单大文件按字典窗口分块并行压缩后拼接（LZMA2 天然支持 chunk；zstd 用独立帧）。8 核加速比 ≥ 4 的目标通过「分块边界对齐压缩块 + 无共享热锁」达成；线程默认=物理核数，`-j` 可覆盖。
- **背压**：流水线各级为有界队列（深度=线程数×2），I/O 线程与压缩线程分离，内存占用可控（NFR-PER ≤ 512 MB 稳态；1 GB 字典档在预扫描时按 `dict × threads × 1.2` 提示，FR-CMP-02）。
- **集成/自研双轨**（SRS Q3 混合策略）：codec 层对每个算法定义 `ICodecBackend { builtin, optimized }` 两实现，编译期 feature 宏 + 运行期开关选择；MVP 全部走 builtin（7z SDK/zstd/lz4/brotli 官方实现），ARM64 NEON 与 zstd 容器打包优化在 M2 起按基准结果逐项替换。
  - **7z SDK 已落地形态**（TASK.md T1.3 第一步）：ip7z/7zip 官方源码 tag 26.06（与 FR-FMT 互解基线同版本），`cmake/AddThirdParty.cmake` 自编译 7 个 public-domain `C/*.c`（LzmaLib/LzmaEnc/LzmaDec/LzFind/LzFindOpt/Alloc/CpuArch），`Z7_ST=1` 单线程模式在预处理层裁掉全部 Mt*/Threads 路径；`src/core/codec/backend_lzma.cpp` 封装为 `az::codec` 的 `lzma` 后端（AZ_HAVE_LZMA 门控，未链接即空注册）。单流框架采用自描述的 `.lzma`（FORMAT_ALONE：5 字节 props + 8 字节 size + 流），props 恰为 `LzmaDec_Allocate` 输入，解码无需带外参数。**LZMA2 不在 codec 层做单流**——raw LZMA2 的字典 prop 是带外参数，其正确位置是 7z 容器头（T1.3 后续批次随容器一起落地）。golden 交叉：`tools/make_lzma_corpus.py` 以 liblzma 产 `tests/corpus/lzma1_py_200000.lzma`，`utest_lzma` 断言 SDK 解码字节级一致（外部实现编码 → 本实现解码，FR-FMT-01 验收的单向对已建立；7-Zip 26.06 二进制互解待 CI 装 7z 后补 T8.2）。
  - **7z 容器 reader 已落地形态**（TASK.md T1.3 读侧）：同一 26.06 SDK 再编译 17 个 public-domain `C/*.c` 解析/解码源（`7zArcIn/7zDec/7zBuf/7zBuf2/7zCrc/7zCrcOpt/7zStream/7zFile/7zAlloc/Lzma2Dec/Bcj2/Bra/Bra86/BraIA64/Delta/Ppmd7/Ppmd7Dec`），仍 `Z7_ST=1`；`src/core/format/sevenz.cpp` 通过 `SzArEx_Open/Extract` 提供 solid、LZMA/LZMA2/PPMD/BCJ2/Delta/Copy 的只读路径，`AZ_HAVE_7Z_CONTAINER` 未链接时注册空操作。条目名 UTF-16LE→UTF-8、`SzArEx_IsDir` 目录类型、mtime/属性与 `DecompressSink::finish()` 条目 CRC 校验一并落地；AES-256 已在 T2.1 第二批接入（见下），RAR 仍结构性缺席。golden 交叉：`tools/make_7z_corpus.py` 以 bsdtar/libarchive 产 `tests/corpus/sevenz_la_4files.7z`（4 条目：3 文件 + 1 目录），`utest_7z` 断言列目录、逐条目字节一致、CRC、元数据与损坏/密码拒绝路径（外部实现编码 → 本实现解码）。
  - **7z 容器 writer 已落地形态**（TASK.md T1.3 写侧）：再编译 3 个 public-domain 编码源（`Lzma2Enc/Ppmd7Enc/Bcj2Enc`），并开启 `Z7_PPMD_SUPPORT=1` 使读侧能解码 PPMD 产物。`src/core/format/sevenz_writer.cpp` 按 DESIGN.md AZ-DES-03 自持 7z 头封装（SDK 的 C 层没有容器写入 API）：明文头 + StartHeader/包流/子流 CRC；`Copy/LZMA/LZMA2/PPMD/BCJ2` 与 `solid/solid_block` 分组；UTF-16LE 名称、FILETIME mtime、目录与空文件位图；无 folder 的空档案省略 MainStreamsInfo（零 folder 的该段会被 libarchive 判 malformed）。BCJ2 按 7zFormat.txt 的固定四 coder 结构（JUMP/CALL/MAIN + BCJ2，packed index `{2,6,1,0}`，绑定对数不落盘）编码。AES 属 T2.1 第二批（见下）；分卷与注释不在本批范围：创建期拒绝未知 codec、越界 level 与分卷。T1.8 起编码阶段跑在有界流水线上（见下方「压缩流水线已落地形态」），载荷缓冲仍在内存，有界落盘待 T1.13。反向 golden：`tools/check_7z_libarchive.py`（ctest `check_7z_libarchive`，依赖 `utest_7z`）用 libarchive 解出全部 codec × solid 组合并逐字节比对，与读侧构成 FR-FMT-01 双向闭环。
  - **7z AES 已落地形态**（TASK.md T2.1 第二批）：`src/core/format/sevenz_crypto.cpp` + `sevenz.cpp` 读侧、`sevenz_writer.cpp` 写侧。写：每个 folder 在压缩 coder 前追加 AES（`[AES, main]`、bond `{1,0}`、unpack `[压缩后, 明文]`），随机 IV 进 coder props（`53 0F` + IV，cycles=19、salt 空），CBC 加密后零填充到 16 字节，pack CRC 整段省略；`CreateOptions::encrypt_header` 时明文头 LZMA1 压缩后 AES 成 `kEncodedHeader`（pack 流落在数据区、PackPos 按字节计）。读：自持 StreamsInfo/FilesInfo 解析，encoded header 先 AES 解密再解 LZMA1/LZMA2；内容加密逐 folder 流式解密并重写为去掉 AES 的临时档（PackPos 归零、pack 尺寸重排、SubStreams/FilesInfo 原字节保留）；`OpenOptions::password` 懒解密，缺密码 `CryptoHeadEncrypted`、错密码 `CryptoWrongPassword`。BCJ2+密码、多 pack-stream folder 创建/读取均 `FormatUnsupported`。golden 双向：`utest_z7crypto` 自读回环 + 真实 7-Zip 26.01 内容/头部双语料，`tools/check_7z_crypto.py`（ctest `check_7z_crypto`，依赖 `utest_z7crypto`）用 7-Zip 反向解自研双档并逐字节比对。
  - **zip 容器读写已落地形态**（TASK.md T1.4）：容器结构全部产品自持（`src/core/format/zip.cpp` / `zip_writer.cpp`，`AZ_HAVE_ZLIB` 门控），codec 经 `az::codec` 注册表取 zlib/bzip2 后端。读侧：EOCD 反向扫描 + ZIP64 定位、中央目录逐条目解析、Store/Deflate/BZip2、UTF-8 标志名（非 UTF-8 名原样传递，启发式检测是 T1.12）、0x5455 扩展时间戳优先于 DOS 时间、Unix 外部属性与 S_IFLNK 符号链接。加密条目按有效方法分派：WinZip AE-1/AE-2（`0x9901` 扩展，method 99）与 ZipCrypto 读侧已随 T2.1 第一批落地（`crypto::AesCtr`/`HmacSha1`/`pbkdf2_hmac_sha1` + 文件作用域 `PayloadStream`），缺/错密码报 `CryptoWrongPassword`、MAC 不符报 `FormatCorrupt`、ZipCrypto 打开成功即发 `crypto-weak-zipcrypto` 警告。写侧：名称一律 UTF-8 + 标志位（FR-FMT-07）、DOS 时间 + 0x5455 扩展时间戳（mtime 秒级精确回读）、按需 ZIP64 升级（条目 4 GiB/条目数 65535/目录偏移越界触发）、压缩膨胀时回退 Store、目录带尾斜杠且 reader 剥离归一；`CreateOptions::password` 非空时按 AE-1 包装（method 99 + version 51 + flag bit0，明文 CRC 保留），目录与零字节成员保持明文。golden 双向：`tools/make_zip_corpus.py` 以 Python zipfile 产 `tests/corpus/zip_py_5files.zip`（5 条目，含 UTF-8 旗标名与目录）；`tools/check_zip_interop.py`（ctest `check_zip_interop`，依赖 `utest_zip`）用 libarchive + Python zipfile 两个独立解析器反向逐字节比对。加密另立 `tools/check_zip_crypto.py`（纯 Python AES/hashlib + libarchive `--passphrase` 三方交叉）。分卷与注释仍不在本批范围，创建期如实拒绝；档案修复（FR-TOOL-04）见 §10。
  - **tar 容器读写已落地形态**（TASK.md T1.5）：512 字节头格式产品自持（`src/core/format/tar.cpp` / `tar_writer.cpp`，无第三方依赖）。读侧：ustar（POSIX 与 GNU 两种 magic 拼写）+ PAX 0 'x'/'g' 扩展头（path/size/mtime/linkpath 覆盖）+ GNU 'L'/'K' 长名载体 + base-256 大数值；file/dir/symlink/hardlink 类型映射，目录名剥尾斜杠归一（与 7z/zip reader 语义一致），载荷只对 file 提供。写侧：短 ASCII 名走 ustar（prefix 拆分仍可容下则不扩展），长路径与非 ASCII 名自动写 PAX 0 `path=` 记录（记录长度字段迭代求解自洽）；payload 按条目缓冲、块对齐填充；tar 无压缩无注释，`codec/level` 越界即拒绝。golden 双向：`tools/make_tar_corpus.py` 以 bsdtar 产 ustar/pax 语料、Python tarfile 产 GNU 'L' 语料；`tools/check_tar_interop.py`（ctest `check_tar_interop`，依赖 `utest_tar`）用 libarchive + Python tarfile 反向逐字节比对（符号链接成员仅走 tarfile——Windows 无特权落地符号链接）。
  - **单流容器 gz/bz2/xz/zst 读写已落地形态**（TASK.md T1.5）：`src/core/format/single_stream.cpp` / `single_stream_writer.cpp`，框架头尾产品自持、成员字节经 codec 注册表（gz=raw deflate/zlib、bz2=bzip2、zst=zstd 后端）或 liblzma（xz 流式解码/`lzma_easy_buffer_encode`，新接入 5.8.3，AZ_HAVE_LZMA_XZ 门控）。读侧：gz 解析 RFC 1952 头（FNAME 即成员名）并按 ISIZE+CRC32 校验；bz2/xz/zst 无声明尺寸如实报 -1；成员名回退「档案名剥已知后缀」。写侧：gz 补 CRC32+ISIZE 尾、xz 用 CRC64 check；单流容器即算法本身，codec slug 非空一律拒绝。golden 双向：`tools/make_streams_corpus.py` 以 Python gzip/bz2/lzma + bsdtar(libzstd) 产语料（zst 帧内为 tar 流，配对保存内层 tar 作期望字节）；`tools/check_streams_interop.py`（ctest `check_streams_interop`，依赖 `utest_streams`）用 Python stdlib（gz/bz2/xz）与 bsdtar（zst）反向逐字节比对。lz4/br 单流与流式落盘（T1.8）不在本批范围。
  - **宽格式 reader 首批（cab/rpm/deb，TASK.md T1.6）**：`src/core/format/{cab,rpm,deb}.cpp`，三者只读、不注册 writer（能力表 `can_create=false`）。CAB：CFHEADER/CFFOLDER/CFFILE/CFDATA 产品自持；compression 0（stored）与 1（MSZIP）可解，MSZIP 按块 `CK` + raw deflate，上一块末尾 32 KiB 经 `codec::Decoder::set_dictionary` 作为预置字典（`utest_cab` 用「第二块离了字典根本解不出」的语料钉住，并做过去掉字典接线的变异验证：转红）；Quantum/LZX folder 在 `open_entry` 如实 `format-unsupported`（列表仍真实）；prev/next cabinet 标志与非零 iCabinet 按分卷拒绝；header reserve 跳过、per-block reserve 拒绝。RPM：lead（96 字节）+ 签名头 + 主头按**大端**解析（libarchive 的 rpm filter 也按 be32 读，写侧语料因此必须大端），`PAYLOADCOMPRESSOR`（1125）决定 payload 压缩、缺失时按 magic 嗅探；payload 为 `newc`/`crc` cpio，条目偏移记在明文字节坐标，`open_entry` 重新解码并跳过（内存有界、时间两遍）；gzip 由产品侧 RFC 1952 框架 + deflate 后端并校验 CRC32/ISIZE，bzip2/zstd 走 codec 注册表，xz 走 liblzma（`AZ_HAVE_LZMA_XZ` 门控，未链接即如实拒绝）。DEB：`ar` 成员列表（debian-binary/control.tar.*/data.tar.*），GNU `//` 长名表与 BSD `#1/<len>` 两种约定都解，载荷原样交出（包内 tar 是调用方下一步，与 libarchive/7-Zip 的呈现一致）；`ar` 魔数与静态库 `.a` 相同，故只有扩展名 `.deb` 才映射到本格式（`utest_rpm` 钉住「.a 不冒充 deb」）。验证：`tools/make_wide_corpus.py` 产出确定性语料（MSZIP 预置字典、cpio 目录/符号链接、GNU 与 BSD 长名、gzip 与 xz 两种 RPM payload），`utest_cab`/`utest_rpm`/`utest_deb` 逐条比对内容与元数据并覆盖拒绝路径；`tools/check_wide_interop.py`（ctest `check_wide_interop`）用 bsdtar/libarchive 读同一批语料逐字节比对，并直接断言「第二块离了字典解不出」这一结构事实。剩余格式、CAB 的 LZX/Quantum 与 MSI 属本任务后续批次。
  - **宽格式 reader 第二批（iso/cpio/ar，TASK.md T1.6）**：`src/core/format/{iso,cpio,ar}.cpp`，三者只读（能力表 `can_create=false`）。ISO（FR-FMT-05 的 `iso` 行）：卷描述符从逻辑扇区 16 起扫到终结符，PVD 必需、Joliet 补充描述符按 `%/@`（L1）/`%/C`（L2）/`%/E`（L3）取最高级且优先于主卷的大写别名（与资源管理器一致），逻辑块 512–32768；目录按记录长度迭代（块尾 0 字节跳下一个逻辑块），文件多段（flag 0x80）按同名相邻记录合并成一条并对目录多段如实拒绝；Rock Ridge 解 `NM`（含 CONTINUE）/`PX`（模式位）/`SL`（目标分量，ROOT/CURRENT/PARENT 还原 `/`、`..`、`.`）/`CE`（续接区，深度受控）；7 字节记录日期（年-1900/月/日/时/分/秒/15 分钟 GMT offset）换算成 UTC Unix 秒（`days_from_civil`，无时区库依赖）。UDF-only 镜像（描述符集里没有 PVD）报 `format-unsupported` 而不是凑一份半截列表；Joliet 的 UCS-2BE 名字（含代理对）转 UTF-8，`;1` 版本后缀剥掉。**探测按扩展名**：CD001 在 32769 字节，超出 4 KiB 嗅探窗，这一点在文档里写明而不是把窗撑大到 32 KiB。CPIO：`newc`（070701）与 `crc`（070702）按 8 位十六进制、`odc`（070707）按八进制定宽字段解，记录对齐 4/2 字节；记录语法抽到 `src/core/format/cpio_records.h`（模板化 pull source，RPM payload 与独立 `.cpio` 共用同一实现，名归一、类型位映射、符号链接目标只有一处）；二进制 cpio（魔数 0x71C7）报 `format-unsupported` 并给出 `cpio -H newc` 的绕行建议，`crc` 的逐文件字节和**不复验**（只解记录，不假装校验）；硬链接按 cpio 的零长度条目呈现（内容在首个链接上，属格式事实）。AR：8 字节全局头 + 60 字节成员头，GNU `//` 名表（成员名 `/<偏移>`）与 BSD `#1/<len>`（名字是成员数据前 N 字节）两种长名都解，`/` 符号表与 `//` 表本身按框架跳过不列；`.deb` 经 `src/core/format/ar_records.h` 复用同一解析器（`ar::open_archive(options, Format::Deb)`），元数据仍报 deb 身份，`.a`/`.ar` 落 ar 行；探测上 `!<arch>\n` 是歧义签名，按扩展名分流（`.deb`→deb，其余→ar），扩展名回退也把 `.a`/`.ar`/`.cpio`/`.iso` 映射到各自行。验证：`tools/make_wide_corpus.py` 新增确定性语料——ISO 由产品侧手写卷/目录记录（PVD+Joliet、纯 ISO9660、多段文件、Rock Ridge，含 SP/RR 根记录与 L/M 路径表，尾部留两块余量），cpio 覆盖 newc（目录+符号链接）与 odc，ar 覆盖符号表+长名；`utest_iso`/`utest_cpio`/`utest_ar` 逐条比对名字/尺寸/类型/载荷/元数据并覆盖拒绝路径（坏 CD001、无 PVD、二进制 cpio、截断头、坏 ar 签名、越界索引、目录无载荷）；`tools/check_wide_interop.py` 用 bsdtar/libarchive 读同一批文件逐字节比对（ISO 覆盖 Joliet、多段、Rock Ridge 的名字与载荷；cpio 的 `./` 前缀与 ar 的 `//`、`/` 由该脚本按框架归一后不计入成员）。UDF、ISO 的多段目录与 CAB 的 LZX/Quantum 仍属后续批次。
  - **宽格式 reader 第三批（msi，TASK.md T1.6）**：`src/core/format/msi.cpp` 只读 CFB（OLE2 复合文档）reader，不注册 writer。v3（512 字节扇区）与 v4（4096 字节扇区）头部都解，DIFAT 表 → FAT 扇区链 → 目录红黑树逐层走；storage 展成目录、stream 展成文件，流字节原样交出（CFB 本身不压缩，与 7-Zip 呈现 MSI 的方式一致，SQL 视图层留给调用方）。小于 4096 字节的流走 mini-FAT 与 mini stream 截断，超出即 FAT 链；扇区数越界、链自环与目录树成环按 corrupt 面拒绝（递归深度受控，不靠栈溢出止损），FAT/DIFAT 被改坏的档不会凑出半截列表。CFB 签名与 `.doc`/`.xls` 完全同形，探测因此**按扩展名定身份**（同 ar/deb 模式），reader 打开后再复验头部版本号；FILETIME 换算 Unix 秒。验证：`tools/make_wide_corpus.py` 产 v3（多流 + 目录树）与 v4（mini stream）两份语料，`utest_msi` 逐条比对列表/大流/小流/空流/嵌套路径/时间戳并覆盖损坏拒绝与能力表；`check_wide_interop` 因 libarchive 不读 CFB，改用 **olefile 独立实现**反向互解同一批语料（ctest `check_wide_interop` 内的 msi 段）。
  - **宽格式 reader 第四批（CAB 的 LZX，TASK.md T1.6）**：`src/core/format/lzx_decoder.{h,cpp}` 是产品自持的 LZX 解码核心（不引第三方实现），按容器无关方式实现、由 CAB 的 `LzxSink` 驱动，后续 CHM/WIM 复用同一份而不重写。流结构：开头 1 bit 头（为 1 时接 32 bit E8 尺寸），16-bit 小端字、字内 MSB 先；块为 3 bit 类型 + 24 bit 长度，类型 1 verbatim、2 aligned、3 uncompressed（先对齐到 16-bit 边界再读 12 字节 R0/R1/R2，奇长度块在下一块头前补 1 字节）；每段码长各自带一棵 20 符号 pretree（main 0..256、main 256..8×slots、length 0..249），码长按上一块同位置差分（17/18/19 三种游程），aligned 树 8×3 bit 直读；R0/R1/R2 跨块保留（初值 1），窗口 2^15..2^21，位置槽 30/32/34/36/38/42/50，extra_bits 与 position_base 按规范表。输出按 32 KiB 帧组织：帧尾按 16-bit 对齐（CFDATA 载荷恒为偶数字节，帧内补位不能被当作下一帧的块头），E8 反向变换逐帧施加于输出副本（仅当 `-curpos ≤ 操作数 < intel_filesize` 才改写，帧尾 10 字节跳过；窗口保留未变换的字节供 match 引用）。容器侧 `LzxSink` 逐 CFDATA 驱动解码器（`cbUncomp` 入队当帧大小，输入不足时由 refill 回调拉下一块），成员起点落在帧中时在已解码帧内跳过；Quantum(2) 与未知压缩号仍 `format-unsupported`，LZX 窗口不在 15..21 直接拒绝。语料：`makecab` 产 window 21（四帧、两成员，第二个成员起点落在帧中）与 window 15（三帧、跨 32 KiB 窗口回绕）两份，另加手写的 uncompressed 块一份（makecab 不会为可压数据选它）；`utest_cab` 逐字节比对（含 E8 段），`check_wide_interop` 用 bsdtar 读同批语料逐字节比对（libarchive 缺 LZX 时按能力探测 SKIP），并用 Windows `expand.exe` 作为第二参照人工核对过三份语料的明文。
  - **宽格式 reader 第五批（CHM，TASK.md T1.6）**：`src/core/format/chm.cpp` 只读 ITSF/ITSS reader，不注册 writer，压缩载荷复用第四批的 `lzx::Decoder` 而不另写一份。容器侧全部产品自持：ITSF v2（0x58 字节头）与 v3（0x60）都解，头里的目录段/数据段偏移把我们分成两条读取面；ITSP 目录头（块大小、chunk 数、索引根/首叶）接 PMGL 叶子链（`next` 链接逐块走，PMGI 分支块只对点查有用、列举不依赖），条目按 7-bit 变长 dword（名字长度/space/start/length）解析，名字按 ITSS 声明为 UTF-8（`name_utf8=true`）。`::DataSpace/...` 是 ITSS 内部命名空间（内容流、控制数据、重置表本身），从 `list()` 里滤掉；条目名前导 `/` 剥掉以落进引擎的相对路径模型（I-5）。目录条目（尾斜杠，如 `html/`、`$WWAssociativeLinks/`）建成 `EntryKind::Directory` 且尺寸归零——早期把它当文件会挡住其下的真实文件创建。`#`/`$` 开头的系统对象（`#SYSTEM`、`#IDXHDR`、`$FIftiMain` 等）照实列出：它们是内容单元而非解析中间物，`hh.exe -decompile` 只是没有对应输出路径，隐藏它们等于对用户藏数据。变换侧：`MSCompressed/ControlData` 的 LZXC v1/v2 控制数据给出 window 与 reset interval（v2 以 0x8000 为单位，重置帧数 = `reset_bytes / (window/2) × windows_per_reset`），`ResetTable` v2 给每帧的压缩偏移（严格单调、末项补 `compressed_len`）与 `uncompressed_len`，帧大小必须是 32 KiB 否则 `format-unsupported`；只有 `space==0` 的条目直接读数据段，`space==1` 走内容流。`Content` 是随机访问视图：顺序提取保留活解码器只推进一帧，随机读则从该帧所属 reset 段段首新建解码器前推（`lzx::Decoder` 的 `output_base` 传绝对输出偏移，E8 反向变换因此按整条流而不是按段计算）。**跨 reset 点必须换解码器**：LZX 在每个 reset 点重发流头（1 bit 头 + 可选 32 bit E8 尺寸）并重置窗口，复用旧解码器会从错位的比特位置读块类型（真实语料表现为 `lzx: reserved block type`），故循环体内按 `frame % reset_frames == 0` 且 `decoder_frame_ != frame` 判重启。LZX 位置槽的 LRU 语义以参考实现为准：slot 1（R1）= `R1=R0; R0=off`，slot 2（R2）= **`R2=R0; R0=off`，R1 不动**（mspack `lzxd.c` 与 chmlib `lzx.c` 一致；LZX 规范文字描述的「三级轮转」与编码器实际行为不符，按轮转写会让 R1 取到陈旧偏移，真实 CHM 里表现为零星错字节）。诚实拒绝面：LZX DELTA 窗口、非 32 KiB 的帧、重置表版本非 2、控制数据版本非 1/2、目录块跑出段外、名字越界、以及 `space` 不是 0/1 的条目都报具体错误；完全没有 LZXC 单元的存档照常列 `space==0` 条目，此时 `space==1` 条目在 `open_entry` 报 `format-unsupported`。验证：`tools/make_wide_corpus.py` 产四份确定性语料（三压缩条目 + 一 stored、reset 每 1 帧、纯 stored、以及一份**手写 verbatim/Huffman 块**的 `chm_lzx_verbatim.chm`——main 树 512 个符号统一码长 9 使编码退化为「9 bit = 符号值」，token 序列刻意按 R2→R1→R0→R2 走一遍，旧轮转语义在这里必然错字节，档内另存一份 stored 明文供测试比对而无需在 C++ 里复刻生成器），`utest_chm` 逐条比对并覆盖拒绝路径；真实语料侧 `tools/check_chm_windows.py` 对 `%WINDIR%\Help\mui\0409` 的五份 Windows 自带帮助档用 `hh.exe -decompile` 作 oracle，**120/20/148/117/121 个文件全部逐字节一致**（两侧都剥掉以 CHM 文件名命名的首层目录后比对）。
  - **宽格式 reader 第六批（WIM，TASK.md T1.6）**：`src/core/format/wim.cpp` 只读 WIM reader，不注册 writer（SPEC A-1 把 wim 创建列为 P2，本仓库没有 writer，创建期按能力表如实拒绝）。容器侧全部产品自持：208 字节头（`MSWIM\0\0\0`、version 0x010D00 与 0x00000E00、flags、chunk_size、part/total_parts、image_count、blob table/XML/boot metadata/integrity 四个 resource header）按 wimlib 的 `wim_header_disk` 布局解析；**resource header 的第一字段是 7 字节 size 而不是 u64**，按 u32 读会把 offset 的高位吃进 size，是本批踩过的坑。blob table 每项 50 字节（resource header + u16 part + u32 refcount + SHA-1[20]），`usize % 50 == 0` 否则 corrupt；表里自描述的那一项（offset/size 与 blob table 自身重合）与 XML、integrity 一起从 metadata 候选里排除，boot metadata 与 image 1 重复时按 offset 去重——按 flags 一刀切会把单图 WIM 的 image 1 一起排除掉，表现为「no image metadata resource」。metadata 资源依次是 security data（`total_length + num_entries + u64 sizes[]`，按 8 对齐、0 视为 8）与 dentry 树；**树根单独读一次，其 `subdir_offset` 才是子块起点**（把根当同级列表的一员会把它自己的子块再走一遍，报「subdirectory offset repeats」），dentry 固定 102 字节（length/attributes/security_id/subdir_offset/三个 FILETIME/SHA-1/num_extra_streams/short_name_nbytes/name_nbytes，名字 UTF-16LE 含 NUL），同级以 8 字节零记录收尾，子目录块排在父块收尾之后且偏移是**相对 metadata 资源起点**的绝对坐标。多图按 1-based 索引加 `<index>/` 前缀并各自造一个该前缀的目录成员（与 7-Zip 的呈现一致；裸合并会让两张镜像的同一路径互相覆盖），单图保持平铺。探测按 8 字节签名，`.wim` 扩展名回退同表。压缩侧：`src/core/format/xpress_decoder.{h,cpp}` 实现 [MS-XCA] 的 LZ77+Huffman 变体——256 字节=512 个 4-bit 码长、canonical 码、最长 15、2^15 全表一次探中；位流是 **16-bit 小端编码单元、单元内高位先读**（第一比特是单元第二个字节的 bit7），符号 ≥256 时 `length=sym&0xF`、`log2_offset=(sym>>4)&0xF`、`offset=(1<<n)|n bits`，`length==15` 时从**字节游标**（不是位缓冲）读转义字节、等于 `15+255` 再读 u16 LE。**每个 match 在取 offset 前必须 `ensure(16)`**：wimlib 无条件把一整个单元拉进缓冲，字节游标因此前移两字节，漏掉它会让后续长度转义读早两字节——真实 `DrtmAuthTxt.wim` 上表现为从第 146 字节起错位。chunk table 项数 `num_chunks-1`（chunk 0 偏移隐含 0）、相对表尾计、4/8 字节宽度按 `usize` 是否 ≥ 4 GiB 选，`csize == chunk_usize` 表示该块**未压缩直接存储**（语料里的 literal-only XPRESS 流就是走这条）。SHA-1 在每个成员读出时增量校验，不符报 `format-corrupt` 而不是交出坏字节。诚实拒绝面：LZX/LZMS/XPRESS-Huffman(0x200000) 压缩、pipable(WLPWM)、分卷（`part != 1/1` 或 SPANNED 位，报错里带 part 号）、solid 资源（`open_entry` 时报，建议 `/Compress:fast`）、非 2 的幂 chunk_size、越界 resource、非单调 chunk 偏移、dentry 名字/长度越界与成环、metadata 大于 512×文件体积、未知版本或头大小。命名数据流不单列（只记 debug 日志），reparse point 当普通文件、内容为 reparse buffer。验证：`tools/make_wide_corpus.py` 新增四份确定性语料（无压缩 + 一层目录 + 空文件、两图 XPRESS 且跨图单实例、压缩资源内的原样块、以及**真压缩**的 `wim_xpress_run.wim`——两符号一位码，字面量 + 「距离 1 拷贝 3 字节」的 match 编 40000 个 'A'，单块 598 字节、跨两个 32 KiB chunk，钉住 match 与重叠拷贝路径），`utest_wim` 逐条比对列表/尺寸/载荷/时间戳/元数据并覆盖拒绝路径与 `xpress::decompress` 的手写码流；真实语料侧 `tools/check_wim_windows.py` 用独立 Python 实现（自带头/blob 表/dentry/XPRESS 解析）对 `%WINDIR%\System32` 的 `DrtmAuthTxt.wim` 逐字节比对，**53 个文件全部一致**（该脚本同时作为第一阶段原型 `proto.py` 的产品化版本，LZX/LZMS 样本按设计 SKIP）。
  - **输入侧已落地形态**（TASK.md T1.10）：`include/az/fs/listfile.h` + `include/az/fs/enumerate.h`（实现 `src/core/fs/`）。枚举：目录根按名称排序递归（同层按名称字节序，目录条目先于其内容），空目录保留条目；`--include/--exclude` 按 7-Zip 双层规则——无分隔符的模式匹配叶名（任意深度），含分隔符的模式按段匹配且 `*`/`?` 不跨分隔符，命中的目录连同子树一并剪除；Windows 上折叠 ASCII 大小写（跟随文件系统），POSIX 区分；隐藏/系统属性（Windows `GetFileAttributesW`，POSIX 前导点）可独立排除。链接策略（FR-CMP-08）：默认跳过并计数；`--follow-links` 仅展开文件链接，目录链接永不跟随（防环，单独计数），展开目标必须经 `is_within` 落在 base 目录内，否则拒绝并计数；硬链接按「检测 nlink>1 计数、内容仍按普通文件写入」落地，hardlink 条目留后续。列表文件（FR-CMP-11）：BOM 优先（UTF-8/UTF-16LE/BE），无 BOM 先做严格 UTF-8 校验、失败回退系统 ANSI 并标注来源；CR/LF/CRLF 均收、空行跳过、无引号与注释语法；10 万行实测远低于 2 s（`utest_fs` 断言 < 2000 ms）。`utest_fs` 覆盖通配语义、四种编码、目录过滤、隐藏/硬链接、`is_within`，以及「枚举 → update 建包」的端到端名字一致性；符号链接用例在无特权 Windows 上明确 SKIP（与 T1.5 同口径）。单目录输入归档时要保留目录名本身，条目名基准取该输入的父目录（`src/core/task/runner.cpp` 的 `common_base`）；曾因把目录自身参与基准交集导致基准被抬到空路径、目录 add 永不结束，T5.4 联调修复并由 `utest_api::test_execute_add_directory` 锁定。
  - **压缩流水线已落地形态**（TASK.md T1.8）：`include/az/pipeline.h` 有界任务池 `JobPipeline<R>` + `src/core/pipeline/compress_pipeline.cpp` 预扫描估算。两级并行按 01 §3.1 落为：第一级，solid/solid_block 块间并行与 zip 条目级并行（worker = 编码任务，提交序交付保证包流布局确定性）；第二级，单大文件（≥ 8 MiB、非 solid、LZMA2、多 worker）按 LZMA2 chunk 上限 2 MiB 切片，每片独立 LzmaEnc（LZMA2 兼容 lc/lp/pb）后以 `0xE0`（dict reset + props + state reset）自洽封装，字典取 `min(dict_size, 2 MiB)`，压缩无增益或超 64 KiB 的片回退未压缩 chunk（`0x01`/`0x02`），流尾补 `0x00` 终止标记——SDK Lzma2Dec、liblzma 与 libarchive 三方解码一致（`lzma2_chunked.7z` 结构断言 ≥ 2 chunk + libarchive CRC 比对）。背压：窗口 = threads × 2（完成侧递减），zip 按 ready 前缀按序写出、7z 分片滑动交错收集，未收集编码工作量恒有界；`CreateOptions.threads`（0 = 物理核数）与 `dict_size`（0 = 各容器默认，范围 64 KiB..1 GiB，zip/单流/tar 对覆盖值如实拒绝）为参数面。估算（FR-CMP-13）：≤ 16 个按大小均匀分布的锚点 × 各自头部 64 KiB 经 codec 注册表采样（lzma2/ppmd/bcj2 用 LZMA1 近似），按大小序插值外推，`memory_hint = dict × threads × 1.2` 向上取整。8 核加速比基准固化（T8/T1.15）与有界落盘缓冲（T1.13）仍开放。

### 3.2 参数语义（对齐 7-Zip，写法走本项目规范）

| JobSpec 字段 | 需求 | 默认 |
| --- | --- | --- |
| `format` | FR-FMT-01/02 | 按扩展名推断 |
| `level` 0–9 + `preset fast/normal/max` | FR-CMP-01 | normal(=5) |
| `dict` 64KB–1GB | FR-CMP-02 | 64 位均衡档 16MB |
| `solid` bool + `solid_block` 文件数阈值 | FR-CMP-03 | 7z 开、zip 关 |
| `threads` | FR-CMP-04 | 物理核数 |
| `include/exclude` 通配 | FR-CMP-05 | — |
| `store_mtime` | FR-CMP-06 | 开 |
| NTFS 属性/ACL（P2，Windows 自动采样，zip 0x4453 保留；无独立开关） / `follow_links`(P1，默认跳过并计数) | FR-CMP-07/08 | 采样即保留 |
| `path_mode`：相对/去盘符，禁绝对 | FR-CMP-10 | 相对 |
| `listfile` @语法，UTF-8/UTF-16 BOM 自动识别 | FR-CMP-11 | 10 万行 ≤ 2 s（mmap+行索引） |
| `comment` 读写(P2) | FR-CMP-12 | — |
| `estimate` 预扫描采样估算(P1) | FR-CMP-13 | 误差 ≤ 10% |
| `post_action none/shutdown/sleep/exit`(P2) | FR-CMP-14 | none，触发前确认 |

档案更新五模式（FR-CMP-09：add/update/sync/delete/copy）落地为**单一原子写回路径**（TASK.md T1.9，`include/az/update.h` + `src/core/update/update.cpp`）：无论容器，新档先写到同目录临时文件，写完再原子替换原档（Windows `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`，其余 `rename`），失败/取消时删除临时文件、原档字节不动。规格原先给 zip 留过「尾部 EOCD 原位重写」快路径，评估后放弃：原位写失败会留下半截可用档，需额外回滚与完整性校验，且 dig 出第二条写回路径的回归面远大于收益；大档重写的时间与临时空间成本记在此，待 T1.13 分卷/空间预检一并优化。

| 模式 | 语义（对齐 7-Zip） |
| --- | --- |
| add | 追加新条目；同名条目无条件替换，替换者保留原条目位置 |
| update | 追加新条目；同名条目仅在源 mtime 更新（或条目类型改变）时替换 |
| sync | 镜像输入集合：先按 update 规则替换，再删除输入集合未覆盖的条目 |
| delete | 仅删除：按条目名精确匹配或目录前缀匹配（`dir` 覆盖 `dir/...`），不写输入 |
| copy | 跨档案件复制：输入取自源档案（`from_archive`+`from_name`），同名替换、异名追加；目标不存在时视同 add 新建 |

约束与边界：目标格式限 zip/7z/tar（单流容器一个成员，entry 级更新不适用，创建期 `FormatUnsupported`）；目标不存在时仅 add/copy 可创建，其余模式 `JobspecInvalid`；`-f/--format` 与既有档案实测格式冲突时拒绝（避免把 zip 按 7z 重写）；条目名统一归一（`\`→`/`、拒绝绝对路径/盘符/`..`，T2.2 集中化前的就地护栏）。通配符、@listfile 与链接策略属 T1.10，本层只收已解析的显式输入。空档案：zip 合法；7z 必须在头部**整段省略 MainStreamsInfo**（只留 FilesInfo `numFiles=0`），带零 folder 的 MainStreamsInfo 会被 libarchive 判 malformed——writer 已按此修正，`check_update_interop` 固化该用例。

## 4 解压流水线（FR-EXT）

- **智能解压**（FR-EXT-01）：`extract_mode = smart | here | named_dir | flat`。smart 判据：列目录后统计根级条目——单根目录（目录名与档案名无关也算）→ 直接平移到目标；多根 → 建 `<档案名>/` 中转。判定只用条目名，不需读数据，O(条目数)。
- **覆盖策略机**（FR-EXT-03）：策略枚举 `ask/skip/overwrite/rename/keep-newer`，会话级「应用到全部」；`rename` 生成 `name (2).ext`。ask 走 §AZ-CORE-05 反向交互事件。
- **尽力恢复**（FR-EXT-07）：reader 抛 `format-corrupt` 时，task 层按条目隔离失败、记录到错误清单、继续后续条目；zip 走「目录丢失→全扫描 local header 重建」修复路径（FR-TOOL-04，能力如实上报）。
- **暂停/取消**（FR-EXT-05）：任务状态机 `Running ⇌ Paused → Cancelling → Cancelled`；取消在块边界检查，≤ 1 s；暂停保留已压缩块。
- **病毒扫描钩子**（FR-EXT-08，P2）：可选调用 `MpCmdRun`，超时 60 s 或不可得即跳过并 WARN，不阻断。**已落地**：`include/az/tools/scan.h` + `src/core/tools/scan.cpp` 以 `MpCmdRun.exe -Scan -ScanType 3 -File <archive> -DisableRemediation` 扫描，退出码 0/2/其它映射 Clean/Threat/Failed，找不到扫描器为 Unavailable；CLI `--scan`/`--scan-command` 仅限解压，GUI 设置 `security.scan_before_extract`，三条路径都只警告不阻断。`utest_scan` 用退出码由文件首字节决定的假扫描器覆盖三档映射与超时。
- **可执行内容告警**（FR-SEC-08）：解压前按扩展名列表（可配置）产生 `Warning` 事件，GUI 汇总展示。
- **解压侧已落地形态**（TASK.md T1.11）：`include/az/extract.h` + `src/core/extract/extract.cpp`。布局（FR-EXT-01/02）：`Mode` 四值 smart/here/named/flat；smart 只看条目名——根组件恰为一个且是目录条目时直接落到目标（保留该根目录自身名字），否则包一层 `<档案名去末扩展>/`（单根文件也不算「单根目录」）。冲突策略机（FR-EXT-03）：`Policy` 五值 ask/skip/overwrite/rename/keep-newer，`Answer.apply_to_all` 记录会话级应答，`rename` 生成 `name (2).ext` 并逐次递增到空位，keep-newer 用条目 mtime 与磁盘 mtime 比较（条目无 mtime 视为可替换，宁可重写不丢条目）；`ask` 由 `Options::ask` 回调解析（对应 NeedsOverwrite 的反向交互），回调缺失时 skip 并只发一次 Warning，绝不阻塞。控制（FR-EXT-05）：`Control` 状态机 `Running ⇌ Paused → Cancelling → Cancelled`，`checkpoint()` 在每个 64 KiB 读块的边界执行，暂停在条件变量上等待、取消同时唤醒暂停者；取消不是错误——`Report::cancelled` 如实上报且已写条目保留。尽力恢复（FR-EXT-07）：条目级隔离，失败入 `Report::failures`（名字 + 错误码 + 说明）、半截输出文件删除、后续条目继续；档案级无法列举时如实返回错误，zip 索引重建（FR-TOOL-04）仍归 T1.15。安全护栏：条目名就地归一（`\`→`/`、去尾斜杠、拒绝对路径/盘符/`..`），符号链接目标拒绝逃出解压根（zip 的目标存在载荷里，此处按需读出后同一条判据）；UTF-8 路径经 `u8string` 构造 `fs::path`，避免 Windows ANSI 代码页改写非 ASCII 名字。zip 索引重建（FR-TOOL-04）已落地，见 §10。验证：`utest_extract` 覆盖五种布局、策略矩阵（含 apply-to-all、无应答回退）、取消/暂停四路（事件触发取消，实测 < 1 s）、CRC 损坏条目隔离与三类安全拒绝；`tools/check_extract_interop.py`（ctest `check_extract_interop`，依赖 `utest_extract`）用 Python zipfile/tarfile 独立重演同一布局规则并逐字节比对。

- **NTFS 属性/ACL 已落地形态**（TASK.md T9.3，FR-CMP-07 P2）：枚举层（`src/core/fs/enumerate.cpp`）在 Windows 上用 `GetFileAttributesW` 采样 `FILE_ATTRIBUTE_*`，用 `GetFileSecurityW(OWNER|GROUP|DACL)` 采样自相对 `SECURITY_DESCRIPTOR`（不请求 SACL；失败非致命，该条目按无 ACL 处理），经 `fs::EnumEntry` → `update::Input` → `EntryInfo` 一路带到 writer。zip 侧以 Info-ZIP `0x4453` extra 承载：本地头写完整块（`BSize + version=0 + method=0 + crc32 + descriptor`，长度上限 `0xFFF0`），中央目录写 8 字节 `id/len/BSize` 标记；外部属性低 16 位写 Windows 属性，高 16 位继续承载 Unix mode/`0xA1FF`。reader 在中央目录命中 `0x4453` 时回读本地头取出 descriptor（读前保存/恢复文件游标，避免打乱中央目录遍历），并始终用外部属性低 16 位填 `win_attributes`。解压侧 `apply_ntfs_metadata()` 先 `IsValidSecurityDescriptor` + `SE_SELF_RELATIVE` 校验，再 `SetFileSecurityW(OWNER|GROUP|DACL)`，权限不足时回退 DACL-only；属性只恢复 `READONLY/HIDDEN/SYSTEM/ARCHIVE/NOT_CONTENT_INDEXED/TEMPORARY`，保留目录位；目录元数据在子项全部落盘后逆序应用，避免 ACL 先拒绝写入。7z 侧仅保留 `WIN_ATTRIBUTES`：SDK 的 `CSzArEx` C API 不暴露 `kNtSecure`，本产品不改 third_party，故 7z 档的 ACL 不宣称保留；POSIX ACL 归 T9.4。验证：`utest_acl`（Windows-only）覆盖枚举采样、zip/7z 属性写入、zip ACL 往返与 `DACL` SDDL 归一比较；命令行另以 `attrib`/`icacls` 实测文件/目录/多条目场景，属性与 DACL 规则一致（仅 `D:AI` 自动继承标记因目标父目录不同而异）。

## 5 交互事件机制（AZ-CORE-05）

见 [../ARCHITECTURE.md](../ARCHITECTURE.md) §3.1。设计要点：交互点在**条目粒度**挂起（不阻塞其他任务），应答超时策略由宿主决定（CLI 非交互 `-n` 时自动应答默认值；无人值守且无 `-n` 返回退出码 1+警告）。
- **交互机制已落地形态**（TASK.md T1.14）：`include/az/interact.h` + `src/core/interact/interact.cpp`。一个任务一个 `Gate`：引擎侧 `ask(Question)` 先登记提示、再发出 `NeedsPassword`/`NeedsOverwrite`/`NeedsCodepage` 事件（事件带 `prompt` id），然后在条件变量上等；宿主侧 `answer(Reply)`（按最旧一条）或 `answer(id, Reply)`（按事件里的 id）从任意线程应答，`apply_to_all` 由消费方记成会话级策略。三种结局：`Answered` 交付应答、`TimedOut` 交回调用层执行各自的回退（冲突→跳过、代码页→最佳猜测、密码→该条目失败）、`Cancelled`。**超时由宿主决定**：`Gate` 构造参数 0 表示交互式无限等，正数表示无人值守的截止时间；机制本身不发明默认答案，因为每种提问的正确默认值不同。`dismiss_all()` 在前端消失时释放等待者（按未应答处理），`cancel()` 是粘滞的：取消后等待者立即返回、后续提问快速失败。解压侧把 `Control` 的状态变化钩到 `Gate::cancel`（`Control::set_waker`），因此停在弹窗上的任务也能在 1 s 内响应取消（FR-EXT-05）；`Started` 事件先于第一个提问发出，前端不会收到无主的问题。密码只存在于 `Answer`，事件只带条目名与错误码（不变量 I-4，05 §4）。验证：`utest_interact` 钉住回调内应答、异线程应答、按 id 乱序应答、超时后仍可继续、dismiss、粘滞取消（<1 s）、错误 kind 拒绝、密码不泄入事件，以及解压端到端三例（异步 `answer` 的 `apply_to_all` 抑制后续提问、宿主指定的代码页落到磁盘、停在提问上的任务被取消）。密码提问的生产者（加密 reader）属 T2.1，本层只提供通道。

## 6 I/O 与临时空间（SRS §7.4）

- 读写均经 4 MB 环形缓冲 + 顺序预读；网络路径（UNC）自动降并发并提示 OneDrive 按需文件（`io-cloud-placeholder`，NFR-COM）。
- 临时目录 `%TEMP%\AuroraZip\{taskid}\`（可配）；启动时清扫孤儿目录（持有互斥锁的除外）；空间预检 = 估算输出 + 最大单文件解压展开；加密任务临时文件任务结束即覆写清零（FR-SEC-07 的默认子集）。
- **I/O 层已落地形态**（TASK.md T1.13）：`include/az/io/{path,stream,volume,tempdir}.h` + `src/core/io/`。路径：UTF-8 ↔ 原生走 `to_path`/`to_utf8`（`u8string` 构造，不经 ANSI 代码页），Win32 超过 248 字符或以空格/点结尾的绝对路径加 `\\?\` 前缀（已是扩展路径则不动），UNC 判定与「网络目标并发钳到 1」（`effective_threads`，已接在 `update::apply` 的 `CreateOptions.threads` 上），云占位文件按 `FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS`/`OFFLINE` 识别并在解压前发一条 `Warning`（错误码 `io-cloud-placeholder`）。缓冲：`FileReader`（4 MB 窗口，满足 `ByteReader`，`update` 的磁盘输入已改走它）与 `FileWriter`（4 MB 窗口，供分卷滚动用），均以 `span` 传参避免指针算术。分卷（FR-FMT-02/06）：`split()` 把单档滚切成 `name.001…`（每片不超过指定字节数，末片为余量，重跑先清旧尾），`discover()` 接受「首卷 `.001`」与「主文件名」两个入口，编号出现缺口即 `io-volume-missing`（末片丢失无法与更短的档案区分，交给容器 CRC 兜底，已如实记入 TRACEABILITY）；`join()` 与 `VolumeReader` 分别提供落盘合并与流式跨卷读。解压路径在打开容器前 `discover`，多卷时合并到任务临时目录（reader 至今按路径打开，这是 T1.13 的取舍：代价为等长临时空间，后续 reader 接受字节源即可去掉）。临时空间：`TempDir` 以独占锁文件（Win `CreateFileW` 共享模式 0 / POSIX `flock`）区分在跑任务与孤儿，`sweep_orphans()` 启动清扫、`ensure_space()` 预检（解压按最大单条目）、`wipe_file()` 零覆写后删除。分卷的显式拒绝：zip 字节切分与 `.z01` 入口（多盘 zip 的 EOCD 需盘号与按盘偏移，属容器写侧能力）返回 `format-unsupported`，不产出别的工具读不了的碎片。

## 7 文件名代码页处理（FR-EXT-04 / SRS §7.2）

优先级链：UTF-8 标志位 → 启发式检测 → 系统 ANSI 代码页。

- 启发式：对候选代码页（GBK/Big5/Shift_JIS/EUC-KR）逐条解码 + 双因子打分（合法码点比例、字频模型 n-gram 匹配度）；档案级聚合取最高分，置信度 < 0.85 触发 `NeedsCodepage` 交互事件（GUI 下拉/CLI 提示，`--codepage=<cp>` 长指令可显式指定并跳过检测）。
- 新建档案一律 UTF-8 + 标志位（FR-FMT-07）；zip 老档写 UTF-8 flag，tar 用 PAX `path` 扩展。
- 回归样本库 `testdata/codepages/`（中日韩各 ≥ 200 档）纳入 CI（乱码率 0 验收）。
- **代码页已落地形态**（TASK.md T1.12）：`include/az/codepage.h` + `src/core/codepage/codepage.cpp`。链路按上表次序硬编码：`--codepage`（`Options::codepage`，`parse()` 收数字与 `gbk/big5/shift-jis/euc-kr/utf-8` 名）直接短路 → 容器 UTF-8 声明（`EntryInfo.name_utf8`：zip 通用位 11、tar PAX `path=`、7z 的 UTF-16LE 转码恒真）→ 无旗标时严格 UTF-8 校验 → 启发式 → 系统 ANSI（Win `GetACP()`，POSIX 无 ANSI 时按字节直通）。启发式双因子：结构合法率（GBK/Big5/SJIS/EUC-KR 各自的字节骨架 × 0.5）+ 字频模型（每语言常用字表的一元命中 × 0.7 与二元邻接 × 0.3，合计 × 0.5）；档案级按名字字节数加权聚合，取最高分，**置信度即最高分**，`< 0.85` 时 `Detection::ambiguous()` 为真、`Report::name_ambiguous` 上报（交互提示属 T1.14，非交互仍用最佳猜测并如实记录，绝不静默）。转换交给宿主表（Windows `MultiByteToWideChar`/`WideCharToMultiByte`，POSIX `iconv`），非法字节替换为 U+FFFD 而不让整个列目录失败。解压侧在布局规划**之前**解析名字（布局读名字），显式代码页只作用于未声明 UTF-8 的条目。验证：`utest_codepage` 钉住链路五步、四语言各自往返、非法字节降级、四种归档的端到端落地与显式旁路；语料 200 档/语言（共 800）由测试当场以宿主表编码并手写无旗标 zip 生成，`tools/check_codepage_interop.py`（ctest `check_codepage_interop`）再用 Python `metadata_encoding` 的**另一套表**复核，乱码率 0。游程内不做代码页猜测的只有 tar 的 GNU 'L' 长名（无编码约定）与无旗标且字节本身合法的 UTF-8 档案。

## 8 容量与边界（SRS §7.3 / 7.2 表）

| 项 | 实现要点 |
| --- | --- |
| ≥ 1 TB 档案 / ZIP64 | 全部尺寸量 `int64_t`；zip 写侧按条目数/尺寸自动升级 ZIP64 EOCD |
| 路径 ≥ 4096 | `fs::Path` 内部统一加 `\\?\` 前缀（Win），UI 层剥回展示形态 |
| 分卷 ≥ 100 | `VolumeStream` 写侧滚动切分（`.001/.z01`），读侧按命名模板探测邻卷，缺卷报 `io-volume-missing` |
| SFX | 模板 exe + 7z 载荷附加段；图标/提示语资源注入经 PE 资源编辑（P1，仅 Windows）。**已落地未签名路径**：复制当前 CLI，可选注入 `.ico`，追加「档案 + UTF-8 提示 + 48 字节 footer」；无参数启动读 footer 自解压到同名目录。代码签名与发布证书不在本任务，未签名产物会触发 SmartScreen/杀软提示 |
| 符号链接 | 默认策略 skip+计数；`--follow-links` 时展开，但仅限文件链接（目录链接不跟随，防环），展开目标须经 `fs::is_within` 落在 base 目录内，否则拒绝并计数；展开后的写入路径仍过分册 05 §3 净化 |

## 9 可测试性

- 每格式 reader/writer 均有 golden 语料对（本实现 ⇄ 7-Zip 26.06 交叉互解，FR-FMT-01 验收）。
- 模糊测试入口 `azfuzz <format> <file>`（CLI 目标之一，8.4 节每格式 72 h 基线）。
- 覆盖率 ≥ 70%（2.4 节）统计口径限定 `src/core/**`。

## 10 工具集支撑（FR-TOOL，引擎侧）

| 工具 | 设计落点 |
| --- | --- |
| 基准测试（FR-TOOL-01，`-b`） | 合成语料（可压/不可压/混合三块）在流水线全栈跑分：压缩 MB/s、解压 MB/s，线程数参数化；结果结构体可导出 JSON/CSV；量级对照 7-Zip Benchmark 口径（同语料同档位） |
| 批量哈希（FR-TOOL-02，`-c`） | `codec::digest` 注册表：CRC32/CRC64（容器自带复用）、MD5/SHA-1/SHA-256（7z SDK 或公共域实现）、BLAKE2sp（并行 SIMD 候选，对标 -c --algorithm=blake3 长指令，SRS 表 6-2 列 blake3 则实现 blake3，以附录为准入清单逐项对齐标准测试向量） |
| 完整性测试（FR-TOOL-03，`-t`） | 全条目解码丢弃输出、校验 CRC/头部 MAC；损坏定位到条目索引（错误清单含偏移） |
| zip 修复（FR-TOOL-04，P1） | reader `supports_repair()` 路径：EOCD 丢失→全文件扫 local header 重建索引→按分块重压；输出修复报告，文案不承诺全部恢复 |
| 格式转换（FR-TOOL-05，P2） | reader→writer 流式管道（保目录结构与时间戳，参数经 JobSpec v2 声明目标格式）。**已落地**：`convert` 打开源（支持密码/分卷）、逐条 `open_entry`→`writer->add`，目录/符号链接传空流；条目 `codec/encrypted/header_encrypted` 清零，目标恒为明文；`--format` 或目标扩展名决定格式且须可创建；目标存在即拒绝、同路径拒绝；写同目录临时档，`finish()` 成功后原子替换；`--volume` 转为 `.001` 分卷。不保加密源→加密目标，不做跨格式元数据超集映射 |
| 分卷合并（FR-TOOL-06，P2） | `VolumeReader` 读侧展开为单逻辑流 + 重切分写出。**已落地**：`merge` 用 `io::discover` 解析首分卷，或接受按序给出的显式分卷列表（每项须为普通文件）；`VolumeReader` 拼接后先用 `io::open_archive` + `list()` 验证再原子替换；缺卷 `io-volume-missing`，输出不得等于输入，无 `volume` 时字节原样合并，有 `volume` 时调 `io::split` 重分卷；zip 分卷仍被 `io::split` 结构性拒绝 |
| 注释查看/编辑（FR-TOOL-07，P1） | 各容器注释槽统一 `ArchiveMeta::comment`；zip 写 Extra/7z 头部注释，互操作经 WinRAR/7-Zip 抽样 |

GUI 侧工具入口：基准测试窗口、哈希工具页（设置中心旁挂）、属性面板注释页；CLI 侧 `-b/-c/-t` 直接映射（分册 02 §3）。T9.2 追加「工具」对话框（转换/合并二选一，分册 03 §3）。

- **工具集第三批（格式转换 / 分卷合并，TASK.md T9.2）**：`src/core/task/{actions.h,atomic_file.h,convert.cpp,merge.cpp}`，由 `runner.cpp` 在 `AzAction::Convert/Merge` 分发。`convert` 与 `merge` 都走同目录临时档 + 原子替换（Windows `MoveFileExW`，POSIX `rename`），取消/失败由 `TempFile` 守卫删除半成品；`convert` 的进度以条目声明载荷总和为分母，`merge` 以分卷总字节为分母，二者共用 100 ms 节流与 pause/cancel 检查。`merge` 显式分卷列表与 `io::discover` 的结果逐项比对，避免把无关文件拼进来；拼接完成后必须 `io::open_archive` + `list()` 成功才发布。`convert --volume` 与 `merge --volume` 均复用 `io::split`；zip 输出 + 分卷会因 `io::split` 拒绝 zip 容器而失败，这是容器写侧边界，CLI 错误码如实透出。验证：`utest_convert` 覆盖 v2 schema 往返、validate 规则、zip→7z 转换与二进制载荷、转换取消不留目标、merge/重分卷/缺卷/已存在目标；CLI 实机覆盖 zip→7z、加密源、`.001` 合并、重分卷、目标已存在与同路径拒绝。

- **工具集已落地形态（第一批：哈希 / 完整性 / 信息与注释，TASK.md T1.15）**：`include/az/tools/{hash,integrity,info}.h` + `src/core/tools/`。哈希（FR-TOOL-02）：`Digest` 七值里的 crc32/crc64/md5/sha1/sha256/blake3 六个已实现——MD5/SHA-1/SHA-256 复用 7z SDK 的公有领域 C 实现（`Md5.c`/`Sha1.c`/`Sha256.c`，与容器同源），CRC32 复用产品表，CRC64 为 xz 用的 ECMA-182，BLAKE3 为产品代码（分块/压缩/树合并按参考算法实现，含根输出计数器）。`Hasher` 流式接口与 `hash_file` 走 io 层 4 MB 读；`digest_parse` 认 `sha-256`/`sha-1` 别名。01 §10 的 BLAKE2sp 是候选，未准入：构建只有 8 路并行变体（输出与 BLAKE2s 不同），且 SPEC 冻结的 `--algorithm` 没有它；将来准入不需要改调用方。完整性（FR-TOOL-03）：`tools::test` 复用 `io::open_archive`（与解压同一套分卷合并/嗅探/打开）与 64 KiB 读块循环，`DecompressSink::finish()` 触发容器校验、解码字节数与声明尺寸再比一次，失败按 `{index, entry, code, message}` 记账并继续；目录/链接不解码（其声明尺寸不是载荷尺寸）；无校验和的成员计入 `unchecksummed`，不夸大验证范围。信息与注释（FR-TOOL-07）：`inspect` 读 `ArchiveMeta` + 条目分类计数 + 磁盘尺寸，不解码载荷；zip 注释在 reader 侧从 EOCD 收进 `ArchiveMeta::comment`，writer 侧接受 65535 字节以内的注释并写入 EOCD，既有档案改注释走 `format::zip::set_comment` 的**原地 patch**（定位 EOCD、改写长度与注释、截断尾部，不重压任何条目；EOCD 不是文件末尾时拒绝，免得覆盖其后数据）；7z/tar 没有档案级注释字段，读为空、写返回 `format-unsupported`。验证：`utest_hash` 以空串/`abc`/1024 字节/102400 字节四组输入钉六个算法的标准向量，并用 1/7/63/64/65/1023/1024/1025 的块边界复跑流式路径（BLAKE3 的 1024/102400 正好覆盖整块与树合并）；`utest_tools` 覆盖干净 zip/7z/tar、坏 CRC 的条目级定位（含索引）、截断档案的整体失败、取消、`inspect` 事实与注释往返（创建时写入、原地替换、清空、UTF-8、超长拒绝、7z 拒绝）。外部门禁 `tools/check_tools_interop.py`（ctest `check_tools_interop`）用 Python hashlib/zlib 重算清单里的摘要、用 `zipfile` 复核 patch 后的注释与 CRC，BLAKE3 在有参考模块时才比对（并显式打印 skip）。基准（FR-TOOL-01）与 zip 修复（FR-TOOL-04）属本任务第二批。

- **工具集第二批（基准 / zip 修复，TASK.md T1.15）**：`include/az/tools/{benchmark,repair}.h` + `src/core/tools/`。基准（FR-TOOL-01）：三块合成语料（文本、splitmix64 随机、4 KiB 交替混合，块大小默认 8 MiB）固定切成 1 MiB 分片，每片作为独立流经 codec 注册表与 `pipeline::JobPipeline` 编码再解码，`threads` 只改变并发度——分片固定使 packed 字节数在任意线程数下相同（`utest_benchmark` 以此为确定性判据）；每块先预热一轮，再跑 `rounds`（默认三轮）取中位数为墙钟，报压缩/解压 MB/s（1 MB = 10^6 字节）与压缩率、总吞吐。测量只在内存里做，不含容器框架与磁盘 I/O，正是 7-Zip Benchmark 的口径，也让线程扩展看得见；`to_json`/`to_csv` 返回 ASCII 文本供 CLI/GUI 共用，含 I/O 与 Silesia 语料的端到端口径归 SPEC §8.3 外部方案，不与本工具混用同一个数。修复（FR-TOOL-04）：zip reader 的 `supports_repair()` 为真；`OpenOptions::recover_index`（仅修复工具置位）让 EOCD 或中央目录不可读时改走全文件扫 local header——候选须过版本/方法/名字长度/NUL 等可信性检查，游标按声明载荷长度跳进，所以压缩载荷内的签名字节造不出假条目；带 data descriptor 的条目没有长度，列为未知尺寸并由 `open_entry` 拒读，不猜；扫描也看不到外部属性，原先的符号链接会按普通文件恢复，这一点由报告与文档如实交代。`ArchiveMeta::index_rebuilt`/`truncated` 把「索引是扫出来的」告诉上层。`tools::repair` 两遍：先逐条解码 + `finish()` 校验 + 声明尺寸比对（取消在 64 KiB 块边界，与 `-t` 同预算），通过者再开一次流经 `ByteReader` 适配器喂给容器 writer 重压进**新档**，内存只随单条目；输出已存在即 `JobspecInvalid`、从不覆盖原件，写一半失败由守卫删掉半成品。报告逐条记索引/名字/错误码/说明，`ok()` 仅在零丢失时为真，终态事件按 `format-corrupt-partial` 如实上报。
