# mokz_tsf_logic: OS 非依存のキー変換・OnTestKeyDown ローカルミラーフィルタ・候補配置計算
# Linux / Windows x64 / Windows x86 すべてでビルド可能（mokz_core 非依存）
if(MOKZ_BUILD_IPC)
    add_library(mokz_tsf_logic STATIC
        src/key_translator.cpp
    )

    target_include_directories(mokz_tsf_logic PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )

    target_link_libraries(mokz_tsf_logic PUBLIC
        mokz_ipc
    )

    if(MSVC)
        target_compile_options(mokz_tsf_logic PRIVATE
            /utf-8
            /W4
            /permissive-
            /EHsc
            /Zc:__cplusplus
            /guard:cf
        )
    else()
        target_compile_options(mokz_tsf_logic PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(mokz_tsf_logic PRIVATE -Wstack-usage=8192)
        endif()
    endif()
endif()

# mokz_tsf_x64.dll / mokz_tsf_x86.dll: 薄い Windows TSF TIP DLL
# 厳守原則:
# - mokz_core / hp_ime_static / marisa_static には一切リンクしない
# - 静的 CRT (/MT) + Control Flow Guard (/guard:cf)
# - DllMain は Loader Lock 回避のため g_hInst 保存 + DisableThreadLibraryCalls のみ
if(MOKZ_BUILD_WIN_TSF)
    if(NOT WIN32)
        message(FATAL_ERROR "MOKZ_BUILD_WIN_TSF is only supported on Windows")
    endif()
    if(NOT MOKZ_BUILD_IPC)
        message(FATAL_ERROR "MOKZ_BUILD_WIN_TSF requires MOKZ_BUILD_IPC=ON")
    endif()

    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(_MOKZ_TSF_TARGET mokz_tsf_x64)
    else()
        set(_MOKZ_TSF_TARGET mokz_tsf_x86)
    endif()

    add_library(${_MOKZ_TSF_TARGET} SHARED
        src/dll_main.cpp
        src/class_factory.cpp
        src/registration.cpp
        src/display_attribute.cpp
        src/candidate_window.cpp
        src/edit_session.cpp
        src/lang_bar_item.cpp
        src/text_service.cpp
        mokz_tsf.rc
        mokz_tsf.def
    )

    target_include_directories(${_MOKZ_TSF_TARGET} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../common"
    )

    set_target_properties(${_MOKZ_TSF_TARGET} PROPERTIES
        PREFIX ""
        OUTPUT_NAME "${_MOKZ_TSF_TARGET}"
    )

    target_link_libraries(${_MOKZ_TSF_TARGET} PRIVATE
        mokz_tsf_logic
        user32
        gdi32
        ole32
        oleaut32
        advapi32
        uuid
        kernel32
    )

    if(MSVC)
        target_compile_options(${_MOKZ_TSF_TARGET} PRIVATE
            /utf-8
            /W4
            /permissive-
            /EHsc
            /Zc:__cplusplus
            /guard:cf
        )
        target_link_options(${_MOKZ_TSF_TARGET} PRIVATE
            /guard:cf
        )
    else()
        target_compile_options(${_MOKZ_TSF_TARGET} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
        )
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${_MOKZ_TSF_TARGET} PRIVATE -Wstack-usage=8192)
        endif()
        if(CMAKE_SIZEOF_VOID_P EQUAL 4)
            target_link_options(${_MOKZ_TSF_TARGET} PRIVATE
                -Wl,--kill-at
                -Wl,--enable-stdcall-fixup
            )
        endif()
    endif()
endif()
