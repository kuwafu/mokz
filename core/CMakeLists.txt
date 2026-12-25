set(MOKZ_CORE_SOURCES
    src/engine_runtime.cpp
    src/nlp/en_jp_splitter.cpp
    src/nlp/number_converter.cpp
    src/nlp/single_kanji_dict.cpp
    src/nlp/symbol_dict.cpp
    src/session/mokz_session.cpp
    src/storage/history_bin.cpp
    src/storage/user_dict.cpp
    src/storage/user_dict_bin.cpp
)

if(WIN32)
    list(APPEND MOKZ_CORE_SOURCES
        src/platform/rw_mapped_file_win32.cpp
        src/platform/storage_paths_win32.cpp
    )
else()
    list(APPEND MOKZ_CORE_SOURCES
        src/platform/rw_mapped_file_posix.cpp
        src/platform/storage_paths_posix.cpp
    )
endif()

add_library(mokz_core STATIC ${MOKZ_CORE_SOURCES})

target_include_directories(mokz_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(mokz_core PUBLIC
    mokz_config
    mokz_user_dict_import
    hp_ime_static
    marisa_static
)

if(WIN32)
    target_link_libraries(mokz_core PUBLIC
        shell32
        ole32
    )
endif()

if(MSVC)
    target_compile_options(mokz_core PRIVATE
        /utf-8
        /W4
        /permissive-
        /EHsc
        /Zc:__cplusplus
    )
    target_compile_definitions(mokz_core PUBLIC
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0A00
    )
else()
    target_compile_options(mokz_core PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
endif()
