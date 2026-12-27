if(MOKZ_BUILD_WIN_SETTINGS)
    if(NOT WIN32)
        message(FATAL_ERROR "MOKZ_BUILD_WIN_SETTINGS is only supported on Windows")
    endif()
    if(NOT MOKZ_BUILD_IPC)
        message(FATAL_ERROR "MOKZ_BUILD_WIN_SETTINGS requires MOKZ_BUILD_IPC=ON")
    endif()

    add_executable(mokz_settings WIN32
        src/main.cpp
        mokz_settings.rc
        mokz_settings.manifest
    )

    target_include_directories(mokz_settings PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../common"
    )

    target_compile_definitions(mokz_settings PRIVATE
        UNICODE
        _UNICODE
        MOKZ_VERSION="${PROJECT_VERSION}"
    )

    target_link_libraries(mokz_settings PRIVATE
        mokz_config
        mokz_user_dict_import
        mokz_ipc
        user32
        gdi32
        shell32
        comdlg32
        comctl32
        ole32
        advapi32
        kernel32
    )

    if(MSVC)
        target_compile_options(mokz_settings PRIVATE
            /utf-8
            /W4
            /permissive-
            /EHsc
            /Zc:__cplusplus
            /guard:cf
        )
        target_link_options(mokz_settings PRIVATE
            /SUBSYSTEM:WINDOWS
            /guard:cf
        )
    else()
        target_compile_options(mokz_settings PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -municode
        )
        target_link_options(mokz_settings PRIVATE
            -municode
        )
    endif()
endif()
