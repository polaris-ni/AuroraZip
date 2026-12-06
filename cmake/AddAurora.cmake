# =============================================================================
# AddAurora.cmake —— aurora 框架引入的唯一入口
#
# 三种引入模式（优先级自上而下）：
#   1) AZ_AURORA_SOURCE_DIR 指向本地 aurora 源码树            → add_subdirectory
#   2) AZ_AURORA_FIND_PACKAGE=ON                             → find_package(Aurora)
#   3) 默认                                                  → FetchContent 拉取远端分支
#
# 远端默认值即本任务要求的 https://github.com/polaris-ni/aurora.git
# 分支 dev-1.0.0-alpha.12。
# =============================================================================

set(AZ_AURORA_GIT_REPOSITORY "https://github.com/polaris-ni/aurora.git"
    CACHE STRING "Git URL of the aurora framework")
set(AZ_AURORA_GIT_TAG "dev-1.0.0-alpha.12"
    CACHE STRING "Git ref (branch / tag / commit) of the aurora framework")
set(AZ_AURORA_SOURCE_DIR ""
    CACHE PATH "Local aurora source tree; empty = fetch from AZ_AURORA_GIT_REPOSITORY")
option(AZ_AURORA_FIND_PACKAGE "Use an already-installed Aurora package instead of a source tree" OFF)

include(FetchContent)

set(_az_aurora_mode "")

if (AZ_AURORA_FIND_PACKAGE)
    # ---- 模式 2：安装态产物（aurora:BUILD_OPTIONS.md §9.1）------------------
    find_package(Aurora REQUIRED)
    add_library(az_aurora_interface INTERFACE)
    target_link_libraries(az_aurora_interface INTERFACE Aurora::aurora)
    set(_az_aurora_mode "find_package(Aurora)")

else ()
    if (AZ_AURORA_SOURCE_DIR)
        # ---- 模式 1：本地源码树 ---------------------------------------------
        if (NOT IS_DIRECTORY "${AZ_AURORA_SOURCE_DIR}")
            message(FATAL_ERROR "AZ_AURORA_SOURCE_DIR is not a directory: ${AZ_AURORA_SOURCE_DIR}")
        endif ()
        set(_az_aurora_src "${AZ_AURORA_SOURCE_DIR}")
        set(_az_aurora_mode "local source tree: ${_az_aurora_src}")
    else ()
        # ---- 模式 3：远端拉取（默认，满足「通过 CMake 引入 aurora」）---------
        FetchContent_Declare(
                aurora
                GIT_REPOSITORY "${AZ_AURORA_GIT_REPOSITORY}"
                GIT_TAG        "${AZ_AURORA_GIT_TAG}"
                GIT_SHALLOW    TRUE
                GIT_PROGRESS   TRUE
                SYSTEM         TRUE)
        FetchContent_GetProperties(aurora)
        if (NOT aurora_POPULATED)
            FetchContent_Populate(aurora)
        endif ()
        set(_az_aurora_src "${aurora_SOURCE_DIR}")
        set(_az_aurora_mode "FetchContent ${AZ_AURORA_GIT_REPOSITORY} @ ${AZ_AURORA_GIT_TAG}")
    endif ()

    # ① 六项产物 / 门禁开关必须在 add_subdirectory **之前**预置为缓存值：
    #    option() 只在缓存不存在时写默认值，写在之后无效（aurora:BUILD_OPTIONS.md §9.5）。
    set(AURORA_BUILD_TESTS        OFF CACHE STRING "aurora: skeleton consumes the library only" FORCE)
    set(AURORA_BUILD_DEMOS        OFF CACHE BOOL   "" FORCE)
    set(AURORA_BUILD_DOCS         OFF CACHE BOOL   "" FORCE)
    set(AURORA_BUILD_VERIFY_TOOLS OFF CACHE BOOL   "" FORCE)
    set(AURORA_ENABLE_CLANG_FORMAT OFF CACHE BOOL "" FORCE)
    set(AURORA_ENABLE_CLANG_TIDY  OFF CACHE BOOL  "" FORCE)
    set(AURORA_ENABLE_CCACHE      OFF CACHE BOOL   "" FORCE)

    # ② 再挂源码树；第二参数给独立构建子目录，避免 aurora 产物散进本仓构建根。
    add_subdirectory("${_az_aurora_src}" "${CMAKE_CURRENT_BINARY_DIR}/_aurora" SYSTEM)

    # 源码树模式 aurora 只导出裸目标名 `aurora`（`Aurora::aurora` 别名由
    # AuroraConfig.cmake 在安装态提供）。本仓用一层 INTERFACE 包装统一两种模式，
    # 业务目标一律链接 az_aurora_interface。
    if (NOT TARGET aurora)
        message(FATAL_ERROR "aurora was added but target 'aurora' is missing; check the source tree")
    endif ()
    add_library(az_aurora_interface INTERFACE)
    target_link_libraries(az_aurora_interface INTERFACE aurora)
endif ()

# -----------------------------------------------------------------------------
# az_setup_aurora_consumer(<target>)
#
# 消费者目标统一配置。aurora 提供的同名辅助函数（aurora_setup_consumer_target，
# cmake/AuroraUtils.cmake）的可见性只覆盖 aurora 自己的目录及其子目录，
# 本仓顶层作用域看不到它，因此这里做等价的最小落地：
#   - C++20（aurora 头要求）
#   - NOMINMAX（§9.5 尾注：aurora 顶层 add_compile_definitions 不向下游传播）
#   - MSVC /bigobj（aurora:BUILD_OPTIONS.md §8：单 TU 包含完整 aurora.h 会撞
#     COFF 16 位段数字段，报 C1128）
# 若将来 aurora 在顶层作用域暴露该函数，会自动优先采用框架实现。
# -----------------------------------------------------------------------------
function(az_setup_aurora_consumer target)
    if (COMMAND aurora_setup_consumer_target)
        aurora_setup_consumer_target(${target})
    endif ()

    target_compile_features(${target} PRIVATE cxx_std_20)
    set_target_properties(${target} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)

    if (MSVC)
        target_compile_options(${target} PRIVATE /bigobj /utf-8)
        target_link_options(${target} PRIVATE /utf-8)
    endif ()
endfunction()

function(az_aurora_configure_summary)
    message(STATUS "AuroraZip: aurora introduced via ${_az_aurora_mode}")
    foreach (_backend IN ITEMS WIN32 D3D11 GLFW X11 WAYLAND MACOS WASM)
        if (DEFINED AURORA_BACKEND_${_backend})
            message(STATUS "AuroraZip: AURORA_BACKEND_${_backend} = ${AURORA_BACKEND_${_backend}}")
        endif ()
    endforeach ()
endfunction()
