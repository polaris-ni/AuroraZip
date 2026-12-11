# =============================================================================
# AddThirdParty.cmake —— 压缩算法第三方库接入（codespec/DESIGN.md §2/§8）
#
# 分工：容器语义（zip/7z/tar 目录结构、加密、分卷）由 az_core 自研；
# 单流算法（deflate/bzip2/zstd/lz4）直接借第三方库实现，注册进 az::codec。
# 这些都不是 aurora 头文件，不违反引擎边界（AGENTS.md 规则 1 / I-1）。
#
# 拉取策略：统一用官方 release tarball（URL），绕开 git 子模块与仓库内
# 构建系统差异；zlib 优先复用 aurora 源码树自带的 zlibstatic。
# =============================================================================

include(FetchContent)

option(AZ_WITH_ZLIB  "Enable the deflate backend (zlib)"  ON)
option(AZ_WITH_BZIP2 "Enable the bzip2 backend"           ON)
option(AZ_WITH_ZSTD  "Enable the zstd backend"            ON)
option(AZ_WITH_LZ4   "Enable the lz4 backend"             ON)

set(AZ_THIRDPARTY_CODECS "" CACHE INTERNAL "Backend defines collected here")

# ---------------------------------------------------------------- zlib ------
set(AZ_ZLIB_TARGET "")
if (AZ_WITH_ZLIB)
    foreach (_candidate zlibstatic ZLIB::ZLIBSTATIC)
        if (TARGET "${_candidate}")
            set(AZ_ZLIB_TARGET "${_candidate}")
            break ()
        endif ()
    endforeach ()

    if (AZ_ZLIB_TARGET)
        message(STATUS "AuroraZip: zlib reused from the aurora tree (${AZ_ZLIB_TARGET})")
    else ()
        set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(
                az_zlib
                URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz
                DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(az_zlib)
        set(AZ_ZLIB_TARGET zlibstatic)
        message(STATUS "AuroraZip: zlib fetched standalone (v1.3.1)")
    endif ()
endif ()

# --------------------------------------------------------------- bzip2 ------
# Upstream ships no CMake file, so we compile the reference sources ourselves.
# The library surface we need (BZ2_bzCompress*/BZ2_bzDecompress*) lives entirely in
# these seven .c files; the CLI tools/tests in the tarball are not built.
if (AZ_WITH_BZIP2)
    FetchContent_Declare(
            az_bzip2
            URL https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    # Upstream has no CMakeLists.txt at all, so MakeAvailable (which forces an
    # add_subdirectory) cannot be used; we only need the sources.  Download with
    # the legacy populate path, scoped to CMP0169 OLD to silence CMake 4.4+.
    if (POLICY CMP0169)
        cmake_policy(PUSH)
        cmake_policy(SET CMP0169 OLD)
    endif ()
    FetchContent_Populate(az_bzip2)
    if (POLICY CMP0169)
        cmake_policy(POP)
    endif ()
    add_library(az_bzip2 STATIC
            "${az_bzip2_SOURCE_DIR}/blocksort.c"
            "${az_bzip2_SOURCE_DIR}/huffman.c"
            "${az_bzip2_SOURCE_DIR}/crctable.c"
            "${az_bzip2_SOURCE_DIR}/randtable.c"
            "${az_bzip2_SOURCE_DIR}/compress.c"
            "${az_bzip2_SOURCE_DIR}/decompress.c"
            "${az_bzip2_SOURCE_DIR}/bzlib.c")
    target_include_directories(az_bzip2 PUBLIC "${az_bzip2_SOURCE_DIR}")
    if (MSVC)
        target_compile_definitions(az_bzip2 PRIVATE _CRT_SECURE_NO_DEPRECATE _CRT_NONSTDC_NO_DEPRECATE)
    endif ()
    set(AZ_BZIP2_TARGET az_bzip2)
    message(STATUS "AuroraZip: bzip2 reference sources compiled (1.0.8)")
endif ()

# ---------------------------------------------------------------- zstd ------
if (AZ_WITH_ZSTD)
    set(ZSTD_BUILD_PROGRAMS  OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_SHARED    OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_STATIC    ON  CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_CONTRIB   OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_TESTS     OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
            az_zstd
            URL https://codeload.github.com/facebook/zstd/tar.gz/refs/tags/v1.5.6
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            SOURCE_SUBDIR build/cmake
            EXCLUDE_FROM_ALL TRUE)
    FetchContent_MakeAvailable(az_zstd)
    if (NOT TARGET libzstd_static)
        message(FATAL_ERROR "zstd tarball did not define libzstd_static; check build/cmake layout")
    endif ()
    set(AZ_ZSTD_TARGET libzstd_static)
    message(STATUS "AuroraZip: zstd linked (v1.5.6, static)")
endif ()

# ----------------------------------------------------------------- lz4 ------
if (AZ_WITH_LZ4)
    set(LZ4_BUILD_CLI      OFF CACHE BOOL "" FORCE)
    set(LZ4_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(LZ4_BUILD_SHARED   OFF CACHE BOOL "" FORCE)
    set(LZ4_BUILD_STATIC   ON  CACHE BOOL "" FORCE)
    FetchContent_Declare(
            az_lz4
            URL https://codeload.github.com/lz4/lz4/tar.gz/refs/tags/v1.10.0
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
            SOURCE_SUBDIR build/cmake
            EXCLUDE_FROM_ALL TRUE)
    FetchContent_MakeAvailable(az_lz4)
    if (NOT TARGET lz4_static)
        message(FATAL_ERROR "lz4 tarball did not define lz4_static; check build/cmake layout")
    endif ()
    set(AZ_LZ4_TARGET lz4_static)
    message(STATUS "AuroraZip: lz4 linked (v1.10.0, static)")
endif ()

# ------------------------------------------------------- 7z SDK (LZMA) ------
# LZMA1/LZMA2 single-stream algorithm from the official 7-Zip source tree
# (ip7z/7zip, tag pinned to the 26.06 cross-solution baseline, SPEC.md 8.2).
# Upstream has no CMake build for the raw C/ sources we need, so -- like bzip2 --
# we compile the minimal file set ourselves. Z7_ST=1 (single-thread mode) prunes
# every Mt* / threading path at the preprocessor level, which keeps the object set
# to seven public-domain .c files and pulls in no process/thread API surface.
#
# License: every file compiled here carries "Igor Pavlov : Public domain" in its
# header (verified against the 26.06 tag). Container-level 7z.cpp and the Rar*
# decoders are NOT compiled in this phase, so no LGPL code links yet. Registered
# in LICENSES/third-party-notices.md (AGENTS.md rule 13 / NFR-LEG).
set(AZ_7ZSDK_TARGET "")
option(AZ_WITH_7ZSDK "Enable the LZMA/LZMA2 backend (7z SDK C sources)" ON)
if (AZ_WITH_7ZSDK)
    FetchContent_Declare(
            az_7zsdk
            URL https://github.com/ip7z/7zip/archive/refs/tags/26.06.tar.gz
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    if (POLICY CMP0169)
        cmake_policy(PUSH)
        cmake_policy(SET CMP0169 OLD)
    endif ()
    FetchContent_Populate(az_7zsdk)
    if (POLICY CMP0169)
        cmake_policy(POP)
    endif ()
    set(AZ_7ZSDK_SRC_DIR "${az_7zsdk_SOURCE_DIR}/C")
    if (NOT EXISTS "${AZ_7ZSDK_SRC_DIR}/LzmaDec.c")
        message(FATAL_ERROR "7z SDK tarball layout unexpected: ${AZ_7ZSDK_SRC_DIR}")
    endif ()
    add_library(az_7zsdk STATIC
            "${AZ_7ZSDK_SRC_DIR}/LzmaLib.c"
            "${AZ_7ZSDK_SRC_DIR}/LzmaEnc.c"
            "${AZ_7ZSDK_SRC_DIR}/LzmaDec.c"
            "${AZ_7ZSDK_SRC_DIR}/LzFind.c"
            "${AZ_7ZSDK_SRC_DIR}/LzFindOpt.c"
            "${AZ_7ZSDK_SRC_DIR}/Alloc.c"
            "${AZ_7ZSDK_SRC_DIR}/CpuArch.c"
            # --- 7z container reader closure (TASK.md T1.3) ---
            # These are the SDK's own C parse/decode sources; each header states
            # "Igor Pavlov : Public domain" (verified against the 26.06 tag), same
            # license basis as the LZMA codec files above. No CPP/ layer, no writer.
            "${AZ_7ZSDK_SRC_DIR}/7zArcIn.c"
            "${AZ_7ZSDK_SRC_DIR}/7zDec.c"
            "${AZ_7ZSDK_SRC_DIR}/7zBuf.c"
            "${AZ_7ZSDK_SRC_DIR}/7zBuf2.c"
            "${AZ_7ZSDK_SRC_DIR}/7zCrc.c"
            "${AZ_7ZSDK_SRC_DIR}/7zCrcOpt.c"
            "${AZ_7ZSDK_SRC_DIR}/7zStream.c"
            "${AZ_7ZSDK_SRC_DIR}/7zFile.c"
            "${AZ_7ZSDK_SRC_DIR}/7zAlloc.c"
            "${AZ_7ZSDK_SRC_DIR}/Lzma2Dec.c"
            "${AZ_7ZSDK_SRC_DIR}/Bcj2.c"
            "${AZ_7ZSDK_SRC_DIR}/Bra.c"
            "${AZ_7ZSDK_SRC_DIR}/Bra86.c"
            "${AZ_7ZSDK_SRC_DIR}/BraIA64.c"
            "${AZ_7ZSDK_SRC_DIR}/Delta.c"
            "${AZ_7ZSDK_SRC_DIR}/Ppmd7.c"
            "${AZ_7ZSDK_SRC_DIR}/Ppmd7Dec.c"
            # --- 7z container writer closure (TASK.md T1.3) ---
            # Encoder primitives for Copy/LZMA/LZMA2/PPMD/BCJ2. The container header
            # itself is product-owned (DESIGN.md AZ-DES-03); the SDK contributes only
            # these public-domain codecs, same license basis as the decoder closure.
            "${AZ_7ZSDK_SRC_DIR}/Lzma2Enc.c"
            "${AZ_7ZSDK_SRC_DIR}/Ppmd7Enc.c"
            "${AZ_7ZSDK_SRC_DIR}/Bcj2Enc.c"
            # --- digest backends (TASK.md T1.15) ---
            # Same public-domain C files the SDK ships; MD5/SHA-1/SHA-256 only, since the
            # registry's CRC32/CRC64/BLAKE3 are product code (01 §10).
            "${AZ_7ZSDK_SRC_DIR}/Md5.c"
            "${AZ_7ZSDK_SRC_DIR}/Sha1.c"
            "${AZ_7ZSDK_SRC_DIR}/Sha1Opt.c"
            "${AZ_7ZSDK_SRC_DIR}/Sha256.c"
            "${AZ_7ZSDK_SRC_DIR}/Sha256Opt.c"
            # --- cipher core (TASK.md T2.1) ---
            # Same public-domain C files ("Igor Pavlov : Public domain"). Only the block
            # cipher is borrowed; the modes, KDF and the AE/ZipCrypto framing are product
            # code in src/core/crypto (05 §1).
            "${AZ_7ZSDK_SRC_DIR}/Aes.c"
            "${AZ_7ZSDK_SRC_DIR}/AesOpt.c")
    target_include_directories(az_7zsdk PUBLIC "${AZ_7ZSDK_SRC_DIR}")
    target_compile_definitions(az_7zsdk PUBLIC Z7_ST=1)
    # The SDK's C decoder gates PPMD behind Z7_PPMD_SUPPORT (off by default).
    # Both the 7z reader and the writer advertise PPMD, so compile the decoder in.
    target_compile_definitions(az_7zsdk PRIVATE Z7_PPMD_SUPPORT=1)
    if (MSVC)
        target_compile_definitions(az_7zsdk PRIVATE _CRT_SECURE_NO_DEPRECATE)
    endif ()
    set(AZ_7ZSDK_TARGET az_7zsdk)
    message(STATUS "AuroraZip: 7z SDK compiled (26.06, Z7_ST): LZMA codec + 7z container reader/writer")
endif ()

# ------------------------------------------------------------------ xz ------
# xz container framing (FR-FMT-01/08, TASK.md T1.5): liblzma provides the .xz
# stream encoder/decoder; the container layer (magic, index, footer) is upstream's
# framing, not ours, so we link the library instead of hand-rolling block codecs.
# Built static, tools/tests/docs off. License: liblzma sources are public domain
# (0BSD-style grant in COPYING); the CLI tools are GPL and are NOT compiled.
# Pinned to >= 5.4.7: the 5.6.0/5.6.1 backdoored releases predate this pin.
set(AZ_XZ_TARGET "")
option(AZ_WITH_XZ "Enable the xz container (liblzma)" ON)
if (AZ_WITH_XZ)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    # include(CTest) in xz's optional tests file registers its suite into our ctest
    # unless BUILD_TESTING is off; the tools are also upstream programs we never run.
    set(BUILD_TESTING   OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_XZ      OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_XZDEC   OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_LZMADEC OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_LZMAINFO OFF CACHE BOOL "" FORCE)
    set(XZ_TOOL_SYMLINKS OFF CACHE BOOL "" FORCE)
    set(XZ_DOCS         OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
            az_xz
            # codeload tag archive: release assets under /releases/download/ are
            # unstable behind some corporate proxies (connection reset mid-transfer).
            URL https://codeload.github.com/tukaani-project/xz/tar.gz/refs/tags/v5.8.3
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(az_xz)
    if (NOT TARGET liblzma)
        message(FATAL_ERROR "xz tarball did not define liblzma; check the CMake layout")
    endif ()
    # Consumers include lzma.h through AZ_XZ_API_DIR (set below): liblzma's own
    # interface include points at an install-layout path, and adding a build-tree
    # absolute path to an exportable target's INTERFACE property fails at generate.
    set(AZ_XZ_API_DIR "${az_xz_SOURCE_DIR}/src/liblzma/api")
    set(AZ_XZ_TARGET liblzma)
    message(STATUS "AuroraZip: liblzma linked (5.8.3, static)")
endif ()

# 7z 容器读写（solid / BCJ2 / PPMD）已随 T1.3 接入；AES/SHA-1 分组原语已随 T2.1
# 第一批接入（zip AE），Rar* 只读解码器仍在后续批次；届时继续同步
# LICENSES/third-party-notices.md 与 SBOM（NFR-LEG / 04 §6.5）。

# ------------------------------------------------------- unRAR (RAR read) ----
# RAR4/RAR5 extraction from the vendor's own unRAR source drop (rarlab.com,
# unrarsrc-7.1.6, SHA-256 pinned below). The product has no RAR *writer*, so only
# the decode half of the tree is compiled: the official `lib` object set plus
# dll.cpp (the documented `RAROpenArchiveEx` / `RARReadHeaderEx` / `RARProcessFile`
# entry points from dll.hpp) with RARDLL defined. The console UI objects
# (consio/uiconsole) compile to their RARDLL stubs and are never called.
#
# License: unRAR is free to use for extraction-only; the terms forbid using its
# source to build a RAR *compressor* and require the notice to travel with the
# binary (LICENSES/third-party-notices.md, AGENTS.md rule 13 -- legal review
# recorded there before this link was enabled). No file is patched in place;
# any future fix must land in third_party/overlay/unrar.
set(AZ_UNRAR_TARGET "")
option(AZ_WITH_UNRAR "Enable the unRAR decode-only backend (RAR4/RAR5 extraction)" ON)
if (AZ_WITH_UNRAR)
    # Plain DOWNLOAD + EXTRACT instead of FetchContent: this tree builds with
    # FETCHCONTENT_FULLY_DISCONNECTED=ON in CI, which refuses to fetch a dependency
    # that is not populated yet. An explicit download with a pinned SHA-256 behaves
    # identically online and offline (second run reuses the cached tarball).
    set(AZ_UNRAR_VERSION "7.1.6")
    set(AZ_UNRAR_CACHE_DIR "${CMAKE_BINARY_DIR}/_third_party")
    set(AZ_UNRAR_TARBALL "${AZ_UNRAR_CACHE_DIR}/unrarsrc-${AZ_UNRAR_VERSION}.tar.gz")
    set(AZ_UNRAR_EXTRACT_DIR "${AZ_UNRAR_CACHE_DIR}/unrar-src")
    if (NOT EXISTS "${AZ_UNRAR_TARBALL}")
        file(MAKE_DIRECTORY "${AZ_UNRAR_CACHE_DIR}")
        message(STATUS "AuroraZip: fetching unRAR ${AZ_UNRAR_VERSION}")
        file(DOWNLOAD "https://www.rarlab.com/rar/unrarsrc-${AZ_UNRAR_VERSION}.tar.gz"
                "${AZ_UNRAR_TARBALL}"
                EXPECTED_HASH SHA256=ca5e1da37dd6fa1b78bb5ed675486413f79e4a917709744aa04b6f93dfd914f0
                TLS_VERIFY ON STATUS AZ_UNRAR_DL_STATUS)
        list(GET AZ_UNRAR_DL_STATUS 0 AZ_UNRAR_DL_CODE)
        if (NOT AZ_UNRAR_DL_CODE EQUAL 0)
            list(GET AZ_UNRAR_DL_STATUS 1 AZ_UNRAR_DL_TEXT)
            message(FATAL_ERROR "unRAR download failed (${AZ_UNRAR_DL_TEXT}). "
                    "Place unrarsrc-${AZ_UNRAR_VERSION}.tar.gz at ${AZ_UNRAR_TARBALL} "
                    "to build offline, or configure with -DAZ_WITH_UNRAR=OFF.")
        endif ()
    endif ()
    if (NOT EXISTS "${AZ_UNRAR_EXTRACT_DIR}/unrar/dll.hpp")
        file(ARCHIVE_EXTRACT INPUT "${AZ_UNRAR_TARBALL}" DESTINATION "${AZ_UNRAR_EXTRACT_DIR}")
    endif ()
    set(AZ_UNRAR_SRC_DIR "${AZ_UNRAR_EXTRACT_DIR}/unrar")
    if (NOT EXISTS "${AZ_UNRAR_SRC_DIR}/dll.hpp")
        message(FATAL_ERROR "unRAR tarball layout changed: dll.hpp not under unrar/. "
                "Pin a new URL_HASH together with the source list in this block.")
    endif ()
    add_library(az_unrar STATIC
            # --- decode core (unrar makefile OBJECTS) ---
            "${AZ_UNRAR_SRC_DIR}/rar.cpp"
            "${AZ_UNRAR_SRC_DIR}/strlist.cpp"
            "${AZ_UNRAR_SRC_DIR}/strfn.cpp"
            "${AZ_UNRAR_SRC_DIR}/pathfn.cpp"
            "${AZ_UNRAR_SRC_DIR}/smallfn.cpp"
            "${AZ_UNRAR_SRC_DIR}/global.cpp"
            "${AZ_UNRAR_SRC_DIR}/file.cpp"
            "${AZ_UNRAR_SRC_DIR}/filefn.cpp"
            "${AZ_UNRAR_SRC_DIR}/filcreat.cpp"
            "${AZ_UNRAR_SRC_DIR}/archive.cpp"
            "${AZ_UNRAR_SRC_DIR}/arcread.cpp"
            "${AZ_UNRAR_SRC_DIR}/unicode.cpp"
            "${AZ_UNRAR_SRC_DIR}/system.cpp"
            "${AZ_UNRAR_SRC_DIR}/crypt.cpp"
            "${AZ_UNRAR_SRC_DIR}/crc.cpp"
            "${AZ_UNRAR_SRC_DIR}/rawread.cpp"
            "${AZ_UNRAR_SRC_DIR}/encname.cpp"
            "${AZ_UNRAR_SRC_DIR}/resource.cpp"
            "${AZ_UNRAR_SRC_DIR}/match.cpp"
            "${AZ_UNRAR_SRC_DIR}/timefn.cpp"
            "${AZ_UNRAR_SRC_DIR}/rdwrfn.cpp"
            "${AZ_UNRAR_SRC_DIR}/consio.cpp"
            "${AZ_UNRAR_SRC_DIR}/options.cpp"
            "${AZ_UNRAR_SRC_DIR}/errhnd.cpp"
            "${AZ_UNRAR_SRC_DIR}/rarvm.cpp"
            "${AZ_UNRAR_SRC_DIR}/secpassword.cpp"
            "${AZ_UNRAR_SRC_DIR}/rijndael.cpp"
            "${AZ_UNRAR_SRC_DIR}/getbits.cpp"
            "${AZ_UNRAR_SRC_DIR}/sha1.cpp"
            "${AZ_UNRAR_SRC_DIR}/sha256.cpp"
            "${AZ_UNRAR_SRC_DIR}/blake2s.cpp"
            "${AZ_UNRAR_SRC_DIR}/hash.cpp"
            "${AZ_UNRAR_SRC_DIR}/extinfo.cpp"
            "${AZ_UNRAR_SRC_DIR}/extract.cpp"
            "${AZ_UNRAR_SRC_DIR}/volume.cpp"
            "${AZ_UNRAR_SRC_DIR}/list.cpp"
            "${AZ_UNRAR_SRC_DIR}/find.cpp"
            "${AZ_UNRAR_SRC_DIR}/unpack.cpp"
            "${AZ_UNRAR_SRC_DIR}/headers.cpp"
            "${AZ_UNRAR_SRC_DIR}/threadpool.cpp"
            "${AZ_UNRAR_SRC_DIR}/rs16.cpp"
            "${AZ_UNRAR_SRC_DIR}/cmddata.cpp"
            "${AZ_UNRAR_SRC_DIR}/ui.cpp"
            "${AZ_UNRAR_SRC_DIR}/largepage.cpp"
            # Windows-only helpers the extraction path calls unconditionally on WIN32
            # (OS version probe, Mark-of-the-Web handling on extracted files).
            # win32lnk/win32stm/win32acl are *textually included* by extinfo.cpp, not
            # standalone translation units, so they must not appear here.
            "${AZ_UNRAR_SRC_DIR}/isnt.cpp"
            "${AZ_UNRAR_SRC_DIR}/motw.cpp"
            # --- dll surface (unrar makefile LIB_OBJ) ---
            "${AZ_UNRAR_SRC_DIR}/filestr.cpp"
            "${AZ_UNRAR_SRC_DIR}/scantree.cpp"
            "${AZ_UNRAR_SRC_DIR}/qopen.cpp"
            "${AZ_UNRAR_SRC_DIR}/dll.cpp")
    target_include_directories(az_unrar PUBLIC "${AZ_UNRAR_SRC_DIR}")
    target_compile_definitions(az_unrar PUBLIC RARDLL=1)
    # SILENT keeps the dll layer from prompting on stdin; RAR_SMP enables the
    # thread pool already in the object set. No product symbol is defined here.
    target_compile_definitions(az_unrar PRIVATE SILENT=1 RAR_SMP=1 _CRT_SECURE_NO_WARNINGS=1)
    if (WIN32)
        # unrar's os.hpp pulls <windows.h>/<shlwapi.h> and the real Win32 code paths
        # behind `_WIN_ALL`; without it isnt/motw compile to empty TUs and the DLL
        # surface fails to link (WinNT, MarkOfTheWeb, ...).
        target_compile_definitions(az_unrar PRIVATE _WIN_ALL=1)
        target_link_libraries(az_unrar PRIVATE advapi32 shell32 shlwapi comctl32 ole32 user32)
    endif ()
    if (MSVC)
        # Vendor code is 1990s-style C++: it builds clean at /W0. Warning hygiene
        # for our own translation units is enforced elsewhere (check_no_cjk, etc.).
        target_compile_options(az_unrar PRIVATE /W0 /utf-8)
    endif ()
    set(AZ_UNRAR_TARGET az_unrar)
    message(STATUS "AuroraZip: unRAR decode backend linked (7.1.6, read-only)")
endif ()
