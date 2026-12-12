# =============================================================================
# AuroraZip —— 顶层构建脚本（最小可编译骨架）
#
# 目标分层（codespec/DESIGN.md §5）：
#   az_core   引擎核心（纯 C++20，禁止依赖 aurora —— 不变量 I-1）
#   az_pa     平台抽象层占位
#   az_api    适配层 C ABI（只依赖 az_core / az_pa）
#   az_shell  Shell 集成层占位静态库（真实形态为 azshext.dll，见 04 分册 §1）
#   azcli     aurorazip.exe（CLI 前端，经 au::cli 解析）
#   azgui     aurorazip-gui.exe（GUI 前端，经 aurora 组件层）
#
# aurora 框架的引入方式见 cmake/AddAurora.cmake（默认 FetchContent 拉取
# https://github.com/polaris-ni/aurora.git 分支 dev-1.0.0-alpha.12）。
# =============================================================================

cmake_minimum_required(VERSION 3.20)

project(AuroraZip
        VERSION 0.1.0
        DESCRIPTION "AuroraZip - cross-platform archive tool (build skeleton)"
        LANGUAGES CXX C) # C 用于 az_bzip2 等 .c 三方源目标（Ninja 生成器必须显式启用）

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif ()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AZ_BUILD_CLI "Build the aurorazip CLI front-end" ON)
option(AZ_BUILD_GUI "Build the aurorazip GUI front-end" ON)
option(AZ_BUILD_TESTS "Build skeleton unit tests" ON)

# Windows 消费者须自行声明 NOMINMAX（aurora:BUILD_OPTIONS.md §6/§9.5：aurora 顶层
# 的 add_compile_definitions 不向下游传播）。这里刻意不用 add_compile_definitions：
# 它会反向传进 add_subdirectory 引入的 aurora 源码树，与框架自身对
# WIN32_LEAN_AND_MEAN 等宏的定义相撞（实测触发 netioapi.h 解析失败）。
set(AZ_WINDOWS_DEFINITIONS "")
if (WIN32)
    set(AZ_WINDOWS_DEFINITIONS NOMINMAX)
endif ()

# 源文件注释含 UTF-8 中文（引擎侧文档引用、NOLINT 理由）。MSVC 默认按系统代码页
# 解析，GBK 会把 UTF-8 字节偶配吞掉后续 ASCII（实测注释吞掉右括号导致 C1075），
# 与 aurora 框架树（cmake/AddAurora.cmake）同样显式 /utf-8 的口径一致。
if (MSVC)
    add_compile_options(/utf-8)
endif ()

enable_testing()

# ---- 框架引入（必须先于任何链接 aurora 的目标定义）--------------------------
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(AddAurora)

# ---- 压缩算法第三方库（容器语义仍归 az_core，见 AZ-DES-03）------------------
option(AZ_WITH_THIRDPARTY_CODECS "Link battle-tested codec libraries (zlib/bzip2/zstd/lz4)" ON)
set(AZ_CODEC_COMPILE_DEFS "")
if (AZ_WITH_THIRDPARTY_CODECS)
    include(AddThirdParty)
endif ()

# ---- 引擎层：零 aurora 依赖 ------------------------------------------------
add_library(az_core STATIC
        src/core/version.cpp
        src/core/jobspec.cpp
        src/core/error.cpp
        src/core/exit_map.cpp
        src/core/events.cpp
        src/core/logger.cpp
        src/core/engine.cpp
        src/core/crypto/password.cpp
        src/core/crypto/cipher.cpp
        src/core/security/strength.cpp
        src/core/security/risky.cpp
        src/core/codec/codec.cpp
        src/core/codec/backend_thirdparty.cpp
        src/core/codec/backend_lzma.cpp
        src/core/pipeline/compress_pipeline.cpp
        src/core/update/update.cpp
        src/core/task/runner.cpp
        src/core/task/convert.cpp
        src/core/task/merge.cpp
        src/core/extract/extract.cpp
        src/core/interact/interact.cpp
        src/core/tools/benchmark.cpp
        src/core/tools/hash.cpp
        src/core/tools/info.cpp
        src/core/tools/integrity.cpp
        src/core/tools/repair.cpp
        src/core/tools/scan.cpp
        src/core/tools/sfx.cpp
        src/core/codepage/codepage.cpp
        src/core/io/archive.cpp
        src/core/io/path.cpp
        src/core/io/stream.cpp
        src/core/io/volume.cpp
        src/core/io/tempdir.cpp
        src/core/fs/listfile.cpp
        src/core/fs/enumerate.cpp
        src/core/fs/sanitize.cpp
        src/core/format/format.cpp
        src/core/format/archive.cpp
        src/core/format/cab.cpp
        src/core/format/chm.cpp
        src/core/format/lzx_decoder.cpp
        src/core/format/deb.cpp
        src/core/format/ar.cpp
        src/core/format/cpio.cpp
        src/core/format/iso.cpp
        src/core/format/msi.cpp
        src/core/format/rpm.cpp
        src/core/format/wim.cpp
        src/core/format/xpress_decoder.cpp
        src/core/format/registry.cpp
        src/core/format/rar.cpp
        src/core/format/sevenz.cpp
        src/core/format/sevenz_crypto.cpp
        src/core/format/sevenz_writer.cpp
        src/core/format/zip.cpp
        src/core/format/zip_writer.cpp
        src/core/format/tar.cpp
        src/core/format/tar_writer.cpp
        src/core/format/single_stream.cpp
        src/core/format/single_stream_writer.cpp)
target_include_directories(az_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(az_core PUBLIC cxx_std_20)
target_compile_definitions(az_core PUBLIC ${AZ_WINDOWS_DEFINITIONS})

if (TARGET "${AZ_ZLIB_TARGET}")
    target_compile_definitions(az_core PRIVATE AZ_HAVE_ZLIB=1)
    target_link_libraries(az_core PRIVATE "${AZ_ZLIB_TARGET}")
endif ()
if (TARGET "${AZ_BZIP2_TARGET}")
    target_compile_definitions(az_core PRIVATE AZ_HAVE_BZIP2=1)
    target_link_libraries(az_core PRIVATE "${AZ_BZIP2_TARGET}")
endif ()
if (TARGET "${AZ_ZSTD_TARGET}")
    target_compile_definitions(az_core PRIVATE AZ_HAVE_ZSTD=1)
    target_link_libraries(az_core PRIVATE "${AZ_ZSTD_TARGET}")
endif ()
if (TARGET "${AZ_LZ4_TARGET}")
    target_compile_definitions(az_core PRIVATE AZ_HAVE_LZ4=1)
    target_link_libraries(az_core PRIVATE "${AZ_LZ4_TARGET}")
endif ()
if (TARGET "${AZ_7ZSDK_TARGET}")
    target_compile_definitions(az_core PRIVATE AZ_HAVE_LZMA=1 AZ_HAVE_7Z_CONTAINER=1)
    target_link_libraries(az_core PRIVATE "${AZ_7ZSDK_TARGET}")
endif ()
if (TARGET "${AZ_UNRAR_TARGET}")
    # Decode-only RAR4/RAR5 (AGENTS.md rule 7: no writer entry exists, so the
    # define only ever enables src/core/format/rar.cpp's reader registration).
    target_compile_definitions(az_core PRIVATE AZ_HAVE_UNRAR=1)
    target_link_libraries(az_core PRIVATE "${AZ_UNRAR_TARGET}")
endif ()
if (TARGET "${AZ_XZ_TARGET}")
    target_compile_definitions(az_core PRIVATE AZ_HAVE_LZMA_XZ=1)
    target_link_libraries(az_core PRIVATE "${AZ_XZ_TARGET}")
    target_include_directories(az_core PRIVATE "${AZ_XZ_API_DIR}")
endif ()
if (WIN32)
    # BCryptGenRandom backs crypto::fill_random (05 §1, T2.4); the import library must sit
    # on az_core itself because the crypto primitives live here, not in az_pa.
    # advapi32 backs GetFileSecurity/SetFileSecurity for FR-CMP-07 ACL preservation.
    target_link_libraries(az_core PRIVATE bcrypt advapi32)
endif ()

add_library(az_pa STATIC src/pa/platform.cpp src/pa/vault.cpp src/pa/secure_erase.cpp)
target_include_directories(az_pa PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(az_pa PUBLIC az_core)
if (WIN32)
    # DPAPI backs pa::dpapi_protect/unprotect (05 §6, T6.5).
    target_link_libraries(az_pa PUBLIC crypt32)
endif ()

# Crash-report + anonymous-usage diagnostics (ARCH §6, T7.4). Independent
# module, compile-time removable: AZ_ENABLE_DIAGNOSTICS=OFF turns the whole
# target into no-ops with zero dbghelp references (FR-DEP-06, FR-DEP-08).
option(AZ_ENABLE_DIAGNOSTICS "Compile the diagnostics module live" ON)
add_library(az_diagnostics STATIC src/diagnostics/diagnostics.cpp)
target_include_directories(az_diagnostics PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_definitions(az_diagnostics PUBLIC AZ_ENABLE_DIAGNOSTICS=$<BOOL:${AZ_ENABLE_DIAGNOSTICS}>)
if (WIN32 AND AZ_ENABLE_DIAGNOSTICS)
    # MiniDumpWriteDump backs install_crash_handler (FR-DEP-06).
    target_link_libraries(az_diagnostics PUBLIC dbghelp)
endif ()

add_library(az_api STATIC src/api/az_api.cpp)
target_include_directories(az_api PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(az_api PUBLIC az_core az_pa)

# The shell extension loads this module dynamically (04 §1, TASK.md T3.3); the static
# target above stays for CLI/GUI and unit tests that want no DLL boundary.
add_library(azapi SHARED src/api/az_api.cpp)
target_include_directories(azapi PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(azapi PRIVATE az_core az_pa)
target_compile_definitions(azapi PRIVATE AZ_API_SHARED AZ_API_BUILDING)

add_library(az_shell STATIC src/shell/shell_host.cpp src/shell/api_host.cpp)
target_include_directories(az_shell PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(az_shell PUBLIC ${CMAKE_DL_LIBS})

if (WIN32)
    # T6.1：azshext.dll 出口骨架（COM 住 explorer，引擎只经 azapi.dll 动态加载）。
    add_library(azshext SHARED src/shell/azshext.cpp src/shell/azshext.def)
    target_include_directories(azshext PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(azshext PRIVATE az_shell ole32 shlwapi shell32)
    target_compile_definitions(azshext PRIVATE AZSHEXT_BUILDING=1)
    set_target_properties(azshext PROPERTIES PREFIX "" OUTPUT_NAME "azshext")
endif ()

# The CLI declaration table lives in its own target so the table itself can be
# validated/tested without launching the process (TASK.md T4.1).
add_library(az_cli STATIC src/cli/spec.cpp src/cli/rules.cpp src/cli/credentials.cpp src/cli/listfiles.cpp
                          src/cli/progress.cpp src/cli/stdin_stage.cpp src/cli/env_options.cpp)
target_include_directories(az_cli PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src/cli")
target_link_libraries(az_cli PUBLIC az_core az_aurora_interface)
az_setup_aurora_consumer(az_cli)

# ---- 表现层：仅这里触及 aurora ---------------------------------------------
if (AZ_BUILD_CLI)
    add_executable(azcli src/cli/main.cpp)
    set_target_properties(azcli PROPERTIES OUTPUT_NAME "aurorazip")
    target_link_libraries(azcli PRIVATE az_cli az_api az_aurora_interface az_diagnostics)
    if (WIN32)
        target_link_libraries(azcli PRIVATE shell32)
    endif ()
    az_setup_aurora_consumer(azcli)
endif ()

# GUI 视图模型（条目过滤/排序、压缩向导、档案读写桥、设计稿主题映射）单独成库以便
# 无 GUI 环境也能测。主题映射是唯一触及 aurora 颜色/主题类型的一支。
add_library(az_gui_model STATIC src/gui/entry_index.cpp src/gui/wizard_model.cpp src/gui/task_model.cpp
                                src/gui/settings_model.cpp src/gui/theme_model.cpp src/gui/archive_io.cpp
                                src/gui/preview_model.cpp src/gui/journal.cpp)
target_include_directories(az_gui_model PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
                            "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(az_gui_model PUBLIC az_core az_api az_aurora_interface)

if (AZ_BUILD_GUI)
    add_executable(azgui src/gui/main.cpp src/gui/icons.cpp src/gui/i18n.cpp)
    set_target_properties(azgui PROPERTIES OUTPUT_NAME "aurorazip-gui")
    target_link_libraries(azgui PRIVATE az_api az_aurora_interface az_gui_model az_diagnostics)
    if (WIN32)
        target_link_libraries(azgui PRIVATE shell32 powrprof advapi32)
    endif ()
    az_setup_aurora_consumer(azgui)

    # i18n 词表：i18n/*.json（ARB 形态）经 gen_i18n 生成强类型构造函数与 AUM1 二进制，
    # bin 随可执行文件落同目录（AGENTS.md 规则 11：中文只出现在词条文件里）。
    # aurora-issue: AI-016 —— aurora 在自身目录作用域设 `AURORA_GEN_I18N_EXE`，
    # add_subdirectory 的下游看不到它，`aurora_i18n_generate()` 会误报「工具不可用」；
    # 这里按已导出的 `gen_i18n` 目标补回该变量后再调助手。
    if (NOT DEFINED AURORA_GEN_I18N_EXE AND TARGET gen_i18n)
        set(AURORA_GEN_I18N_EXE "$<TARGET_FILE:gen_i18n>")
    endif ()
    if (COMMAND aurora_i18n_generate)
        aurora_i18n_generate(
                TARGET azgui
                NAMESPACE az::msg
                BASE i18n/messages_en.json
                LOCALES i18n/messages_zh-Hans-CN.json
                        i18n/messages_zh-Hant-TW.json
                        i18n/messages_ja.json
                        i18n/messages_ko.json
                OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/i18n"
                ID_BASE 1024)
    else ()
        message(WARNING "aurora_i18n_generate unavailable; azgui falls back to English literals")
    endif ()
endif ()

# ---- 测试骨架 --------------------------------------------------------------
if (AZ_BUILD_TESTS)
    find_program(AZ_PYTHON NAMES python python3)

    add_executable(utest_core tests/utest_core.cpp)
    target_link_libraries(utest_core PRIVATE az_core)
    add_test(NAME utest_core COMMAND utest_core)

    add_executable(utest_events tests/utest_events.cpp)
    target_link_libraries(utest_events PRIVATE az_core)
    add_test(NAME utest_events COMMAND utest_events)

    add_executable(utest_codec tests/utest_codec.cpp)
    target_link_libraries(utest_codec PRIVATE az_core)
    add_test(NAME utest_codec COMMAND utest_codec)

    add_executable(utest_format tests/utest_format.cpp)
    target_link_libraries(utest_format PRIVATE az_core)
    add_test(NAME utest_format COMMAND utest_format)

    add_executable(utest_lzma tests/utest_lzma.cpp)
    target_link_libraries(utest_lzma PRIVATE az_core)
    # The golden cross-decode fixture is located relative to the repo root.
    target_compile_definitions(utest_lzma PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME utest_lzma COMMAND utest_lzma)

    add_executable(utest_7z tests/utest_7z.cpp)
    target_link_libraries(utest_7z PRIVATE az_core)
    target_compile_definitions(utest_7z PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_7z PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/7z")
    add_test(NAME utest_7z COMMAND utest_7z)

    add_executable(utest_rar tests/utest_rar.cpp)
    target_link_libraries(utest_rar PRIVATE az_core)
    target_compile_definitions(utest_rar PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME utest_rar COMMAND utest_rar)

    add_executable(utest_zip tests/utest_zip.cpp)
    target_link_libraries(utest_zip PRIVATE az_core)
    target_compile_definitions(utest_zip PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_zip PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/zip")
    add_test(NAME utest_zip COMMAND utest_zip)

    add_executable(utest_zcrypto tests/utest_zcrypto.cpp)
    target_link_libraries(utest_zcrypto PRIVATE az_core)
    target_compile_definitions(utest_zcrypto PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/zcrypto")
    add_test(NAME utest_zcrypto COMMAND utest_zcrypto)

    add_executable(utest_z7crypto tests/utest_z7crypto.cpp)
    target_link_libraries(utest_z7crypto PRIVATE az_core)
    target_compile_definitions(utest_z7crypto PRIVATE
                               AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
                               AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/z7crypto")
    add_test(NAME utest_z7crypto COMMAND utest_z7crypto)

    add_executable(utest_pipeline tests/utest_pipeline.cpp)
    target_link_libraries(utest_pipeline PRIVATE az_core)
    target_compile_definitions(utest_pipeline PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME utest_pipeline COMMAND utest_pipeline)

    add_executable(utest_update tests/utest_update.cpp)
    target_link_libraries(utest_update PRIVATE az_core)
    target_compile_definitions(utest_update PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop")
    add_test(NAME utest_update COMMAND utest_update)

    add_executable(utest_fs tests/utest_fs.cpp)
    target_link_libraries(utest_fs PRIVATE az_core)
    target_compile_definitions(utest_fs PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop")
    add_test(NAME utest_fs COMMAND utest_fs)

    add_executable(utest_convert tests/utest_convert.cpp)
    target_link_libraries(utest_convert PRIVATE az_core)
    target_compile_definitions(utest_convert PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop")
    add_test(NAME utest_convert COMMAND utest_convert)

    add_executable(utest_pathsafe tests/utest_pathsafe.cpp)
    target_link_libraries(utest_pathsafe PRIVATE az_core)
    target_compile_definitions(utest_pathsafe PRIVATE
                               AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}"
                               AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/pathsafe")
    add_test(NAME utest_pathsafe COMMAND utest_pathsafe)

    add_executable(utest_extract tests/utest_extract.cpp)
    target_link_libraries(utest_extract PRIVATE az_core)
    target_compile_definitions(utest_extract PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/extract")
    add_test(NAME utest_extract COMMAND utest_extract)

    add_executable(utest_codepage tests/utest_codepage.cpp)
    target_link_libraries(utest_codepage PRIVATE az_core)
    target_compile_definitions(utest_codepage PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/codepages")
    add_test(NAME utest_codepage COMMAND utest_codepage)

    add_executable(utest_io tests/utest_io.cpp)
    target_link_libraries(utest_io PRIVATE az_core)
    target_compile_definitions(utest_io PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/io")
    add_test(NAME utest_io COMMAND utest_io)

    add_executable(utest_pa tests/utest_pa.cpp)
    target_link_libraries(utest_pa PRIVATE az_pa)
    add_test(NAME utest_pa COMMAND utest_pa)

    # Update-plan skeleton + updater shell (T7.3, FR-DEP-04): manifests are
    # local in the skeleton; the endpoint, HTTPS fetch and Authenticode land
    # with the real update service. Policy keys come from az_pa.
    add_library(az_updater STATIC src/updater/updater.cpp)
    target_include_directories(az_updater PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(az_updater PUBLIC az_core az_pa)
    add_executable(aurorazip-updater src/updater/main.cpp)
    target_link_libraries(aurorazip-updater PRIVATE az_updater)
    add_executable(utest_updater tests/utest_updater.cpp)
    target_link_libraries(utest_updater PRIVATE az_updater)
    add_test(NAME utest_updater COMMAND utest_updater)

    add_executable(utest_diagnostics tests/utest_diagnostics.cpp)
    target_link_libraries(utest_diagnostics PRIVATE az_diagnostics)
    add_test(NAME utest_diagnostics COMMAND utest_diagnostics)

    add_executable(utest_tools tests/utest_tools.cpp)
    target_link_libraries(utest_tools PRIVATE az_core)
    target_compile_definitions(utest_tools PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/tools")
    add_test(NAME utest_tools COMMAND utest_tools)

    # T9.3: the scan hook is driven by a fake scanner whose exit code encodes the
    # verdict, so exit-code mapping and the timeout path stay deterministic on CI.
    add_executable(az_fake_scanner tests/fake_scanner.cpp)
    add_executable(utest_scan tests/utest_scan.cpp)
    target_link_libraries(utest_scan PRIVATE az_core)
    target_compile_definitions(utest_scan PRIVATE
                               AZ_FAKE_SCANNER="$<TARGET_FILE:az_fake_scanner>"
                               AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/scan")
    add_dependencies(utest_scan az_fake_scanner)
    add_test(NAME utest_scan COMMAND utest_scan)

    if (WIN32)
        # FR-CMP-07: real NTFS attributes/DACL round trip through zip (0x4453) and 7z.
        add_executable(utest_acl tests/utest_acl.cpp)
        target_link_libraries(utest_acl PRIVATE az_core advapi32)
        target_compile_definitions(utest_acl PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/acl")
        add_test(NAME utest_acl COMMAND utest_acl)
    endif ()

    add_executable(utest_hash tests/utest_hash.cpp)
    target_link_libraries(utest_hash PRIVATE az_core)
    target_compile_definitions(utest_hash PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/hash")
    add_test(NAME utest_hash COMMAND utest_hash)

    add_executable(utest_benchmark tests/utest_benchmark.cpp)
    target_link_libraries(utest_benchmark PRIVATE az_core)
    target_compile_definitions(utest_benchmark PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/benchmark")
    add_test(NAME utest_benchmark COMMAND utest_benchmark)

    add_executable(utest_repair tests/utest_repair.cpp)
    target_link_libraries(utest_repair PRIVATE az_core)
    target_compile_definitions(utest_repair PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/repair")
    add_test(NAME utest_repair COMMAND utest_repair)

    add_executable(utest_interact tests/utest_interact.cpp)
    target_link_libraries(utest_interact PRIVATE az_core)
    target_compile_definitions(utest_interact PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/interact")
    add_test(NAME utest_interact COMMAND utest_interact)

    add_executable(utest_secure tests/utest_secure.cpp)
    target_link_libraries(utest_secure PRIVATE az_core)
    add_test(NAME utest_secure COMMAND utest_secure)
    # Concurrency case: a broken cancel path would park a worker forever, so the test is
    # bounded instead of letting CI sit on it.
    set_tests_properties(utest_interact PROPERTIES TIMEOUT 60)

    # Reverse direction for the update modes: the rewritten archives must decode
    # byte-exactly in libarchive (and python zipfile for zip), empty ones included.
    if (AZ_PYTHON)
        add_test(NAME check_update_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_update_interop.py"
                         "${CMAKE_BINARY_DIR}/interop")
        set_tests_properties(check_update_interop PROPERTIES DEPENDS utest_update)
    endif ()

    # Tool layer: python recomputes every digest with its own tables and reads back the
    # zip comment, so neither the hash implementations nor the EOCD patch are self-graded.
    if (AZ_PYTHON)
        add_test(NAME check_tools_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_tools_interop.py"
                         "${CMAKE_BINARY_DIR}/interop")
        set_tests_properties(check_tools_interop PROPERTIES DEPENDS "utest_hash;utest_tools;utest_benchmark;utest_repair")
    endif ()

    # Extraction side: python's zipfile/tarfile re-derive the smart layout from the same
    # spec and compare every byte with what our extractor wrote (two independent decoders).
    if (AZ_PYTHON)
        add_test(NAME check_extract_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_extract_interop.py"
                         "${CMAKE_BINARY_DIR}/interop/extract")
        set_tests_properties(check_extract_interop PROPERTIES DEPENDS utest_extract)
    endif ()

    # Legacy code pages: python decodes the same archives through its own tables
    # (`metadata_encoding`), so our names are checked against a second implementation.
    if (AZ_PYTHON)
        add_test(NAME check_codepage_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_codepage_interop.py"
                         "${CMAKE_BINARY_DIR}/interop/codepages")
        set_tests_properties(check_codepage_interop PROPERTIES DEPENDS utest_codepage)
    endif ()

    # Volume sets: python checks the parts are a faithful byte split of the archive, which
    # is what a `.001` set means to every other tool.
    if (AZ_PYTHON)
        add_test(NAME check_volume_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_volume_interop.py"
                         "${CMAKE_BINARY_DIR}/interop/io")
        set_tests_properties(check_volume_interop PROPERTIES DEPENDS utest_io)
    endif ()

    add_executable(utest_tar tests/utest_tar.cpp)
    target_link_libraries(utest_tar PRIVATE az_core)
    target_compile_definitions(utest_tar PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_tar PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/tar")
    add_test(NAME utest_tar COMMAND utest_tar)

    add_executable(utest_streams tests/utest_streams.cpp)
    target_link_libraries(utest_streams PRIVATE az_core)
    target_compile_definitions(utest_streams PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_streams PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/streams")
    add_test(NAME utest_streams COMMAND utest_streams)

    # Read-only wide formats (T1.6): fixtures come from tools/make_wide_corpus.py and are
    # re-checked against libarchive by check_wide_interop.
    add_executable(utest_cab tests/utest_cab.cpp)
    target_link_libraries(utest_cab PRIVATE az_core)
    target_compile_definitions(utest_cab PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_cab PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/cab")
    add_test(NAME utest_cab COMMAND utest_cab)

    add_executable(utest_rpm tests/utest_rpm.cpp)
    target_link_libraries(utest_rpm PRIVATE az_core)
    target_compile_definitions(utest_rpm PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_rpm PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/rpm")
    add_test(NAME utest_rpm COMMAND utest_rpm)

    add_executable(utest_deb tests/utest_deb.cpp)
    target_link_libraries(utest_deb PRIVATE az_core)
    target_compile_definitions(utest_deb PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_deb PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/deb")
    add_test(NAME utest_deb COMMAND utest_deb)

    add_executable(utest_iso tests/utest_iso.cpp)
    target_link_libraries(utest_iso PRIVATE az_core)
    target_compile_definitions(utest_iso PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_iso PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/iso")
    add_test(NAME utest_iso COMMAND utest_iso)

    add_executable(utest_cpio tests/utest_cpio.cpp)
    target_link_libraries(utest_cpio PRIVATE az_core)
    target_compile_definitions(utest_cpio PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_cpio PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/cpio")
    add_test(NAME utest_cpio COMMAND utest_cpio)

    add_executable(utest_ar tests/utest_ar.cpp)
    target_link_libraries(utest_ar PRIVATE az_core)
    target_compile_definitions(utest_ar PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_ar PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/ar")
    add_test(NAME utest_ar COMMAND utest_ar)

    add_executable(utest_msi tests/utest_msi.cpp)
    target_link_libraries(utest_msi PRIVATE az_core)
    target_compile_definitions(utest_msi PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_msi PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/msi")
    add_test(NAME utest_msi COMMAND utest_msi)

    add_executable(utest_chm tests/utest_chm.cpp)
    target_link_libraries(utest_chm PRIVATE az_core)
    target_compile_definitions(utest_chm PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_chm PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/chm")
    add_test(NAME utest_chm COMMAND utest_chm)

    add_executable(utest_wim tests/utest_wim.cpp)
    target_link_libraries(utest_wim PRIVATE az_core)
    # The XPRESS decoder is an internal unit of the WIM reader; the test drives it directly
    # because no in-tree fixture compresses, so a broken decoder would otherwise pass.
    target_include_directories(utest_wim PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/core/format")
    target_compile_definitions(utest_wim PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(utest_wim PRIVATE AZ_INTEROP_DIR="${CMAKE_BINARY_DIR}/interop/wim")
    add_test(NAME utest_wim COMMAND utest_wim)

    # Reverse golden direction: our writer's archives must decode in libarchive
    # and python zipfile (a second independent parser).
    if (AZ_PYTHON)
        add_test(NAME check_7z_libarchive
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_7z_libarchive.py"
                         "${CMAKE_BINARY_DIR}/interop/7z")
        set_tests_properties(check_7z_libarchive PROPERTIES DEPENDS utest_7z)
        add_test(NAME check_zip_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_zip_interop.py"
                         "${CMAKE_BINARY_DIR}/interop/zip")
        set_tests_properties(check_zip_interop PROPERTIES DEPENDS utest_zip)
        # Encryption has its own independent decoder: pure-Python AES + hashlib, plus
        # libarchive with --passphrase when a bsdtar is installed (T2.1, FR-SEC-02).
        add_test(NAME check_zip_crypto
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_zip_crypto.py"
                         "${CMAKE_BINARY_DIR}/interop/zcrypto")
        set_tests_properties(check_zip_crypto PROPERTIES DEPENDS utest_zcrypto)
        # 7z AES has its own independent validator: the real 7-Zip CLI must accept both
        # the content-encrypted and the -mhe-style header-encrypted writer output (T2.1).
        add_test(NAME check_7z_crypto
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_7z_crypto.py"
                         "${CMAKE_BINARY_DIR}/interop/z7crypto")
        set_tests_properties(check_7z_crypto PROPERTIES DEPENDS utest_z7crypto)
        add_test(NAME check_path_security
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_path_security.py"
                         "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus/path_escape_cases.tsv")
        set_tests_properties(check_path_security PROPERTIES DEPENDS utest_pathsafe)
        add_test(NAME check_tar_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_tar_interop.py"
                         "${CMAKE_BINARY_DIR}/interop/tar")
        set_tests_properties(check_tar_interop PROPERTIES DEPENDS utest_tar)
        add_test(NAME check_streams_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_streams_interop.py"
                         "${CMAKE_BINARY_DIR}/interop/streams")
        set_tests_properties(check_streams_interop PROPERTIES DEPENDS utest_streams)
        # Wide formats have no writer here, so the gate is a second independent decoder
        # (libarchive) reading the same fixtures the readers are tested against.
        add_test(NAME check_wide_interop
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_wide_interop.py"
                         "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(check_wide_interop PROPERTIES DEPENDS "utest_cab;utest_rpm;utest_deb;utest_iso;utest_cpio;utest_ar")
    endif ()

    add_executable(utest_shell tests/utest_shell.cpp)
    target_link_libraries(utest_shell PRIVATE az_shell az_core)
    target_compile_definitions(utest_shell PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    add_dependencies(utest_shell azapi)
    add_test(NAME utest_shell COMMAND utest_shell)

    if (WIN32)
        # T6.1：azshext.dll 的 COM 出口骨架（类工厂 + IContextMenu3 七项）。
        add_executable(utest_shell_com tests/utest_shell_com.cpp)
        target_include_directories(utest_shell_com PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(utest_shell_com PRIVATE azshext ole32 shlwapi shell32)
        add_dependencies(utest_shell_com azshext)
        add_test(NAME utest_shell_com COMMAND utest_shell_com)
    endif ()

    add_executable(utest_cli tests/utest_cli.cpp)
    target_link_libraries(utest_cli PRIVATE az_cli)
    az_setup_aurora_consumer(utest_cli)
    add_test(NAME utest_cli COMMAND utest_cli)

    # FR-CLI-06: the three structured outputs are validated against the versioned
    # schemas by a spawned CLI, so banner/progress leakage onto stdout also fails.
    if (AZ_PYTHON)
        add_test(NAME check_cli_json
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cli_json.py"
                         "$<TARGET_FILE:azcli>")
        set_tests_properties(check_cli_json PROPERTIES DEPENDS "utest_cli;azcli")
        add_test(NAME check_cli_streams
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cli_streams.py"
                         "$<TARGET_FILE:azcli>")
        set_tests_properties(check_cli_streams PROPERTIES DEPENDS "utest_cli;azcli")
        add_test(NAME check_cli_unicode
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cli_unicode.py"
                         "$<TARGET_FILE:azcli>")
        set_tests_properties(check_cli_unicode PROPERTIES DEPENDS "utest_cli;azcli")
        # FR-CLI-01/02 + SPEC 6.1 rule six: every published short letter is frozen and
        # docs/cli-reserved.md is a byte-level mirror of src/cli/spec.cpp.
        add_test(NAME check_cli_reserved
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cli_reserved.py")
        set_tests_properties(check_cli_reserved PROPERTIES DEPENDS "utest_cli")
        # FR-CLI-10: AURORAZIP_OPTIONS is a policy-default prefix; explicit argv wins.
        add_test(NAME check_cli_env
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cli_env.py"
                         "$<TARGET_FILE:azcli>")
        set_tests_properties(check_cli_env PROPERTIES DEPENDS "utest_cli;azcli")
        # FR-CLI-08 / T4.9: CLI argv and the shared JobSpec C ABI must produce identical
        # archive bytes (the GUI path is the same azapi call).
        add_test(NAME check_cli_consistency
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cli_consistency.py"
                         "$<TARGET_FILE:azcli>")
        set_tests_properties(check_cli_consistency PROPERTIES DEPENDS "utest_cli;azcli;azapi")
    endif ()

    add_executable(utest_exit tests/utest_exit.cpp)
    target_link_libraries(utest_exit PRIVATE az_core)
    add_test(NAME utest_exit COMMAND utest_exit)

    # Content risk: password strength bands and the risky-entry scan (TASK.md T2.5).
    add_executable(utest_vault tests/utest_vault.cpp)
    target_link_libraries(utest_vault PRIVATE az_pa)
    add_test(NAME utest_vault COMMAND utest_vault)

    add_executable(utest_security tests/utest_security.cpp)
    target_link_libraries(utest_security PRIVATE az_core)
    target_compile_definitions(utest_security PRIVATE AZ_SECURITY_DIR="${CMAKE_CURRENT_BINARY_DIR}/security_out")
    add_test(NAME utest_security COMMAND utest_security)

    # JobSpec v1 freeze: schema, canonical writer and strict reader share one key set.
    if (AZ_PYTHON)
        add_test(NAME check_jobspec_schema
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_jobspec_schema.py")
    endif ()

    add_executable(utest_jobspec tests/utest_jobspec.cpp)
    target_link_libraries(utest_jobspec PRIVATE az_core)
    add_test(NAME utest_jobspec COMMAND utest_jobspec)

    add_executable(utest_api tests/utest_api.cpp)
    target_link_libraries(utest_api PRIVATE az_api)
    target_compile_definitions(utest_api PRIVATE AZ_REPO_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME utest_api COMMAND utest_api)

    # T5.3: 10 万条目过滤/排序的时间与排列正确性（只测视图模型，不启 GUI）。
    add_executable(utest_gui_entries tests/utest_gui_entries.cpp)
    target_link_libraries(utest_gui_entries PRIVATE az_gui_model)
    add_test(NAME utest_gui_entries COMMAND utest_gui_entries)
    set_tests_properties(utest_gui_entries PROPERTIES TIMEOUT 60)

    # T5.4: 向导校验、JobSpec 编译与 CLI 反显（不启 GUI）。
    add_executable(utest_gui_wizard tests/utest_gui_wizard.cpp)
    target_link_libraries(utest_gui_wizard PRIVATE az_gui_model)
    add_test(NAME utest_gui_wizard COMMAND utest_gui_wizard)
    set_tests_properties(utest_gui_wizard PROPERTIES TIMEOUT 60)

    # T5.5: 任务中心的速度/ETA/状态门控（不启 GUI）。
    add_executable(utest_gui_tasks tests/utest_gui_tasks.cpp)
    target_link_libraries(utest_gui_tasks PRIVATE az_gui_model)
    add_test(NAME utest_gui_tasks COMMAND utest_gui_tasks)
    set_tests_properties(utest_gui_tasks PROPERTIES TIMEOUT 60)

    # T5.8: 设置模型 —— 默认值、范围钳制与键值往返（不启 GUI）。
    add_executable(utest_gui_settings tests/utest_gui_settings.cpp)
    target_link_libraries(utest_gui_settings PRIVATE az_gui_model az_aurora_interface)
    add_test(NAME utest_gui_settings COMMAND utest_gui_settings)
    set_tests_properties(utest_gui_settings PROPERTIES TIMEOUT 60)

    # T5.11: 设计稿色板明暗两档的 WCAG 对比度门禁（纯函数，不启 GUI）。
    add_executable(utest_gui_theme tests/utest_gui_theme.cpp)
    target_link_libraries(utest_gui_theme PRIVATE az_gui_model az_aurora_interface)
    add_test(NAME utest_gui_theme COMMAND utest_gui_theme)
    set_tests_properties(utest_gui_theme PROPERTIES TIMEOUT 60)

    # T5.12: 预览通道判定与文本裁剪（纯函数，不启 GUI）。
    add_executable(utest_gui_preview tests/utest_gui_preview.cpp)
    target_link_libraries(utest_gui_preview PRIVATE az_gui_model)
    add_test(NAME utest_gui_preview COMMAND utest_gui_preview)
    set_tests_properties(utest_gui_preview PROPERTIES TIMEOUT 60)

    # T5.12: 崩溃恢复 journal 往返与清理（纯文件，不启 GUI）。
    add_executable(utest_gui_journal tests/utest_gui_journal.cpp)
    target_link_libraries(utest_gui_journal PRIVATE az_gui_model)
    add_test(NAME utest_gui_journal COMMAND utest_gui_journal)
    set_tests_properties(utest_gui_journal PROPERTIES TIMEOUT 60)

    # T5.7: 档案读写桥 —— 条目枚举与拖出物化（真实容器过 C ABI，不启 GUI）。
    add_executable(utest_gui_archive tests/utest_gui_archive.cpp)
    target_link_libraries(utest_gui_archive PRIVATE az_gui_model)
    add_test(NAME utest_gui_archive COMMAND utest_gui_archive)
    set_tests_properties(utest_gui_archive PROPERTIES TIMEOUT 60)

    # Release gates (TASK.md T8.2/T8.4/T8.5): third-party interop matrix, bounded mutation
    # smoke and the executable security walkthrough. External tools that are not installed
    # are reported as SKIP instead of silently passing.
    if (AZ_PYTHON)
        add_test(NAME check_interop_matrix
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/interop_matrix.py"
                         "$<TARGET_FILE:azcli>" "${CMAKE_BINARY_DIR}/interop/matrix")
        set_tests_properties(check_interop_matrix PROPERTIES DEPENDS azcli TIMEOUT 600)
        add_test(NAME check_release_security
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_release_security.py"
                         --root "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME check_fuzz_smoke
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/fuzz_smoke.py"
                         "$<TARGET_FILE:azcli>" "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus"
                         --iterations 24)
        set_tests_properties(check_fuzz_smoke PROPERTIES DEPENDS azcli TIMEOUT 300)
    endif ()

    # Layer boundary gate (AGENTS.md §3.1): the engine must stay aurora-free.
    if (AZ_PYTHON)
        add_test(NAME check_codespec_xref
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_codespec_xref.py"
                         --root "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME check_core_layer_boundary
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_core_layer_boundary.py")
        # i18n gate (AGENTS.md 规则 11): 上屏中文只许出现在 i18n/*.json，`src/**` 不许有 CJK 字面量。
        add_test(NAME check_no_cjk_literals
                 COMMAND ${AZ_PYTHON} "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_no_cjk_literals.py")
    endif ()
endif ()

az_aurora_configure_summary()
