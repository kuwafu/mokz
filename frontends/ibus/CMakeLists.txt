include(GNUInstallDirs)

set(LIBEXECDIR "${CMAKE_INSTALL_FULL_LIBEXECDIR}")
set(MOKZ_IBUS_EXEC_PATH "${CMAKE_INSTALL_FULL_LIBEXECDIR}/ibus-engine-mokz")

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/mokz.xml.in"
    "${CMAKE_CURRENT_BINARY_DIR}/mokz.xml"
    @ONLY
)

# libibus の実行時状態に依存しない純粋キー変換＆補助ユーティリティ層（単体テスト共有用）
add_library(mokz_ibus_key_translator STATIC
    key_translator.cpp
)

target_include_directories(mokz_ibus_key_translator PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(mokz_ibus_key_translator PUBLIC
    mokz_core
)

target_compile_options(mokz_ibus_key_translator PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(mokz_ibus_key_translator PRIVATE -Wstack-usage=8192)
endif()

# IBus エンジン実行バイナリ
add_executable(ibus-engine-mokz
    main.cpp
    ibus_mokz_engine.cpp
)

set_target_properties(ibus-engine-mokz PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

target_link_libraries(ibus-engine-mokz PRIVATE
    mokz_ibus_key_translator
    mokz_core
    PkgConfig::IBUS
)

target_compile_definitions(ibus-engine-mokz PRIVATE
    MOKZ_IBUS_EXEC_PATH="${MOKZ_IBUS_EXEC_PATH}"
    MOKZ_VERSION="${PROJECT_VERSION}"
)

target_compile_options(ibus-engine-mokz PRIVATE
    -Wall
    -Wextra
    -Wpedantic
)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(ibus-engine-mokz PRIVATE -Wstack-usage=8192)
endif()

install(TARGETS ibus-engine-mokz
    RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}"
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/mokz.xml"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/ibus/component"
)
