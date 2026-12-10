# AuroraZip 需求追踪矩阵（RTM · 设计侧）

> 需求基线：SRS V1.3；设计文档：本目录。每行 = 需求 → 设计落点 → 验证方式摘要。
> 与 SRS §8.1 的测试 RTM 对接：测试用例按本表需求编号一一关联。

## 1 功能需求

| 需求 | 优先级 | 设计落点 | 验证要点 |
| --- | --- | --- | --- |
| FR-FMT-01 创建 7z/zip/tar/gz/xz/zstd | P0 | 01 §2 AZ-CORE-01/02、§3.1 7z SDK 双轨 | 与 7-Zip 交叉互解 golden 对：LZMA1 单流（`tests/corpus/lzma1_py_200000.lzma`，`utest_lzma`）；7z 读侧（`tests/corpus/sevenz_la_4files.7z`，`utest_7z` 逐条目字节/CRC/元数据断言）；7z 写侧（`utest_7z` 全 codec × solid 自读回环 + `tools/check_7z_libarchive.py` 用 libarchive 反向逐字节比对）；zip 读写（`tests/corpus/zip_py_5files.zip`，`utest_zip` + `tools/check_zip_interop.py` 用 libarchive 与 Python zipfile 双解析器反向逐字节比对）；tar 读写（`tests/corpus/tar_la_*.tar`，`utest_tar` + `tools/check_tar_interop.py`）；gz/bz2/xz/zst 单流（`tests/corpus/streams_*`，`utest_streams` + `tools/check_streams_interop.py`）。br/lz4 单流创建待 FR-FMT-08 |
| FR-FMT-02 bz2/zip/7z 分卷创建 | P1 | 01 §2、§8 分卷 | `az::io::split` 把单档滚切成 `name.001…`（片大小参数化、重跑清旧尾），适用于 7z/tar/单流的透明切分；`check_volume_interop` 用 Python 校验「非末片等长 + 拼接字节等于原档 + libarchive 可解拼接体」。zip 多盘分卷明确拒绝（需 EOCD 盘号/按盘偏移，属容器写侧），留待写侧支持；7-Zip 原生 `.001` 解包的竞品实测待 T8 矩阵机 |
| FR-FMT-03 SFX 创建 | P1 | 01 §8 SFX、04 §5 平台限定 | Win10/11 双击演练 |
| FR-FMT-04 RAR 解压 | P0 | 01 §2（无 writer，结构约束）、05 §1 | 注册期 writer 拒绝断言（`tests/utest_format.cpp`）+ unRAR 合规扫描 + WinRAR7 样本 |
| FR-FMT-05 宽解压集 | P0 | 01 §2 reader 注册表 | 分批落地：首批 cab（stored/MSZIP，含 32 KiB 预置字典）/rpm（lead+大端头+cpio，gzip/xz payload）/deb（ar 成员，GNU 与 BSD 长名）已注册，均只读、`can_create=false`；第二批 iso（PVD+Joliet，多段文件、Rock Ridge NM/PX/SL/CE）/cpio（newc/crc/odc，记录语法与 RPM payload 共用）/ar（GNU `//` 与 BSD `#1/` 长名，`.deb` 复用同一解析器）已注册，同为只读。`utest_cab`/`utest_rpm`/`utest_deb`/`utest_iso`/`utest_cpio`/`utest_ar` 自读回环 + `check_wide_interop`（bsdtar/libarchive 读同一语料逐字节比对，并断言字典块离了字典解不出）。剩余：wim/chm/nsis/inno/dmg/vhd、MSI、CAB 的 LZX/Quantum、ISO 的 UDF 与附录 A 其余项，未落地前 `open_reader` 如实 `format-unsupported` |
| FR-FMT-06 分卷解压 | P0 | 01 §8 VolumeStream | `az::io::discover` 接受首卷 `.001` 与主文件名双入口，编号缺口报 `io-volume-missing`（末片缺失与更短档案不可区分，靠容器校验兜底）；解压前把多卷合并到任务临时目录再交现有 reader，`VolumeReader` 另提供流式跨卷读。`.z01`/`.z02` 入口暂拒绝（多盘 zip 需按盘偏移）。`utest_io` 端到端：切分 → 双入口解压 → 缺中卷中止；`check_volume_interop` 外部校验分片契约 |
| FR-FMT-07 ZIP64+UTF-8 | P0 | 01 §8、§7 | 写侧按需 ZIP64 升级（尺寸 4 GiB/条目数 65535/偏移阈值触发 EOCD64 对）；UTF-8 标志位（`zip_py_5files.zip` 非 ASCII 名 + `utest_zip` 断言）；tar 侧长名/非 ASCII 名走 PAX `path`（`tar_la_pax_6files.tar` + `utest_tar`）；4 GB 级大档实档用例待 T8 互操作矩阵 |
| FR-FMT-08 zstd/lz4/brotli 单流解压 | P1 | 01 §3.1 双轨 | zst 单流读写已随 T1.5 落地（`tests/corpus/streams_la_delta.bin.zst`，`utest_streams` + `check_streams_interop`，bsdtar/libzstd 交叉）；lz4/br 单流待后续批次，官方参考实现交叉 |
| FR-CMP-01 级别 1–9+预设 | P0 | 01 §3.2 参数表 | 各 writer `level` 校验 + 越界拒绝（utest_7z/utest_zip）；与 7-Zip 档位对齐断言待 T8 基准 |
| FR-CMP-02 字典 64KB–1GB | P0 | 01 §3.1 内存账本、../ARCHITECTURE.md §4 | `CreateOptions.dict_size` 范围校验（64 KiB..1 GiB，越界拒绝）；estimate 内存提示 `dict × threads × 1.2`（utest_pipeline 断言公式）；实测内存提示展示待 CLI 接线 |
| FR-CMP-03 Solid | P0 | 01 §3.2 | 7z solid/solid_block 分组（utest_7z 全 codec × solid 回环 + libarchive 互解） |
| FR-CMP-04 多线程/单文件分块 | P0 | 01 §3.1 | 有界流水线（`az/pipeline.h`，窗口 = threads×2，utest_pipeline 断言顺序/背压/错误传播）；7z 块间并行 + 单大文件 2 MiB LZMA2 分片并行（`lzma2_chunked.7z` 结构断言 ≥2 chunk + libarchive/bsdtar 交叉解码）；8 核加速比 ≥4 的基准固化待 T8/T1.15 |
| FR-CMP-05 通配/隐藏排除 | P0 | 01 §3.2、fs 模块 | `az::fs::wildcard_match` 7-Zip 双层规则（无分隔符→叶名任意深度；含分隔符→逐段，`*`/`?` 不跨段；Windows 折叠 ASCII 大小写）：`utest_fs` 17 条断言覆盖叶名/路径/`?`/反斜杠归一/大小写；隐藏与系统属性独立排除并计数（`exclude_hidden`/`exclude_system`，Windows `GetFileAttributesW`，POSIX 前导点） |
| FR-CMP-06 mtime | P0 | 01 §3.2、05 pa 时间戳 | 往返误差 0 |
| FR-CMP-07 NTFS ACL | P2 | 05 §5 pa 扩展属性 | 抽样 |
| FR-CMP-08 链接策略 | P1 | 01 §8、05 §3 | 默认跳过并计数（`symlinks_skipped`）；`--follow-links` 仅展开文件链接、目录链接不跟随（防环）、目标经 `fs::is_within` 限制在 base 内否则拒绝（`escapes_refused`）；硬链接 nlink>1 检测计数、内容按普通文件写入（hardlink 条目留后续）。`utest_fs` 的符号链接用例在无特权 Windows 上明确 SKIP（T8 矩阵机覆盖），`is_within` 的包含/越界/`..` 解析单测常开 |
| FR-CMP-09 更新五模式 | P0 | 01 §3.2 末段 | `include/az/update.h` 五模式（add 无条件替换 / update 仅更新 / sync 镜像删除 / delete 名与前缀 / copy 跨档案复制），统一「同目录临时档 + 原子替换」写回；`utest_update` 在 zip 与 7z 上跑全模式脚本（含顺序保持、新旧判定、删空档、copy 来源合成、拒绝与原子性）；`tools/check_update_interop.py` 以 libarchive（+ Python zipfile for zip）反向逐字节验证改写产物与空档案。通配/@listfile 属 T1.10 |
| FR-CMP-10 相对路径存储 | P0 | 01 §3.2、05 §3 写侧 | 路径安全 |
| FR-CMP-11 列表文件 | P0 | 01 §3.2、02 §4 | `az::fs::read_list_file`：BOM 优先（UTF-8/UTF-16LE/BE），无 BOM 严格 UTF-8 → ANSI 回退并标注编码；CR/LF/CRLF、空行跳过。`utest_fs` 断言四种编码 + 100 000 行解析 < 2000 ms（实测约 30 ms 量级） |
| FR-CMP-12 注释读写 | P2 | 01 §10 工具集 | 竞品可读 |
| FR-CMP-13 体积估算 | P1 | 01 §3.1 预扫描 | `az::pipeline::estimate_size` 采样估算（≤16 个均匀锚点 × 头部 64 KiB，按大小序插值外推）+ 内存提示；确定性语料断言（utest_pipeline）；真实误差 ≤10% 验收待多样本语料调参（T8） |
| FR-CMP-14 完成后动作 | P2 | 01 §3.2、03 §6 设置 | 二次确认 |
| FR-EXT-01 智能解压 | P0 | 01 §4 AZ 判据 | `az::extract::plan_prefix`：根组件计数，单根且为目录条目→直接落地（不额外套壳），多根或单根文件→`<档案名去末扩展>/`；判定只读条目名，O(条目数)。`utest_extract` 断言单根/多根/单文件/here/named/flat 五种布局；`check_extract_interop` 用 Python zipfile/tarfile 独立重演规则并逐字节比对 |
| FR-EXT-02 here/named | P0 | 01 §4、03 §4 | 双入口 | `az::extract::Mode` 四值（smart/here/named-dir/flat）经 `Options::mode` 进入同一路径：here 不套壳、named-dir 恒套 `<stem>/`、flat 剥目录（同名冲突落到策略机）。`utest_extract` 用同一档案跑四模式对照 |
| FR-EXT-03 覆盖策略 | P0 | 01 §4 策略机、AZ-CORE-05 交互 | 策略矩阵 100% | `az::extract::Policy` 五值 + `Answer.apply_to_all` 会话级应答；rename 生成 `name (2).ext` 并递增取空位，keep-newer 比较条目 mtime 与磁盘 mtime（条目无 mtime 视为可替换）。ask 有两条通道：同步 `Asker`（在引擎线程内当场答）与 `interact::Gate`（发 `NeedsOverwrite` 事件挂起任务，事件带 `target/entry_mtime/existing_mtime`，任意线程按 prompt id 应答，`apply_to_all` 记成会话策略）；GUI 覆盖对话框 480×680 四选 + Apply to all，走 `az_task_answer_ex` 回传。两者都缺席时 skip + 单次 Warning，绝不阻塞。`utest_interact` 覆盖异步应答、apply-to-all 抑制后续提问与事件字段；`utest_extract` 覆盖 skip/overwrite/rename（含第三份 `(3)`）/keep-newer 双向/ask+apply-to-all/无应答回退 |
| FR-EXT-04 代码页识别 | P0 | 01 §7、01 §5 | 中日韩样本乱码 0 | `az::codepage`：显式 `--codepage` → 容器 UTF-8 声明（`EntryInfo.name_utf8`）→ 严格 UTF-8 → 四候选启发式（结构合法率 0.5 + 字频一元 0.7/二元 0.3 命中 × 0.5，按字节加权聚合）→ ANSI 落底；置信度 = 最高分，`< 0.85` 标记 ambiguous，解压侧经 `interact::Gate` 发 `NeedsCodepage`（带猜测值与置信度）等宿主选择；无人应答/超时保留猜测并发一条 Warning。`utest_interact` 端到端：0x81 0x40 这类「结构合法但字频未知」的名字被检出歧义，宿主答 950 后按 950 解码落盘（`name_codepage`/置信度随之更新）。转换走宿主表（Win `MultiByteToWideChar` / POSIX `iconv`），非法字节 → U+FFFD。`utest_codepage` 覆盖链路五步 + 四语言往返 + 端到端 + 显式旁路；800 档语料（200/语言，测试当场生成）经 `check_codepage_interop` 用 Python `metadata_encoding` 复核，乱码率 0 |
| FR-EXT-05 暂停/取消 | P1 | 01 §4 状态机、../ARCHITECTURE.md §2.2 | ≤1 s | `az::extract::Control`：`Running ⇌ Paused → Cancelling → Cancelled`，`checkpoint()` 落在每 64 KiB 读块边界；暂停在条件变量等待、取消同时唤醒暂停者。取消非错误（`Report::cancelled`，已写条目保留）。`utest_extract` 四路断言（取消前/事件触发取消/暂停后恢复/暂停中取消），耗时实测远低于 1 s |
| FR-EXT-06 后台/队列 | P1 | ../ARCHITECTURE.md §4、03 §5 | 流畅度演练 |
| FR-EXT-07 尽力恢复 | P1 | 01 §4、§10 修复 | 不低于 7-Zip | 条目级隔离：CRC 损坏/无密码/非法名/符号链接拒绝都只失败该条目（`Report::failures` 含名字+错误码+说明，半截文件删除），后续条目继续；档案级不可列举时如实返回错误。zip「索引丢失→全扫描重建」修复路径属 T1.15（FR-TOOL-04），此处按 `supports_repair()` 如实上报 |
| FR-EXT-08 病毒扫描 | P2 | 01 §4、05 §5 pa | 失败不阻断 |
| FR-EXT-09 密码弹窗 | P0 | 01 §2 双错误码、03 §4、05 §4、01 §5 | 文案区分 | `az::interact::Gate` 提供 `NeedsPassword` 通道：事件只带条目名、目标路径与错误码（`CryptoWrongPassword` / `CryptoHeadEncrypted` 供文案区分），密码只走 `Answer`，全集断言不进事件流（`utest_interact` 扫描事件文本）。解压侧 `Extractor::open_entry()` 对内容条目遇 `CryptoWrongPassword` 弹 `NeedsPassword`、应答后重试；头部加密 7z 在 `run()` 先试开，失败按 `CryptoHeadEncrypted/WrongPassword` 弹窗，成功后把口令写入本次 `OpenOptions`。C ABI 用 `az_task_answer_ex(task,prompt,kind,payload,len,apply)` 按 prompt id 与二进制长度应答，密码直接装 `SecureBuffer`。GUI 密码对话框 480×400，Remember 仅内存、同任务自动应答一次。`utest_extract::test_password_prompt` 覆盖端到端；实机 `secret123` 解出 `alpha.txt`/`beta.txt`。超时/无人应答按「该条目失败」处理，其余条目继续。`NeedsCodepage` 对话框列 P1 |
| FR-EXT-10 通知与错误汇总 | P0 | 03 §5 聚合器、../ARCHITECTURE.md §6 | 1000 文件零丢失 | `src/gui/task_model.{h,cpp}` 的 `FailureAggregator` 逐条追加 Error/Warning，不合并/不截断；`TaskEventSink::take_failures()` 在终态整体快照进 `TaskEntry`，任务行 `View N issues` 与通知点击开同一 640×480 面板（`LazyList` 一行一条、红/黄左色条、路径+说明+code；chips 已拦截/告警/成功/错误率；复制诊断/导出日志/完成）。终态系统通知经 aurora `NotificationCenter`（`tag=aztask/<id>`，成功 Low 4 s、失败 Critical 10 s；无后端静默降级）。`utest_gui_tasks::test_failure_aggregator_zero_loss` 断言 1000 errors + 3 warnings + 46127 success 全保留、顺序不变、导出 1005 行；实机 1000 条路径穿越档案解压显示 `已拦截 1000`，列表 1000 行可滚动、行尾按钮直达面板 |
| FR-SEC-01 7z AES | P0 | 05 §1 | 双向互解 | `include/az/crypto/cipher.h` + `src/core/crypto/cipher.cpp`（`AesCbc` + `sevenz_kdf_sha256`：SHA-256 单次迭代、口令 UTF-16LE、`0x3F` raw key）；写侧 `src/core/format/sevenz_writer.cpp`（每 folder 追加 `[AES, main]`，`-mhe` 风格 `AES+LZMA1` encoded header，随机 IV、零填充、无 pack CRC）；读侧 `src/core/format/sevenz_crypto.cpp` 自持头解析 + encoded header 解密解码 + AES folder 重写为临时档，`src/core/format/sevenz.cpp` 接 `OpenOptions::password`/懒解密；缺密码 `CryptoHeadEncrypted`、错密码 `CryptoWrongPassword`，BCJ2+密码 `FormatUnsupported`。`utest_z7crypto` 自读回环 + 真实 7-Zip 26.01 语料，`check_7z_crypto` 用 7-Zip 反向解我们的双档逐字节比对；RAR5 加密读属 T1.7 |
| FR-SEC-02 zip AE/ZipCrypto | P0 | 05 §1 | 三方互解 | `include/az/crypto/cipher.h` + `src/core/crypto/cipher.cpp`（AES-CTR/HMAC-SHA1/PBKDF2/CSPRNG，AES 块借 SDK `Aes.c`）；`src/core/format/zip.cpp` 读侧 AE-1/AE-2（method 99 + `0x9901`，`PayloadStream` 三态）与 ZipCrypto（PKZIP 流密码 + check byte，打开即 `crypto-weak-zipcrypto` 警告）；`src/core/format/zip_writer.cpp` 写侧 AE-1（AES-256、PBKDF2 1000 轮、HMAC 10 字节覆盖密文、`version_needed=51`、明文 CRC），目录/零字节成员保持明文，不支持加密的容器回 `FormatUnsupported`。缺/错密码 `CryptoWrongPassword`，MAC 不符 `FormatCorrupt`。`utest_zcrypto` 六组用例 + `check_zip_crypto`（纯 Python AES/hashlib 独立解码，并与 libarchive `--passphrase` 交叉比对）全绿；7z AES 与 RAR5 加密读属后续批次 |
| FR-SEC-03 路径穿越 | P0 | 05 §3（I-5 单点） | 样本集 100% 拦截（CI 门禁） | `include/az/fs/sanitize.h` + `src/core/fs/sanitize.cpp`：`sanitize_path(root,name)->SafePath{name,full}` 词法拒绝 NUL/绝对/UNC/盘符/`..`/非 `::$DATA` ADS，`weakly_canonical` 复核 root 内并拒既有符号链接/多硬链接目标；解压/更新/zip/7z/tar 写侧全部单点调用；`tests/corpus/path_escape_cases.tsv` 334 拒绝（6 类各 ≥50）+22 正样本，`utest_pathsafe` 100% 拦截、`check_path_security` 覆盖门禁；句柄级 TOCTOU 写开口列后续加固 |
| FR-SEC-04 强度指示 | P1 | 05 §2 | UI 走查 |
| FR-SEC-05 密码零落盘 | P0 | 05 §4（I-4 类型强制） | 转储/日志审计用例 | `az::SecureBuffer`（`az/crypto/password.h` + `src/core/crypto/password.cpp`）：唯一秘密载体，禁拷贝/禁移动、无文本转换、`clear`/析构先 `secure_wipe` 再释放，`VirtualLock`/`mlock` 尽力页锁定；日志器收秘密的重载 `= delete`；`JobSpec::to_json()` 不含密码、`jobspec_from_json()` 见 `password` 键即拒（journal 快照同源）；`interact::Answer::secret` 是唯一密码通道，Gate 只存指针。`utest_secure` 以 `static_assert` 钉死流/事件字段/日志/字符串构造/拷贝移动五类出口不可表达，运行期验归零与共享；`utest_interact` 验无缓冲应答被拒。转储过滤（`MiniDumpWriter`）属 T7.4，命令行 `-p` 提示属 T4.4 |
| FR-SEC-06 密码管理器 | P2 | 05 §6 | 明文不落盘 |
| FR-SEC-07 临时擦除 | P2 | 05 §7 | 抽样扫描 |
| FR-SEC-08 可执行告警 | P1 | 05 §5 | 列表可配 |
| FR-GUI-01 主窗口 | P0 | 03 §2 | 千级 ≤300 ms | T5.2 `src/gui/main.cpp`：按 `UI_DESIGN.html` v2 落零分隔三栏（侧栏 224dp / 条目区弹性 / 详情 288dp，不设 Splitter）；主题角色映射设计稿明暗令牌，`ThemedPanel` 承载 sc-low 铺底与 14dp 任务条浮层；150% DPI 实测客户区 1180×760 逻辑，详情与底部栏完整；ToolBar/StatusBar 已按 aurora `a158da08` 外观表态去线，并显式写 12dp / 16·2·16·10 内边距 |
| FR-GUI-02 虚拟列表 | P0 | 03 §3 AZ-GUI-02 | 10 万滚动/搜索 ≤1 s | T5.3 `src/gui/entry_index.*` + `src/gui/main.cpp`：条目源共享 `shared_ptr<const>`，过滤/排序只产 `uint32_t` permutation（`EntryInfo` 不复制），同键稳定；`LazyList(item_extent=32)` 只物化可见行；搜索经 `au::async` 后台算、`MainQueue` 回投换 builder，世代号丢弃迟到结果；列头点击切换排序并显示方向。`utest_gui_entries` 10 万条：过滤 8.7 ms、大小排序 4.7 ms、名称排序 143.6 ms；`AURORAZIP_GUI_STRESS=100000` 实机 100000 items，`file0999` 过滤后 100 items 即时上屏。AI-007 已登记并以场景根缓存清零绕行 |
| FR-GUI-03 拖出拖入 | P0 | 03 §4、04 §4 | 单/多选。T5.7：`src/gui/main.cpp` 的 `EntryList`/`EntryDragRow` 实现落点四态（`accepts_system_drag` + `query_system_drag_accept` + `on_system_drop`，`files_async` 异步解码），拖入分流为「档案 → `open_archive`」「文件/目录 → 向导预填输出 `同目录/<名字>.zip`」；拖出按 4dp 阈值 `begin_system_drag`，`provide` 内以 `az_archive_extract` 物化选中集合（目录选整棵子树）到 `%TEMP%/AuroraZip-drag` 并交 `text/uri-list`，退出清目录；单击/Ctrl/Shift（锚点连选）选集合与 `primary_container` 行底已落，框选列 P1。引擎新增 `extract::Options::selection`（`utest_extract::test_selection`）；ABI 新增 `az_archive_list`/`az_archive_extract`（`utest_api::test_archive_list/test_archive_extract`）；GUI 桥 `src/gui/archive_io.*`（`utest_gui_archive`）。拖出大条目的同步物化限制见 AI-012 |
| FR-GUI-04 压缩向导 | P0 | 03 §4 | 四步 Stepper + 表单校验 + 高级折叠 + 页尾 CLI 反显已落地（`wizard_model` + `utest_gui_wizard`，界面 `main.cpp`）；密码仅提交瞬间进 `SecureBuffer`。设计稿的加密文件名/会话保存复选与强度条待 JobSpec 字段与 P1 估算，列后续 |
| FR-GUI-05 任务中心 | P0 | 03 §5、../ARCHITECTURE.md §3.2/§4 | 10 并发；任务中心数据源为 `az_event_info`。T5.5：`src/gui/task_model.*`（阶段/滑动窗速度/ETA/门控）+ `src/gui/main.cpp`（两行 Dock、860×580 十行展开窗、`Cancel all`/`Clear done`、最多 10 并发、关窗 `Stay`/`Cancel tasks & close`）已落地；采样为 `au::Scheduler::set_interval(200 ms)` 主线程定时器，`az_task_status/wait/free` 收终态。ABI 增 `az_task_pause/resume`（`utest_api::test_pause_resume`）。引擎 Add/Update 每块 `checkpoint()` + 100 ms 节流 Progress（`ProgressSink/ProgressReader`），写循环后与 `finish/swap` 前再查取消，取消不换档；输入读完仍收尾时 UI 显示 `Finalizing`。实机 2 GiB：Done/暂停恢复/取消不落盘/关窗确认均过；`utest_gui_tasks` 与全量 ctest 59/59。滚动与「全部筛选」列 P1 |
| FR-GUI-06 预览 | P1 | 03 §8 | T5.12 第一版：`preview_model` 扩展名判定 + 文本归一/截断（`utest_gui_preview`）；选中后异步解压单条到会话临时目录，worker 解码/读取，主线程代际保护切 ImageView/Text/占位；图片 ≤32 MiB、文本 ≤256 KiB，退出清临时目录。实机图片与文本预览上屏。遗留：错误态细分、文本滚动/复制、缩略图缓存 |
| FR-GUI-07 设置中心 | P0 | 03 §6 | 即改即生效 |
| FR-GUI-07 证据 | P0 | `settings_model.{h,cpp}` + `utest_gui_settings`；`main.cpp` 860×560 六页签 Dialog，`Preferences::instance("aurorazip")` 全量 set+flush，主题即时、压缩/解压默认与关窗闸门已接线（T5.9） | ctest 62/62；实机开关回读一致 |
| FR-GUI-08 主题 | P0 | 03 §1（跟随系统链）、**06 全册**（色板/令牌标定） | 免重启切换；色板回归逐成员断言。T5.1：`src/gui/main.cpp` 以 `Theme::from_style(pinned_style, scheme)` 锁风格档（Windows/macOS/GNOME），`ThemeProvider` + `Window::set_theme_style` 双路注入；`Application::refresh_os_color_scheme()` 初读、`set_on_os_color_scheme` 推 `State<ColorScheme>`，运行期免重启跟随；`SingleInstance` 同轮落地 |
| FR-GUI-09 语言 | P0/P1 | 03 §7 | 即改即生效。T5.8：`i18n/messages_en.json`（基准）+ `messages_zh-Hans-CN.json` 经 `aurora_i18n_generate` 出强类型头与 AUM1 词表；`src/gui/i18n.cpp` 载档并按 `Locale` 解析；GUI 文案全量换词条，`check_no_cjk_literals` 守门。T5.10 热切换：`apply_ui_locale` 写 `g_ui_locale` + `Window::set_locale`，占位/状态行就地更新，`g_locale_revision` 驱动表头/页脚/磁盘余量 `computed` 重算；字符串控件与已打开 Dialog 在下一 tick 用 `set_content` 重建。中↔英双向实机换字、设置窗口保持打开；全量 ctest 62/62。遗留：图标按钮 `semantic_label` 静态解析 → T5.11；日期/数字未 locale 化 |
| FR-GUI-10 最近/收藏 | P1 | ../ARCHITECTURE.md §7 recent | T5.12：`RECENT` 6 槽绑 `au::RecentDocuments`（打开成功记录、去重置顶、Preferences 持久化、空态响应式），设置页可清空；`FAVORITES` 6 槽存 `gui.favorites` 换行路径表，详情星标切换。实机侧栏显示最近档案、收藏空态正常。遗留：无日期列、OS 最近文档投影未接 |
| FR-GUI-11 崩溃恢复 | P1 | ../ARCHITECTURE.md §4 journal、03 §8 | `utest_gui_journal`；强杀 `t512-recovery-crash*.png` |
| FR-GUI-12 无障碍 | P1 | 03 §7、06 §8/§12（焦点环/对比度红线） | NVDA 走查。第一批（T5.11）：`ActionButton`=Button+动态读屏名+Enter/Space 激活，`NavItem`/`EntryDragRow`=ListItem（路径名+selected），`EntryList`=List；图标钮改 ActionButton（AI-023）；`utest_gui_theme` 明暗对比门禁（正文/主按钮 ≥4.5、焦点/轮廓 ≥3；浅色主色 blue-600 满足白字 5.17）纳入 ctest 63/63；实机 Tab 焦点环与 Enter 开模态层通过，表头四列 Enter 切换排序通过；620px 窄窗侧栏/详情折叠、工具栏与表头完整可用（200% 缩放底线）。遗留人工项：NVDA 走查、排序状态播报 |
| FR-GUI-13 属性面板 | P1 | 03 §8（ArchiveMeta 同源），`az_archive_meta_read` | `utest_api`；实机 `t512-meta*.png` |
| FR-GUI-14 空态错误态 | P1 | 03 §3 Resource 三态 | 无档案空态保留「拖入压缩/浏览」引导；打开失败按错误码分密码/损坏/不支持格式/缺分卷/通用五类，条目区中央标题+建议（`warning` 图标），状态栏只留本地化失败句。实机损坏 zip 与 AES 头加密 7z 均显示对应错误态。遗留：错误态没有就地「重新打开/输入密码」按钮 |
| FR-CLI-01 动作指令集 | P0 | 02 §2/§3 | 逐条自动化。`src/cli/spec.cpp` 的静态声明表含 11 个动作互斥组 + `-?/--help` early view（12 动作），`utest_cli` 断言动作/短名/互斥关系，`utest_cli` + CLI 冒烟覆盖 `-l/--help`；短位冻结由 `docs/cli-reserved.md` + `check_cli_reserved` 镜像门禁钉死；逐条语义对照仍属 T8 |
| FR-CLI-02 选项指令集 | P0 | 02 §3（短/长/连写哈希一致用例） | 同上。`src/cli/spec.cpp` 覆盖表 6-2 全量选项与扩展（preset/codepage/progress/log/post-action/extract-mode/`--no-*`），V1.4 冻结位 `-z/--dict/-l/-d` 由 `utest_cli` 钉死；`src/cli/rules.cpp` 在解析前落实规则二/三/四（短组首位动作、末位取值复检、单值 last-wins 归并与告警），`utest_cli` + CLI 冒烟覆盖；`docs/cli-reserved.md` 与声明表由 `tools/check_cli_reserved.py` 逐字比对（23 个短位，含内置 `-V`），短/长/连写哈希一致用例属 T4.9 |
| FR-CLI-03 退出码 | P0 | 02 §5 单源映射表 | 每码触发用例。`include/az/exit_map.h` + `src/core/exit_map.cpp` 是唯一映射表，`utest_exit` 覆盖全部 19 个 `AzErrorCode` 并实测取消 255/缺失档 2；CLI 冒烟实测 0/1/2/7 |
| FR-CLI-04 密码三途径 | P0 | 02 §6、05 §4 | 进程列表审计。`src/cli/credentials.{h,cpp}` 实现 `--password-file`（64 KiB、剥离一个 CRLF/LF、临时串清零）与无回显提示（Win `ReadConsoleW`/POSIX `termios`，重定向回退）；声明表 `--password/-p<pwd>` + long-only `--password-prompt`，裸 `-p` 由 `rules.cpp` 改写成 prompt、不吞下一 token；内联值 stderr 一次性 WARN。三途径统一 `SecureBuffer`，经 `az_job_set_password` 在 ready 句柄附加、start 后拒绝，密码不入 JobSpec JSON。`utest_api`/`utest_shell`/`utest_cli` + 7z AES CLI 冒烟覆盖 |
| FR-CLI-05 listfile/管道 | P0/P1 | 02 §4 | tar/gz 组合。`src/cli/listfiles.cpp` 一层展开 `@listfile`（顺序保留、裸 `@` 7、缺失文件按 I/O 码），`utest_cli` + CLI 建包覆盖；`src/cli/stdin_stage.cpp` 与 runner `run_extract_stdout` 实现 `--stdin`（仅 add、临时文件、条目取档案主干）与 `--stdout`（仅单文件档案、二进制 stdout、多条目 7），`tools/check_cli_streams.py` 做字节级往返 |
| FR-CLI-06 --json | P1 | 02 §4（schema 版本化） | schema 校验。`runner` 手写 `az.list.v1`/`az.test.v1`/`az.info.v1`，三份 schema 在 `codespec/schemas/`；`tools/check_cli_json.py` 用内置最小校验器逐动作 spawn CLI，断言 stdout 只有一行 JSON 且键/类型/枚举/必填全符合 |
| FR-CLI-07 progress/log | P1 | 02 §4、../ARCHITECTURE.md §6 | CI 无污染。`src/cli/progress.{h,cpp}` 按 stderr tty 自动 none，`bar` 100 ms 节流写 stderr；`--log` 经同一 `az_event_cb` 逐事件落 logger；`az_task_start` 已桥接引擎 `EventStream`，`utest_api` 断言 progress 到达回调且 terminal 只一次 |
| FR-CLI-08 GUI/CLI 一致 | P0 | DESIGN AZ-DES-01、02 §8、../ARCHITECTURE.md §3.2 | 哈希一致回归。两端先把意图编译为同一 `az.jobspec.v1`，再经同一 C ABI `az_job_execute`/`az_task_wait` 执行（T3.1，`utest_api`）；求解路径一致由同 JobSpec 保证。`tools/check_cli_consistency.py` 对同一输入分别跑 CLI 与 `azapi.dll` 的 `az_job_execute`（GUI 同款 JobSpec），比对两档案 SHA-256；已接入 ctest。JobSpec 已冻结 31 键（`codespec/schemas/az.jobspec.v1.schema.json` + `specification/07-jobspec.md`）：`to_json()` 规范形、`jobspec_from_json()` 严格类型/必填/未知/重复/尾随，`utest_jobspec` 往返与拒绝用例，`check_jobspec_schema` 门禁核对三处键集 |
| FR-CLI-09 Unicode 输出 | P0 | 02 §4 | 中文回显。Windows 入口 `SetConsole{Output,Input}CP(CP_UTF8)` 并用 `GetCommandLineW`/`CommandLineToArgvW` 重取 UTF-8 argv；`io::fopen_utf8` 统一所有容器/日志/列表文件的 UTF-8 打开，7z SDK 读侧用 `InFile_OpenW`，`fs::enumerate` 的根与条目名走 `io::to_path`/`io::to_utf8`。`tools/check_cli_unicode.py` 用 CP936 不可表示的 emoji+CJK 名对 zip/7z/tar 做建包、JSON 列名、文本回显与 `-e` 解包往返 |
| FR-CLI-10 环境变量 | P2 | 02 §7 | 冲突规则。`src/cli/env_options.cpp` shell 式切分 + 策略护栏：动作/位置/`--`/help/version 拒绝，按 arity 跳过选项值；token 插在 `argv[0]` 与用户参数之间，显式参数 last-wins。`utest_cli` 覆盖切分与拒绝矩阵，`tools/check_cli_env.py` 断言策略 `--json` 生效、显式 `--level 1` 覆盖策略 `--level 9` 后档案哈希一致、违规均 7 |
| FR-SHL-01 经典菜单 | P0 | 04 §2 | Win10 全覆盖。`azshext.dll` 的 `ContextMenu` 插 `AuroraZip` 子菜单八项（Extract here / Smart extract / Extract to named dir / List and preview / ZIP / 7z / Add wizard / Test）；`InvokeCommand` 编 JobSpec → `%TEMP%\AuroraZip-job-*.azjob` → `aurorazip-gui.exe --job-file`，GUI 首帧消费并删文件；`--open` 进列表。`utest_shell_com` 覆盖八项、verb 与 500 项时限；实机 job-file 解压与 --open 已验。轻任务直执行/托盘气泡待后续 |
| FR-SHL-02 新式菜单 | P0 | 04 §3 | 24H2 抽样+回退 |
| FR-SHL-03 多选批量 | P0 | 04 §1/§2、../ARCHITECTURE.md §3.2 | 500 项无超时。`include/az/shell/host.h` 的 `build_job` 纯函数按选中路径直接填 `JobSpec.inputs`（不复制路径内容、不做 I/O），`utest_shell` 用 500 项断言数量与 O(n) 组装；`utest_shell_com` 的 `FakeDrop` 注入 500 项 CF_HDROP，`Initialize` 复制路径后 `QueryContextMenu` 实测 <250 ms，菜单仍八项 |
| FR-SHL-04 拖程序图标 | P1 | 04 §4 | 默认值来自设置 |
| FR-SHL-05 关联管理 | P0 | 04 §4、§6.4 卸载 | 卸载自动清理 |
| FR-SHL-06 预览处理器 | P2 | 04 §4 | 冲突检测 |
| FR-TOOL-01 基准 | P1 | 01 §10 | 量级对照 | `az::tools::benchmark`：三块合成语料（文本/随机/混合，块大小可调）固定切 1 MiB 分片，经 `codec::Registry` + `pipeline::JobPipeline` 并行编解码，预热后 `rounds` 轮取中位数，报压缩/解压 MB/s 与压缩率；`threads` 参数化且分片固定，packed 字节数与线程数无关（`utest_benchmark` 钉住）。`to_json`/`to_csv` 导出，`check_tools_interop` 用 Python `json`/`csv` 复核结构与比值。口径为内存编解码（对齐 7-Zip Benchmark），含 I/O 的端到端墙钟归 SPEC §8.3 外部方案 |
| FR-TOOL-02 批量哈希 | P1 | 01 §10 | 标准向量 | `az::tools::Hasher`/`hash_file`：crc32/crc64/md5/sha1/sha256/blake3 六算法，流式接口任意分块一致；MD5/SHA-1/SHA-256 用 7z SDK 公有领域实现，CRC64 为 ECMA-182，BLAKE3 产品自持（分块/树/根输出）。`utest_hash` 用空串/abc/1024/102400 四组向量 + 1/7/63/64/65/1023/1024/1025 边界复跑，`check_tools_interop` 用 hashlib/zlib 独立重算。BLAKE2sp（§10 候选）未准入，理由见 01 §10 |
| FR-TOOL-03 完整性测试 | P0 | 01 §10 | 条目定位 | `az::tools::test`：与解压共用 `io::open_archive`（分卷合并/嗅探/打开）与 64 KiB 读块 + 取消检查点，逐条解码丢弃、`finish()` 触发容器校验、解码字节数与声明尺寸比对；失败按索引+条目名+错误码记账并继续，目录/链接不解码，无校验和成员计入 `unchecksummed`。`utest_tools` 覆盖干净 zip/7z/tar、坏 CRC 定位到 `broken.txt`（index 1）、截断档案整体失败、取消不计为失败 |
| FR-TOOL-04 zip 修复 | P1 | 01 §4/§10 | 能力如实 | zip reader `supports_repair()` 为真：`OpenOptions::recover_index` 下 EOCD/中央目录不可读时全文件扫 local header 重建索引（按声明长度跳进，避免载荷内签名造假条目；data descriptor 条目无长度→如实不可恢复），`ArchiveMeta::index_rebuilt`/`truncated` 上报。`az::tools::repair` 先验证后写：逐条解码 + `finish()` 校验 + 尺寸比对，通过者由 writer 重压进新档（输出已存在即拒绝、绝不覆盖原件），报告逐条给索引/名字/错误码，`ok()` 只在零丢失时为真。`utest_repair` 覆盖丢 EOCD、坏 CRC 丢弃、完好档案重建、拒绝覆盖、无修复路径的容器、取消、载荷截断、流式条目拒绝；`check_tools_interop` 用 Python zipfile 证明坏档不可读、修复档 CRC 全过。RAR/7z 无此路径，如实 `format-unsupported` |
| FR-TOOL-05 格式转换 | P2 | 01 §10 | 哈希抽样 |
| FR-TOOL-06 分卷合并 | P2 | 01 §10 | 与创建闭环 |
| FR-TOOL-07 信息/注释 | P1 | 01 §10、03 §8 | 面板联动 | `az::tools::inspect`（格式/尺寸账本/条目分类/磁盘大小，仅读目录）+ `read_comment`/`write_comment`：zip 注释经 EOCD 读取、writer 创建时写入、既有档案 `format::zip::set_comment` 原地 patch（不重压、EOCD 非末尾即拒绝）；7z/tar 无档案级注释，读为空、写 `format-unsupported`。`utest_tools` 覆盖创建/替换/清空/UTF-8/超长/7z 拒绝；`check_tools_interop` 用 Python zipfile 复核注释字节与 CRC。GUI 属性面板联动属 03 §8 |
| FR-DEP-01 安装版双架构 | P0 | 04 §6.1/6.4 | 升级保配置 |
| FR-DEP-02 便携版 | P1 | 04 §6.4 | 并存隔离 |
| FR-DEP-03 静默安装 | P1 | 04 §6.4 | SCCM 抽样 |
| FR-DEP-04 自动更新 | P0 | 04 §6.4、../ARCHITECTURE.md §7 策略 | 验签失败中止 |
| FR-DEP-05 卸载清理 | P0 | 04 §6.4 | 残留扫描 |
| FR-DEP-06 崩溃/统计 | P1 | ../ARCHITECTURE.md §6 | 默认关+明示 |
| FR-DEP-07 配置目录 | P1 | ../ARCHITECTURE.md §7 | 绿色隔离 |
| FR-DEP-08 离线无强制联网 | P0 | ../ARCHITECTURE.md §6 编译期可移除遥测 | 抓包审计 |

## 2 非功能需求

| NFR | 设计承接 |
| --- | --- |
| 5.1 性能 | ../ARCHITECTURE.md §9 启动预算；01 §3.1 并行/内存；03 §3 AZ-GUI-02；04 §6.2/6.3 包体与 CLI 裁剪 |
| 5.2 可靠性 | ../ARCHITECTURE.md §4 任务隔离、journal；01 §9 fuzz 入口；取消 ≤1 s（01 §4） |
| 5.3 安全 | 分册 05 全册；04 §6.5 SBOM |
| 5.4 兼容性 | 01 §6 UNC/占位符；04 全册；互操作语料（01 §9） |
| 5.5 无障碍 | 03 §7、06 §8/§12 |
| 5.6 可维护 | I-1/I-2 门禁；04 §6.1 CI 矩阵；01 §9 覆盖率口径 |
| 5.7 本地化 | 03 §7；01 §7 内部 Unicode |
| 5.8 合规 | DESIGN §2/§8；04 §6.5；05 §1 授权边界 |

## 3 遗留待定项（继承 SRS，不阻塞设计评审）

Q5（RAR 创建授权）/ Q6（最低系统版本细化）待评审；更新服务端点与证书供应商、Beta 规模参数、性能机型清单【SRS 标注待定】——设计上均已留接口位（04 §5/§6.4、05 §1），不引入返工。
