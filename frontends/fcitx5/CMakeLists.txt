find_package(Fcitx5Core REQUIRED)

add_library(mokz SHARED
    mokz_addon.cpp
)

set_target_properties(mokz PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

target_link_libraries(mokz PRIVATE
    mokz_core
    Fcitx5::Core
)

target_compile_options(mokz PRIVATE
    -Wall
    -Wextra
)

if(DEFINED FCITX5_INSTALL_ADDON_DIR)
    set(ADDON_INSTALL_DIR ${FCITX5_INSTALL_ADDON_DIR})
else()
    set(ADDON_INSTALL_DIR lib/fcitx5)
endif()

configure_file(
    "${CMAKE_SOURCE_DIR}/packaging/conf/addon/mokz.conf.in"
    "${CMAKE_BINARY_DIR}/packaging/conf/addon/mokz.conf"
    @ONLY
)

install(TARGETS mokz LIBRARY DESTINATION ${ADDON_INSTALL_DIR})
install(FILES "${CMAKE_BINARY_DIR}/packaging/conf/addon/mokz.conf" DESTINATION share/fcitx5/addon)
install(FILES "${CMAKE_SOURCE_DIR}/packaging/conf/inputmethod/mokz.conf" DESTINATION share/fcitx5/inputmethod)
