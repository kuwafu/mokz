cmake_minimum_required(VERSION 3.20)

project(fcitx5-mokz VERSION 2.4.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Windows (MSVC): 全ターゲットで静的 CRT (/MT / /MTd) を統一し、
# ホストアプリとの vcruntime 競合・LNK2038 不一致・AppContainer での外部 DLL ロード失敗を防ぐ
if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# プラットフォーム・アーキテクチャ自動判定に基づく既定オプション
set(_MOKZ_IS_X86 OFF)
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(_MOKZ_IS_X86 ON)
endif()

set(_MOKZ_DEFAULT_CORE ON)
if(_MOKZ_IS_X86)
    # Windows x86 ビルドでは薄い TSF TIP DLL (+ IPC / CLI) のみ構築し、エンジンコアはビルドしない
    set(_MOKZ_DEFAULT_CORE OFF)
endif()

set(_MOKZ_DEFAULT_FCITX5 OFF)
set(_MOKZ_DEFAULT_IBUS "OFF")
if(UNIX AND NOT APPLE)
    set(_MOKZ_DEFAULT_FCITX5 ON)
    set(_MOKZ_DEFAULT_IBUS "AUTO")
endif()

set(_MOKZ_DEFAULT_WIN_SERVER OFF)
if(WIN32 AND NOT _MOKZ_IS_X86)
    set(_MOKZ_DEFAULT_WIN_SERVER ON)
endif()

set(_MOKZ_DEFAULT_WIN_CLI OFF)
if(WIN32)
    set(_MOKZ_DEFAULT_WIN_CLI ON)
endif()

set(_MOKZ_DEFAULT_WIN_TSF OFF)
if(WIN32)
    set(_MOKZ_DEFAULT_WIN_TSF ON)
endif()

option(MOKZ_BUILD_CORE       "Build platform-agnostic mokz_core library"         ${_MOKZ_DEFAULT_CORE})
option(MOKZ_BUILD_CONFIG_CLI "Build dependency-free mokz config CLI tool"        ON)
option(MOKZ_BUILD_FCITX5     "Build Linux Fcitx5 addon frontend"                 ${_MOKZ_DEFAULT_FCITX5})
set(MOKZ_BUILD_IBUS "${_MOKZ_DEFAULT_IBUS}" CACHE STRING "Build Linux IBus engine frontend (AUTO, ON, OFF)")
set_property(CACHE MOKZ_BUILD_IBUS PROPERTY STRINGS AUTO ON OFF)
option(MOKZ_BUILD_IPC        "Build mokz_ipc library (protocol + Win32 pipe)"    ON)
option(MOKZ_BUILD_WIN_SERVER   "Build Windows x64 mokz_server.exe"                 ${_MOKZ_DEFAULT_WIN_SERVER})
option(MOKZ_BUILD_WIN_SETTINGS "Build Windows x64 mokz_settings.exe"               ${_MOKZ_DEFAULT_WIN_SERVER})
option(MOKZ_BUILD_WIN_CLI    "Build Windows x64/x86 mokz_ipc_cli.exe"            ${_MOKZ_DEFAULT_WIN_CLI})
option(MOKZ_BUILD_WIN_BENCH  "Build Windows x64 mokz_bench.exe"                  ${_MOKZ_DEFAULT_WIN_SERVER})
option(MOKZ_BUILD_WIN_TSF    "Build Windows x64/x86 mokz_tsf_*.dll (TSF TIP)"    ${_MOKZ_DEFAULT_WIN_TSF})
option(MOKZ_BUILD_TESTS      "Build unit and multithreaded tests"                ON)

# Linux / MinGW 向け再現ビルド用パス正規化とベースライン最適化フラグ
if(NOT MSVC)
    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.")
    if(WIN32)
        add_compile_definitions(_WIN32_WINNT=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    if(CMAKE_BUILD_TYPE STREQUAL "Release" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        add_compile_options(-O3 -march=x86-64-v2)
    endif()
endif()

# ストレージパス・排他ロック・原子置換ヘルパー（mokz_config / mokz_user_dict_import / mokz_core / mokz_settings / cli 共有）
if(WIN32)
    add_library(mokz_storage_paths STATIC
        core/src/platform/storage_paths_win32.cpp
    )
    target_link_libraries(mokz_storage_paths PUBLIC shell32 ole32 advapi32)
else()
    add_library(mokz_storage_paths STATIC
        core/src/platform/storage_paths_posix.cpp
    )
endif()
target_include_directories(mokz_storage_paths PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
)
if(MSVC)
    target_compile_options(mokz_storage_paths PRIVATE /utf-8 /W4 /permissive- /EHsc /Zc:__cplusplus)
    target_compile_definitions(mokz_storage_paths PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
else()
    target_compile_options(mokz_storage_paths PRIVATE -Wall -Wextra -Wpedantic)
endif()

# 依存最小の正本設定ファイルライブラリ (config.ini パーサー / バリデーション / アトミック保存)
add_library(mokz_config STATIC
    core/src/config/mokz_config.cpp
)
target_include_directories(mokz_config PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
)
target_link_libraries(mokz_config PUBLIC
    mokz_storage_paths
)
if(WIN32)
    target_link_libraries(mokz_config PUBLIC shell32 ole32)
endif()
if(MSVC)
    target_compile_options(mokz_config PRIVATE /utf-8 /W4 /permissive- /EHsc /Zc:__cplusplus)
    target_compile_definitions(mokz_config PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
else()
    target_compile_options(mokz_config PRIVATE -Wall -Wextra -Wpedantic)
endif()

# 緩いユーザー辞書 TSV パーサ / マージ共通モジュール（mokz_core / mokz_settings / tests 共有）
add_library(mokz_user_dict_import STATIC
    core/src/storage/user_dict_import.cpp
)
target_include_directories(mokz_user_dict_import PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
)
target_link_libraries(mokz_user_dict_import PUBLIC
    mokz_config
    mokz_storage_paths
)
if(MSVC)
    target_compile_options(mokz_user_dict_import PRIVATE /utf-8 /W4 /permissive- /EHsc /Zc:__cplusplus)
else()
    target_compile_options(mokz_user_dict_import PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(MOKZ_BUILD_CONFIG_CLI)
    add_subdirectory(cli)
endif()

if(MOKZ_BUILD_CORE)
    file(GLOB_RECURSE MARISA_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/marisa/lib/marisa/*.cc"
    )
    add_library(marisa_static STATIC ${MARISA_SOURCES})
    target_include_directories(marisa_static PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/marisa/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/marisa/lib"
    )
    if(MSVC)
        # 外部ライブラリの MSVC 警告を局所抑制（C++20 __cplusplus マクロ整合のため /Zc:__cplusplus を付与）
        target_compile_options(marisa_static PRIVATE /W0 /utf-8 /Zc:__cplusplus)
        target_compile_definitions(marisa_static PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    endif()

    add_subdirectory(third_party/hp-ime)
    add_subdirectory(core)
endif()

if(MOKZ_BUILD_FCITX5)
    if(NOT MOKZ_BUILD_CORE)
        message(FATAL_ERROR "MOKZ_BUILD_FCITX5 requires MOKZ_BUILD_CORE=ON")
    endif()
    add_subdirectory(frontends/fcitx5)
endif()

set(MOKZ_IBUS_ENABLED OFF)
string(TOUPPER "${MOKZ_BUILD_IBUS}" _MOKZ_IBUS_MODE)
if(_MOKZ_IBUS_MODE STREQUAL "AUTO" OR MOKZ_BUILD_IBUS)
    if(NOT MOKZ_BUILD_CORE)
        if(_MOKZ_IBUS_MODE STREQUAL "AUTO")
            message(STATUS "MOKZ_BUILD_IBUS=AUTO skipped because MOKZ_BUILD_CORE=OFF")
        else()
            message(WARNING "MOKZ_BUILD_IBUS skipped because MOKZ_BUILD_CORE=OFF")
        endif()
    else()
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(IBUS IMPORTED_TARGET QUIET ibus-1.0 glib-2.0 gobject-2.0)
        endif()
        if(IBUS_FOUND)
            set(MOKZ_IBUS_ENABLED ON)
            add_subdirectory(frontends/ibus)
        else()
            if(_MOKZ_IBUS_MODE STREQUAL "AUTO")
                message(STATUS "IBus dependencies (ibus-1.0, glib-2.0, gobject-2.0) not found; skipping IBus frontend")
            else()
                message(WARNING "IBus dependencies (ibus-1.0, glib-2.0, gobject-2.0) not found; skipping IBus frontend")
            endif()
        endif()
    endif()
endif()

if(MOKZ_BUILD_IPC)
    add_subdirectory(frontends/windows/ipc)
endif()

if((MOKZ_BUILD_CORE AND MOKZ_BUILD_IPC) OR MOKZ_BUILD_WIN_SERVER)
    add_subdirectory(frontends/windows/server)
endif()

if(MOKZ_BUILD_WIN_SETTINGS)
    add_subdirectory(frontends/windows/settings)
endif()

if(MOKZ_BUILD_WIN_CLI)
    add_subdirectory(frontends/windows/cli)
endif()

if(MOKZ_BUILD_WIN_BENCH)
    add_subdirectory(frontends/windows/bench)
endif()

if(MOKZ_BUILD_IPC OR MOKZ_BUILD_WIN_TSF)
    add_subdirectory(frontends/windows/tsf)
endif()

if(MOKZ_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(UNIX AND NOT APPLE AND (MOKZ_BUILD_FCITX5 OR MOKZ_IBUS_ENABLED))
    include(GNUInstallDirs)
    foreach(_mokz_v2_asset en_dict.bin bio_tagger.bin reranker_v2.bin)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/dict_tools/${_mokz_v2_asset}")
            install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/dict_tools/${_mokz_v2_asset}"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/fcitx5/mokz"
            )
        endif()
    endforeach()

    # hicolor アイコン配置（既定カラー: kelp）および 4 カラー SVG/PNG 同梱
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/mokz-kelp.svg")
        install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/mokz-kelp.svg"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps"
            RENAME "mokz.svg"
        )
    endif()
    foreach(_mokz_icon_sz 16 24 32 48 64 128 256)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/png/mokz-kelp-${_mokz_icon_sz}.png")
            install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/png/mokz-kelp-${_mokz_icon_sz}.png"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/${_mokz_icon_sz}x${_mokz_icon_sz}/apps"
                RENAME "mokz.png"
            )
        endif()
    endforeach()
    foreach(_mokz_icon_var kelp dark light mono)
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/mokz-${_mokz_icon_var}.svg")
            install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/mokz-${_mokz_icon_var}.svg"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/fcitx5/mokz/icons"
            )
        endif()
        foreach(_mokz_icon_sz 16 24 32 48 64 128 256)
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/png/mokz-${_mokz_icon_var}-${_mokz_icon_sz}.png")
                install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/png/mokz-${_mokz_icon_var}-${_mokz_icon_sz}.png"
                    DESTINATION "${CMAKE_INSTALL_DATADIR}/fcitx5/mokz/icons/png"
                )
            endif()
        endforeach()
    endforeach()
endif()
