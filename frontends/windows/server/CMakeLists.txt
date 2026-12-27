# mokz_server_core: OS 非依存のサーバーセッション管理・ディスパッチャ・構造化ログ
# Linux でも CTest で並列変換・セッション隔離・不正フレーム耐性を直接検証できる。
if(MOKZ_BUILD_CORE AND MOKZ_BUILD_IPC)
    add_library(mokz_server_core STATIC
        src/structured_logger.cpp
        src/session_manager.cpp
        src/server_dispatcher.cpp
    )

    target_include_directories(mokz_server_core PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )

    target_link_libraries(mokz_server_core PUBLIC
        mokz_core
        mokz_ipc
    )

    if(MSVC)
        target_compile_options(mokz_server_core PRIVATE
            /utf-8
            /W4
            /permissive-
            /EHsc
            /Zc:__cplusplus
            /guard:cf
        )
    else()
        target_compile_options(mokz_server_core PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
    endif()
endif()

# mokz_server.exe: Windows x64 ONLY (/SUBSYSTEM:WINDOWS)
if(MOKZ_BUILD_WIN_SERVER)
    if(NOT WIN32)
        message(FATAL_ERROR "MOKZ_BUILD_WIN_SERVER is only supported on Windows")
    endif()
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "mokz_server.exe is Win x64 ONLY (must not be built for x86)")
    endif()
    if(NOT MOKZ_BUILD_CORE OR NOT MOKZ_BUILD_IPC)
        message(FATAL_ERROR "MOKZ_BUILD_WIN_SERVER requires MOKZ_BUILD_CORE=ON and MOKZ_BUILD_IPC=ON")
    endif()

    add_executable(mokz_server WIN32
        src/win_main.cpp
        src/tray_icon.cpp
        mokz_server.rc
    )

    target_include_directories(mokz_server PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../common"
    )

    target_compile_definitions(mokz_server PRIVATE
        MOKZ_VERSION="${PROJECT_VERSION}"
    )

    target_link_libraries(mokz_server PRIVATE
        mokz_server_core
        user32
        shell32
        ole32
        advapi32
        kernel32
    )

    if(MSVC)
        target_compile_options(mokz_server PRIVATE
            /utf-8
            /W4
            /permissive-
            /EHsc
            /Zc:__cplusplus
            /guard:cf
        )
        target_link_options(mokz_server PRIVATE
            /SUBSYSTEM:WINDOWS
            /guard:cf
        )
    else()
        target_compile_options(mokz_server PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -municode
        )
        target_link_options(mokz_server PRIVATE
            -municode
        )
    endif()
endif()
