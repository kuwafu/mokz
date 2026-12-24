add_library(hp_ime_static STATIC
    src/mapped_file.cpp
    src/reranker_engine.cpp
    src/reranker_kernel_scalar.cpp
    src/reranker_kernel_avx2.cpp
    src/reranker_kernel_avx512.cpp
)

target_include_directories(hp_ime_static PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(hp_ime_static PUBLIC
    marisa_static
)

set(MOKZ_KENLM_SOURCE_DIR "${CMAKE_SOURCE_DIR}/third_party/kenlm" CACHE PATH "Path to KenLM source tree for query-only QuantTrieModel support")
option(MOKZ_ENABLE_KENLM_TRIE "Enable official KenLM QuantTrieModel backend in Stage1Engine" ON)

if(MOKZ_ENABLE_KENLM_TRIE)
    if(NOT MOKZ_KENLM_SOURCE_DIR OR NOT EXISTS "${MOKZ_KENLM_SOURCE_DIR}/lm/model.hh")
        message(FATAL_ERROR "MOKZ_ENABLE_KENLM_TRIE=ON requires MOKZ_KENLM_SOURCE_DIR pointing to a KenLM source tree")
    endif()

    file(GLOB KENLM_QUERY_DC_SOURCES "${MOKZ_KENLM_SOURCE_DIR}/util/double-conversion/*.cc")
    file(GLOB KENLM_QUERY_UTIL_ALL "${MOKZ_KENLM_SOURCE_DIR}/util/*.cc")
    file(GLOB KENLM_QUERY_LM_ALL "${MOKZ_KENLM_SOURCE_DIR}/lm/*.cc")
    set(KENLM_QUERY_SOURCES ${KENLM_QUERY_DC_SOURCES})
    foreach(_src IN LISTS KENLM_QUERY_UTIL_ALL KENLM_QUERY_LM_ALL)
        get_filename_component(_name "${_src}" NAME)
        if(NOT _name MATCHES "(test|main)\\.cc$")
            list(APPEND KENLM_QUERY_SOURCES "${_src}")
        endif()
    endforeach()
    if(WIN32)
        list(APPEND KENLM_QUERY_SOURCES "${MOKZ_KENLM_SOURCE_DIR}/util/getopt.c")
    endif()

    add_library(kenlm_query_static STATIC ${KENLM_QUERY_SOURCES})
    set_target_properties(kenlm_query_static PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_STANDARD 14
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_include_directories(kenlm_query_static PUBLIC
        "${MOKZ_KENLM_SOURCE_DIR}"
    )
    target_compile_definitions(kenlm_query_static PUBLIC
        KENLM_MAX_ORDER=4
    )
    if(UNIX)
        target_compile_definitions(kenlm_query_static PRIVATE HAVE_CLOCKGETTIME)
    endif()
    if(MSVC)
        target_compile_options(kenlm_query_static PRIVATE /W0 /utf-8 /Zc:__cplusplus)
        target_compile_definitions(kenlm_query_static PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    else()
        target_compile_options(kenlm_query_static PRIVATE -w)
    endif()

    target_link_libraries(hp_ime_static PUBLIC kenlm_query_static)
    target_compile_definitions(hp_ime_static PUBLIC MOKZ_USE_KENLM_TRIE=1)
endif()

if(MSVC)
    target_compile_options(hp_ime_static PRIVATE
        /utf-8
        /W4
        /permissive-
        /Zc:__cplusplus
    )
    target_compile_definitions(hp_ime_static PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0A00
    )
    set_source_files_properties(src/reranker_kernel_avx2.cpp PROPERTIES
        COMPILE_OPTIONS "/arch:AVX2"
    )
    set_source_files_properties(src/reranker_kernel_avx512.cpp PROPERTIES
        COMPILE_OPTIONS "/arch:AVX512"
    )
else()
    target_compile_options(hp_ime_static PRIVATE
        -Wall
        -Wextra
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        set_source_files_properties(src/reranker_kernel_avx2.cpp PROPERTIES
            COMPILE_OPTIONS "-mavx2;-mfma"
        )
        set_source_files_properties(src/reranker_kernel_avx512.cpp PROPERTIES
            COMPILE_OPTIONS "-mavx512f;-mavx512bw;-mfma"
        )
    endif()
endif()
