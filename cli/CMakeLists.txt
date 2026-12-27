add_executable(mokz_cli
    src/main.cpp
)

set_target_properties(mokz_cli PROPERTIES
    OUTPUT_NAME "mokz"
)

target_link_libraries(mokz_cli PRIVATE
    mokz_config
    mokz_user_dict_import
)

target_compile_definitions(mokz_cli PRIVATE
    MOKZ_VERSION="${PROJECT_VERSION}"
)

if(MSVC)
    target_compile_options(mokz_cli PRIVATE
        /utf-8
        /W4
        /permissive-
        /EHsc
        /Zc:__cplusplus
    )
    target_compile_definitions(mokz_cli PRIVATE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        _WIN32_WINNT=0x0A00
    )
else()
    target_compile_options(mokz_cli PRIVATE
        -Wall
        -Wextra
        -Wpedantic
    )
endif()

if(UNIX AND NOT APPLE)
    include(GNUInstallDirs)
    install(TARGETS mokz_cli
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
endif()
