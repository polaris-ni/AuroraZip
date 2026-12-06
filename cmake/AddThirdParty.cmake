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
                URL https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz)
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
            URL https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz)
    FetchContent_Populate(az_bzip2)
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
            URL https://codeload.github.com/facebook/zstd/tar.gz/refs/tags/v1.5.6)
    FetchContent_Populate(az_zstd)
    add_subdirectory("${az_zstd_SOURCE_DIR}/build/cmake" "${CMAKE_CURRENT_BINARY_DIR}/_thirdparty/zstd"
                     EXCLUDE_FROM_ALL)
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
            URL https://codeload.github.com/lz4/lz4/tar.gz/refs/tags/v1.10.0)
    FetchContent_Populate(az_lz4)
    add_subdirectory("${az_lz4_SOURCE_DIR}/build/cmake" "${CMAKE_CURRENT_BINARY_DIR}/_thirdparty/lz4"
                     EXCLUDE_FROM_ALL)
    if (NOT TARGET lz4_static)
        message(FATAL_ERROR "lz4 tarball did not define lz4_static; check build/cmake layout")
    endif ()
    set(AZ_LZ4_TARGET lz4_static)
    message(STATUS "AuroraZip: lz4 linked (v1.10.0, static)")
endif ()

# 7z SDK（LZMA/LZMA2）、brotli、unRAR 在 TASK.md T1.3/T1.7 落地时按同样模式追加；
# 届时同步 LICENSES/third-party-notices.md 与 SBOM（NFR-LEG）。
